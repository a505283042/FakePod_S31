#include "lyrics_service.h"

#include <algorithm>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "app_diag_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "flac_decoder.h"
#include "media_catalog_v2.h"
#include "storage_io.h"
#include "text_encoding.h"
#include "nas_library_source.h"
#include "nas_catalog_service.h"
#include "player_state.h"
#include "wifi_service.h"
#include "esp_http_client.h"

namespace {

static const char *TAG = "歌词服务";

static constexpr uint32_t LYRICS_TASK_STACK = 5120U; // NAS HTTP client; same one LyricsTask
static constexpr UBaseType_t LYRICS_TASK_PRIORITY = 1U;
static constexpr BaseType_t LYRICS_TASK_CORE = 1;
static constexpr size_t LYRICS_FILE_MAX_BYTES = 256U * 1024U;
static constexpr size_t LYRICS_READ_CHUNK_BYTES = 2048U;
static constexpr uint32_t LYRICS_FLAC_SAFE_PERCENT = 92U;
static constexpr TickType_t LYRICS_RETRY_DELAY_TICKS = 1U;
static constexpr size_t LYRICS_MAX_TIMESTAMPS_PER_TEXT_LINE = 16U;
static constexpr size_t LYRICS_MAX_ROWS = 16384U;
static constexpr size_t LYRICS_MAX_WORDS = 16384U;
static constexpr uint32_t LYRICS_UNKNOWN_END = UINT32_MAX;

struct LyricsLoadRequest
{
    uint32_t request_id = 0;
    uint32_t catalog_generation = 0;
    uint32_t track_index = UINT32_MAX;
    bool is_nas = false;
};

struct LyricsWordRow
{
    uint32_t start_ms = 0; // relative to unadjusted line start
    uint32_t end_ms = LYRICS_UNKNOWN_END;
    uint32_t begin_byte = 0; // normalized UTF-8 byte offsets
    uint32_t end_byte = 0;
};

struct LyricsLineRow
{
    uint32_t time_ms = 0;
    uint32_t raw_time_ms = 0;
    uint32_t text_off = 0;
    uint32_t word_start = 0;
    uint32_t word_count = 0;
    uint32_t ordinal = 0;
    uint32_t duration_ms = LYRICS_UNKNOWN_END;
};

struct LyricsDocument
{
    uint32_t catalog_generation = 0;
    uint32_t track_index = UINT32_MAX;
    bool is_nas = false;
    LyricsLineRow *lines = nullptr;
    uint32_t line_count = 0; // distinct displayed time groups
    uint32_t row_count = 0; // includes simultaneous language variants
    uint32_t *groups = nullptr; // optional time group -> first row
    LyricsWordRow *words = nullptr;
    uint32_t word_count = 0;
    int32_t offset_ms = 0;
    char *text_pool = nullptr;
    uint32_t text_pool_size = 0;
};

static QueueHandle_t g_queue = nullptr;
static SemaphoreHandle_t g_mutex = nullptr;
static TaskHandle_t g_task = nullptr;
static bool g_ready = false;
static volatile bool g_storage_handoff = false;
static volatile bool g_sd_file_open = false;
static uint32_t g_next_request_id = 1U;
static uint32_t g_latest_request_id = 0U;
static LyricsLoadState g_state = LyricsLoadState::Idle;
static esp_err_t g_result = ESP_OK;
static uint32_t g_revision = 1U;
static uint32_t g_loading_generation = 0U;
static uint32_t g_loading_track = UINT32_MAX;
static bool g_loading_is_nas = false;
static LyricsDocument g_document = {};


static void *lyrics_psram_alloc(size_t bytes)
{
    if (bytes == 0U) {
        return nullptr;
    }
    void *memory = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    // Optional lyrics must never consume the internal heap reserved for audio DMA.
    return memory;
}

static void lyrics_document_release(LyricsDocument *doc)
{
    if (doc == nullptr) {
        return;
    }
    heap_caps_free(doc->lines);
    heap_caps_free(doc->groups);
    heap_caps_free(doc->words);
    heap_caps_free(doc->text_pool);
    *doc = {};
}

static bool lyrics_request_is_latest(uint32_t request_id)
{
    if (g_mutex == nullptr) {
        return false;
    }
    if (xSemaphoreTake(g_mutex, portMAX_DELAY) != pdTRUE) {
        return false;
    }
    const bool latest = !g_storage_handoff && request_id == g_latest_request_id;
    xSemaphoreGive(g_mutex);
    return latest;
}

static void lyrics_publish_state(
    const LyricsLoadRequest &request,
    LyricsLoadState state,
    esp_err_t result,
    LyricsDocument *document)
{
    if (g_mutex == nullptr || xSemaphoreTake(g_mutex, portMAX_DELAY) != pdTRUE) {
        if (document != nullptr) {
            lyrics_document_release(document);
        }
        return;
    }

    if (request.request_id != g_latest_request_id) {
        xSemaphoreGive(g_mutex);
        if (document != nullptr) {
            lyrics_document_release(document);
        }
        return;
    }

    if (document != nullptr) {
        lyrics_document_release(&g_document);
        g_document = *document;
        *document = {};
    } else if (state != LyricsLoadState::Ready) {
        lyrics_document_release(&g_document);
    }

    g_state = state;
    g_result = result;
    g_loading_generation = request.catalog_generation;
    g_loading_track = request.track_index;
    g_loading_is_nas = request.is_nas;
    ++g_revision;
    xSemaphoreGive(g_mutex);
}

static void lyrics_mark_loading(const LyricsLoadRequest &request)
{
    if (g_mutex == nullptr || xSemaphoreTake(g_mutex, portMAX_DELAY) != pdTRUE) {
        return;
    }
    if (request.request_id == g_latest_request_id) {
        lyrics_document_release(&g_document);
        g_state = LyricsLoadState::Loading;
        g_result = ESP_OK;
        g_loading_generation = request.catalog_generation;
        g_loading_track = request.track_index;
        g_loading_is_nas = request.is_nas;
        ++g_revision;
    }
    xSemaphoreGive(g_mutex);
}

static bool lyrics_storage_window_open()
{
    FlacStorageWindowSnapshot window = {};
    if (!flac_decoder_get_storage_window(&window) || !window.active || !window.storage_competes) {
        return true;
    }
    if (window.capacity_bytes == 0U) {
        return false;
    }
    return static_cast<uint64_t>(window.buffered_bytes) * 100ULL >=
        static_cast<uint64_t>(window.capacity_bytes) * LYRICS_FLAC_SAFE_PERCENT;
}

static bool lyrics_copy_external_lrc_path(const LyricsLoadRequest &request, char *out, size_t out_size)
{
    const uint32_t track_index = request.track_index;
    const uint32_t generation = request.catalog_generation;
    if (request.is_nas)
        return nas_library_source_copy_synced_lrc_path(track_index, generation, out, out_size);
    if (out == nullptr || out_size == 0U || !media_catalog_v2_ready() ||
        media_catalog_v2_generation() != generation) {
        return false;
    }

    MediaTrackViewV2 track = {};
    if (!media_catalog_v2_get_track_view(track_index, &track) || track.row == nullptr ||
        track.generation != generation) {
        return false;
    }

    const MusicCatalogV2 *catalog = media_catalog_v2_current();
    if (catalog == nullptr) {
        return false;
    }

    // P1.4.1 明确只启用 External + Synced LRC。Catalog 中其他歌词 locator 保留给后续版本。
    for (uint16_t i = 0; i < track.row->lyrics_ref_count; ++i) {
        const uint32_t index = track.row->lyrics_ref_start + i;
        if (index >= catalog->lyrics_ref_count) {
            break;
        }
        const LyricsRefV2 &ref = catalog->lyrics_refs[index];
        if (ref.source != MediaLyricsSourceV2::ExternalFile || ref.kind != MediaLyricsKindV2::Synced) {
            continue;
        }
        const char *path = media_catalog_v2_pool_str(catalog, ref.path_off);
        if (path == nullptr || path[0] == '\0') {
            continue;
        }
        const size_t length = strlen(path);
        if (length + 1U > out_size) {
            return false;
        }
        memcpy(out, path, length + 1U);
        return true;
    }
    return false;
}

// Probe only the current local track; no catalog format changes or full rescan.
static bool lyrics_copy_sibling_path(const LyricsLoadRequest &request, const char *extension,
                                     char *out, size_t capacity)
{
    if (request.is_nas || !media_catalog_v2_ready() ||
        media_catalog_v2_generation() != request.catalog_generation) return false;
    MediaTrackViewV2 track = {};
    if (!media_catalog_v2_get_track_view(request.track_index, &track) || !track.path ||
        track.generation != request.catalog_generation) return false;
    const char *slash = strrchr(track.path, '/');
    const char *dot = strrchr(track.path, '.');
    if (!dot || (slash && dot < slash)) return false;
    const size_t prefix = static_cast<size_t>(dot - track.path);
    const size_t ext_len = strlen(extension);
    if (prefix + ext_len + 1U > capacity) return false;
    memcpy(out, track.path, prefix);
    memcpy(out + prefix, extension, ext_len + 1U);
    return media_catalog_v2_generation() == request.catalog_generation;
}

static esp_err_t lyrics_read_file(
    const LyricsLoadRequest &request,
    const char *path,
    char **out_data,
    size_t *out_size)
{
    if (path == nullptr || out_data == nullptr || out_size == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_data = nullptr;
    *out_size = 0U;

    struct stat info = {};
    for (;;) {
        if (!lyrics_request_is_latest(request.request_id)) {
            return ESP_ERR_INVALID_STATE;
        }
        if (!lyrics_storage_window_open()) {
            vTaskDelay(LYRICS_RETRY_DELAY_TICKS);
            continue;
        }
        StorageSdLockGuard guard(0);
        if (!guard) {
            vTaskDelay(LYRICS_RETRY_DELAY_TICKS);
            continue;
        }
        if (stat(path, &info) != 0 || !S_ISREG(info.st_mode)) {
            return ESP_ERR_NOT_FOUND;
        }
        break;
    }

    if (info.st_size <= 0 || static_cast<uint64_t>(info.st_size) > LYRICS_FILE_MAX_BYTES) {
        return ESP_ERR_INVALID_SIZE;
    }

    const size_t size = static_cast<size_t>(info.st_size);
    char *data = static_cast<char *>(lyrics_psram_alloc(size + 1U));
    if (data == nullptr) {
        return ESP_ERR_NO_MEM;
    }

    FILE *file = nullptr;
    for (;;) {
        if (!lyrics_request_is_latest(request.request_id)) {
            heap_caps_free(data);
            return ESP_ERR_INVALID_STATE;
        }
        if (!lyrics_storage_window_open()) {
            vTaskDelay(LYRICS_RETRY_DELAY_TICKS);
            continue;
        }
        StorageSdLockGuard guard(0);
        if (!guard) {
            vTaskDelay(LYRICS_RETRY_DELAY_TICKS);
            continue;
        }
        if (!lyrics_request_is_latest(request.request_id)) {
            break;
        }
        file = fopen(path, "rb");
        if (file != nullptr) g_sd_file_open = true;
        break;
    }
    if (file == nullptr) {
        heap_caps_free(data);
        return ESP_ERR_NOT_FOUND;
    }

    size_t loaded = 0U;
    esp_err_t result = ESP_OK;
    while (loaded < size) {
        if (!lyrics_request_is_latest(request.request_id)) {
            result = ESP_ERR_INVALID_STATE;
            break;
        }
        if (!lyrics_storage_window_open()) {
            vTaskDelay(LYRICS_RETRY_DELAY_TICKS);
            continue;
        }

        const size_t remaining = size - loaded;
        const size_t wanted = remaining > LYRICS_READ_CHUNK_BYTES ? LYRICS_READ_CHUNK_BYTES : remaining;
        size_t got = 0U;
        {
            StorageSdLockGuard guard(0);
            if (!guard) {
                vTaskDelay(LYRICS_RETRY_DELAY_TICKS);
                continue;
            }
            got = fread(data + loaded, 1U, wanted, file);
        }
        if (got == 0U) {
            result = ESP_FAIL;
            break;
        }
        loaded += got;
        // 真正阻塞至少 1 RTOS tick，避免 LyricsTask 在 Core1 形成新的 ready-loop。
        vTaskDelay(1);
    }

    {
        StorageSdLockGuard guard(portMAX_DELAY);
        if (guard) {
            fclose(file);
            g_sd_file_open = false;
        }
    }

    if (result != ESP_OK || loaded != size) {
        heap_caps_free(data);
        return result != ESP_OK ? result : ESP_FAIL;
    }
    data[size] = '\0';
    *out_data = data;
    *out_size = size;
    return ESP_OK;
}

// NAS transport only; parsing/encoding and five-line timing remain the local LRC pipeline.
static esp_err_t lyrics_read_nas_lrc(const LyricsLoadRequest &request,
    const char *path, char **out_data, size_t *out_size)
{
    if (path == nullptr || out_data == nullptr || out_size == nullptr) return ESP_ERR_INVALID_ARG;
    *out_data = nullptr; *out_size = 0U;
    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        if (!lyrics_request_is_latest(request.request_id) ||
            player_state_get_source() != PlayerMediaSource::Nas ||
            nas_library_source_generation() != request.catalog_generation ||
            nas_catalog_service_is_server_switching()) return ESP_ERR_INVALID_STATE;
        WifiServiceSnapshot wifi = {};
        if (wifi_service_get_snapshot(&wifi) && wifi.connected) break;
        if (!wifi.configured || wifi.state == WifiServiceState::Failed ||
            wifi.state == WifiServiceState::RestoringBle) return ESP_ERR_INVALID_STATE;
        if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(12000)) return ESP_ERR_TIMEOUT;
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    NasPlaybackEndpoint *endpoint = static_cast<NasPlaybackEndpoint *>(
        heap_caps_calloc(1, sizeof(NasPlaybackEndpoint), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    char *url = static_cast<char *>(heap_caps_calloc(1, 1024U, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (endpoint == nullptr || url == nullptr) {
        heap_caps_free(endpoint); heap_caps_free(url); return ESP_ERR_NO_MEM;
    }
    esp_err_t ret = nas_catalog_service_get_playback_endpoint(endpoint);
    if (ret == ESP_OK) {
        // LRC is a sibling file in Music, NOT an audio short-ID alias.
        endpoint->track_base_url[0] = '\0';
        ret = nas_catalog_service_build_track_url(endpoint, path, url, 1024U);
    }
    if (ret != ESP_OK) {
        heap_caps_free(endpoint); heap_caps_free(url); return ret;
    }
    esp_http_client_config_t config = {};
    config.url = url;
    config.timeout_ms = 2000;
    config.buffer_size = 1024;
    config.buffer_size_tx = 1024;
    config.keep_alive_enable = false;
    if (endpoint->username[0] != '\0') {
        config.username = endpoint->username;
        config.password = endpoint->password;
        config.auth_type = HTTP_AUTH_TYPE_BASIC;
    }
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == nullptr) {
        heap_caps_free(endpoint); heap_caps_free(url); return ESP_ERR_NO_MEM;
    }
    ret = esp_http_client_open(client, 0);
    int64_t content_len = -1;
    if (ret == ESP_OK) {
        content_len = esp_http_client_fetch_headers(client);
        const int status = esp_http_client_get_status_code(client);
        if (content_len < 0) ret = ESP_FAIL;
        else if (status == 404) ret = ESP_ERR_NOT_FOUND;
        else if (status != 200) {
            ESP_LOGW(TAG, "NAS LRC HTTP响应：track=%lu http=%d",
                static_cast<unsigned long>(request.track_index), status);
            ret = ESP_ERR_INVALID_RESPONSE;
        } else if (content_len > static_cast<int64_t>(LYRICS_FILE_MAX_BYTES))
            ret = ESP_ERR_INVALID_SIZE;
    }
    char *data = nullptr;
    size_t loaded = 0U;
    if (ret == ESP_OK) {
        const size_t capacity = content_len > 0
            ? static_cast<size_t>(content_len) : LYRICS_FILE_MAX_BYTES;
        data = static_cast<char *>(heap_caps_malloc(capacity + 1U, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (data == nullptr) ret = ESP_ERR_NO_MEM;
        unsigned empty_reads = 0U;
        while (ret == ESP_OK && loaded < capacity) {
            if (!lyrics_request_is_latest(request.request_id) ||
                player_state_get_source() != PlayerMediaSource::Nas ||
                nas_library_source_generation() != request.catalog_generation ||
                nas_catalog_service_is_server_switching()) {
                ret = ESP_ERR_INVALID_STATE; break;
            }
            const size_t wanted = std::min(LYRICS_READ_CHUNK_BYTES, capacity - loaded);
            const int got = esp_http_client_read(client, data + loaded, wanted);
            if (got > 0) {
                loaded += static_cast<size_t>(got);
                empty_reads = 0U;
                vTaskDelay(1); // audio HTTP always gets a chance to run
            } else if (got == -ESP_ERR_HTTP_EAGAIN && ++empty_reads < 4U) {
                vTaskDelay(1);
            } else if (got == 0 && content_len <= 0) {
                break; // unknown-length response EOF
            } else {
                ret = ESP_FAIL;
            }
        }
        if (ret == ESP_OK && content_len > 0 && loaded != static_cast<size_t>(content_len))
            ret = ESP_ERR_INVALID_SIZE;
        if (ret == ESP_OK && loaded == 0U) ret = ESP_ERR_NOT_FOUND;
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    heap_caps_free(endpoint);
    heap_caps_free(url);
    if (ret != ESP_OK) {
        heap_caps_free(data); return ret;
    }
    data[loaded] = '\0';
    *out_data = data;
    *out_size = loaded;
    return ESP_OK;
}

static bool parse_uint_component(const char *&p, const char *end, uint32_t *value)
{
    if (p == nullptr || value == nullptr || p >= end || *p < '0' || *p > '9') {
        return false;
    }
    uint32_t parsed = 0U;
    while (p < end && *p >= '0' && *p <= '9') {
        const uint32_t digit = static_cast<uint32_t>(*p - '0');
        if (parsed > (UINT32_MAX - digit) / 10U) return false;
        parsed = parsed * 10U + digit;
        ++p;
    }
    *value = parsed;
    return true;
}

static bool lyrics_parse_timestamp_tag(const char *begin, const char *end, uint32_t *out_ms)
{
    if (begin == nullptr || end == nullptr || out_ms == nullptr || begin >= end) {
        return false;
    }
    const char *p = begin;
    uint32_t minutes = 0U;
    uint32_t seconds = 0U;
    if (!parse_uint_component(p, end, &minutes) || p >= end || *p != ':') {
        return false;
    }
    ++p;
    if (!parse_uint_component(p, end, &seconds) || seconds >= 60U) {
        return false;
    }

    uint32_t fraction_ms = 0U;
    if (p < end && (*p == '.' || *p == ':')) {
        ++p;
        uint32_t fraction = 0U;
        uint32_t digits = 0U;
        while (p < end && *p >= '0' && *p <= '9' && digits < 3U) {
            fraction = fraction * 10U + static_cast<uint32_t>(*p - '0');
            ++p;
            ++digits;
        }
        while (p < end && *p >= '0' && *p <= '9') {
            ++p; // 超过毫秒精度的尾数直接忽略。
        }
        if (digits == 0U) return false;
        if (digits == 1U) fraction_ms = fraction * 100U;
        else if (digits == 2U) fraction_ms = fraction * 10U;
        else if (digits == 3U) fraction_ms = fraction;
    }
    if (p != end) {
        return false;
    }

    const uint64_t total = static_cast<uint64_t>(minutes) * 60000ULL +
        static_cast<uint64_t>(seconds) * 1000ULL + fraction_ms;
    if (total > UINT32_MAX) {
        return false;
    }
    *out_ms = static_cast<uint32_t>(total);
    return true;
}

static bool lyrics_parse_offset_tag(const char *begin, const char *end, int32_t *out_offset_ms)
{
    static constexpr char kPrefix[] = "offset:";
    const size_t prefix_len = sizeof(kPrefix) - 1U;
    if (begin == nullptr || end == nullptr || out_offset_ms == nullptr ||
        static_cast<size_t>(end - begin) <= prefix_len || strncmp(begin, kPrefix, prefix_len) != 0) {
        return false;
    }
    const char *p = begin + prefix_len;
    int32_t sign = 1;
    if (p < end && (*p == '+' || *p == '-')) {
        sign = *p == '-' ? -1 : 1;
        ++p;
    }
    if (p >= end) {
        return false;
    }
    int64_t value = 0;
    while (p < end && *p >= '0' && *p <= '9') {
        value = value * 10 + (*p - '0');
        if (value > INT32_MAX) {
            return false;
        }
        ++p;
    }
    if (p != end) {
        return false;
    }
    *out_offset_ms = static_cast<int32_t>(value) * sign;
    return true;
}

static const char *lyrics_line_end(const char *p, const char *end)
{
    while (p < end && *p != '\r' && *p != '\n') {
        ++p;
    }
    return p;
}

static const char *lyrics_next_line(const char *p, const char *end)
{
    while (p < end && (*p == '\r' || *p == '\n')) {
        ++p;
    }
    return p;
}

enum class LyricsBodyStyle : uint8_t { Plain, Square, Enhanced, Prefix, Suffix };

static const char *lyrics_tag_end(const char *p, const char *end, char close)
{
    return static_cast<const char *>(memchr(p, close, std::min<size_t>(end - p, 48U)));
}

static bool lyrics_parse_pair(const char *p, const char *end,
                              uint32_t *start, uint32_t *duration, bool allow_flag)
{
    if (!parse_uint_component(p, end, start) || p >= end || *p++ != ',' ||
        !parse_uint_component(p, end, duration)) return false;
    if (allow_flag && p < end && *p == ',') {
        uint32_t flag = 0;
        ++p;
        if (!parse_uint_component(p, end, &flag)) return false;
    }
    return p == end && *duration < UINT32_MAX - *start;
}

static bool lyrics_read_word_tag(const char *p, const char *end, LyricsBodyStyle style,
                                 const char **after, uint32_t *start, uint32_t *duration)
{
    if (p >= end || style == LyricsBodyStyle::Plain) return false;
    const char open = style == LyricsBodyStyle::Square ? '[' :
                      style == LyricsBodyStyle::Enhanced ? '<' : '(';
    const char close = open == '[' ? ']' : open == '<' ? '>' : ')';
    if (*p != open) return false;
    const char *last = lyrics_tag_end(p + 1, end, close);
    if (!last) return false;
    *duration = LYRICS_UNKNOWN_END;
    const bool ok = open == '('
        ? lyrics_parse_pair(p + 1, last, start, duration, style == LyricsBodyStyle::Prefix)
        : lyrics_parse_timestamp_tag(p + 1, last, start);
    if (!ok) return false;
    *after = last + 1;
    return true;
}

struct LyricsLineHeader
{
    uint32_t times[LYRICS_MAX_TIMESTAMPS_PER_TEXT_LINE] = {};
    size_t count = 0;
    const char *body = nullptr;
    LyricsBodyStyle style = LyricsBodyStyle::Plain;
    uint32_t duration = LYRICS_UNKNOWN_END;
};

static LyricsLineHeader lyrics_read_header(const char *p, const char *end, int32_t *offset)
{
    LyricsLineHeader h = {};
    while (p < end && *p == '[') {
        const char *close = lyrics_tag_end(p + 1, end, ']');
        if (!close) break;
        uint32_t timestamp = 0, duration = 0;
        if (lyrics_parse_timestamp_tag(p + 1, close, &timestamp)) {
            if (h.count < LYRICS_MAX_TIMESTAMPS_PER_TEXT_LINE) h.times[h.count++] = timestamp;
        } else if (h.count == 0 && lyrics_parse_pair(p + 1, close, &timestamp, &duration, false)) {
            h.times[h.count++] = timestamp;
            h.duration = duration;
            p = close + 1;
            break;
        } else {
            if (offset) lyrics_parse_offset_tag(p + 1, close, offset);
            if (h.count) break; // literal text after time tag
        }
        p = close + 1;
    }
    while (p < end && (*p == ' ' || *p == '\t')) ++p;
    h.body = p;
    if (!h.count) return h;
    const char *after = nullptr;
    uint32_t start = 0, duration = 0;
    if (h.duration != LYRICS_UNKNOWN_END) {
        // YRC: (absolute_start,duration,flag)text. QRC: text(start,duration).
        h.style = lyrics_read_word_tag(p, end, LyricsBodyStyle::Prefix, &after, &start, &duration)
            ? LyricsBodyStyle::Prefix : LyricsBodyStyle::Suffix;
    } else {
        for (const char *q = p; q < end; ++q) {
            if (lyrics_read_word_tag(q, end, LyricsBodyStyle::Enhanced, &after, &start, &duration)) {
                h.style = LyricsBodyStyle::Enhanced;
                break;
            }
            if (lyrics_read_word_tag(q, end, LyricsBodyStyle::Square, &after, &start, &duration)) {
                h.style = LyricsBodyStyle::Square;
                break;
            }
        }
    }
    return h;
}

static int lyrics_line_compare(const void *left, const void *right)
{
    const auto *a = static_cast<const LyricsLineRow *>(left);
    const auto *b = static_cast<const LyricsLineRow *>(right);
    if (a->time_ms < b->time_ms) return -1;
    if (a->time_ms > b->time_ms) return 1;
    // Preserve exporter order, even with an unstable qsort.
    return a->ordinal < b->ordinal ? -1 : a->ordinal > b->ordinal ? 1 : 0;
}

static bool lyrics_decode_html_entity(
    const char *begin, const char *end, uint32_t *out_codepoint, size_t *out_source_bytes)
{
    if (begin == nullptr || end == nullptr || begin >= end || *begin != '&' ||
        out_codepoint == nullptr || out_source_bytes == nullptr) {
        return false;
    }

    const size_t available = static_cast<size_t>(end - begin);
    struct NamedEntity { const char *text; size_t size; uint32_t codepoint; };
    static constexpr NamedEntity kNamed[] = {
        {"&amp;", 5U, '&'}, {"&lt;", 4U, '<'}, {"&gt;", 4U, '>'},
        {"&quot;", 6U, '"'}, {"&apos;", 6U, '\''}, {"&nbsp;", 6U, 0x00A0U},
    };
    for (const NamedEntity &entity : kNamed) {
        if (available >= entity.size && memcmp(begin, entity.text, entity.size) == 0) {
            *out_codepoint = entity.codepoint;
            *out_source_bytes = entity.size;
            return true;
        }
    }

    if (available < 4U || begin[1] != '#') {
        return false;
    }
    size_t index = 2U;
    uint32_t base = 10U;
    if (index < available && (begin[index] == 'x' || begin[index] == 'X')) {
        base = 16U;
        ++index;
    }
    const size_t digit_begin = index;
    uint32_t codepoint = 0U;
    for (; index < available && index < 12U; ++index) {
        const unsigned char ch = static_cast<unsigned char>(begin[index]);
        if (ch == ';') {
            if (index == digit_begin || codepoint == 0U || codepoint > 0x10FFFFU ||
                (codepoint >= 0xD800U && codepoint <= 0xDFFFU)) {
                return false;
            }
            *out_codepoint = codepoint;
            *out_source_bytes = index + 1U;
            return true;
        }
        uint32_t digit = UINT32_MAX;
        if (ch >= '0' && ch <= '9') digit = static_cast<uint32_t>(ch - '0');
        else if (base == 16U && ch >= 'a' && ch <= 'f') digit = static_cast<uint32_t>(ch - 'a') + 10U;
        else if (base == 16U && ch >= 'A' && ch <= 'F') digit = static_cast<uint32_t>(ch - 'A') + 10U;
        if (digit == UINT32_MAX || codepoint > (0x10FFFFU - digit) / base) {
            return false;
        }
        codepoint = codepoint * base + digit;
    }
    return false;
}

static esp_err_t lyrics_append_normalized_text(
    const char *begin,
    const char *end,
    char *text_pool,
    size_t text_capacity,
    uint32_t *io_text_used,
    uint32_t *out_text_off,
    bool trim_edges = true)
{
    if (begin == nullptr || end == nullptr || begin > end || text_pool == nullptr ||
        io_text_used == nullptr || out_text_off == nullptr || *io_text_used >= text_capacity) {
        return ESP_ERR_INVALID_ARG;
    }

    const uint32_t text_off = *io_text_used;
    size_t write = text_off;
    size_t cursor = 0U;
    const size_t size = static_cast<size_t>(end - begin);
    bool has_text = false;

    while (cursor < size) {
        uint32_t codepoint = 0U;
        size_t source_bytes = 0U;
        if (!lyrics_decode_html_entity(
                begin + cursor, end, &codepoint, &source_bytes)) {
            const TextEncoding::DecodeResult decoded = TextEncoding::decode_one(
                TextEncoding::Encoding::Utf8,
                reinterpret_cast<const uint8_t *>(begin),
                size,
                cursor,
                &codepoint,
                &source_bytes);
            if (decoded != TextEncoding::DecodeResult::Ok || source_bytes == 0U) {
                return ESP_ERR_INVALID_RESPONSE;
            }
        }
        cursor += source_bytes;

        codepoint = TextEncoding::normalize_plain_text_codepoint(codepoint);
        if (codepoint == 0U) {
            continue;
        }
        if (trim_edges && !has_text && (codepoint == ' ' || codepoint == '\t')) {
            continue;
        }

        char utf8[4] = {};
        const size_t utf8_bytes = TextEncoding::encode_utf8(codepoint, utf8);
        if (utf8_bytes == 0U || write + utf8_bytes + 1U > text_capacity) {
            return ESP_ERR_INVALID_SIZE;
        }
        memcpy(text_pool + write, utf8, utf8_bytes);
        write += utf8_bytes;
        if (codepoint != ' ' && codepoint != '\t') {
            has_text = true;
        }
    }

    while (trim_edges && write > text_off && (text_pool[write - 1U] == ' ' || text_pool[write - 1U] == '\t')) {
        --write;
    }
    text_pool[write] = '\0';
    *out_text_off = text_off;
    *io_text_used = static_cast<uint32_t>(write + 1U);
    return ESP_OK;
}

// Normalize segments before recording byte offsets. Spaces between English
// words are preserved. All buffers are bounded, with no per-word allocations.
static esp_err_t lyrics_append_timed_body(const LyricsLineHeader &h, const char *end,
        char *pool, size_t capacity, uint32_t *text_used,
        LyricsWordRow *words, uint32_t word_capacity, uint32_t *word_used)
{
    const uint32_t text_begin = *text_used, checkpoint = *word_used;
    const uint32_t base = h.times[0];
    bool valid = words != nullptr;
    bool have_cue = h.style == LyricsBodyStyle::Square;
    uint32_t cue_start = base, cue_duration = LYRICS_UNKNOWN_END;
    const bool suffix = h.style == LyricsBodyStyle::Suffix;
    const char *segment = h.body;
    auto append = [&](const char *begin, const char *finish, bool timed,
                      uint32_t start, uint32_t duration, uint32_t next) -> esp_err_t {
        uint32_t off = 0;
        const esp_err_t ret = lyrics_append_normalized_text(
            begin, finish, pool, capacity, text_used, &off, false);
        if (ret != ESP_OK) return ret;
        --*text_used; // next segment overwrites NUL
        if (*text_used == off) return ESP_OK;
        if (!timed) {
            for (uint32_t i = off; i < *text_used; ++i)
                if (pool[i] != ' ' && pool[i] != '\t') valid = false;
            return ESP_OK;
        }
        if (!valid) return ESP_OK;
        if (start < base || *word_used >= word_capacity) {
            valid = false; return ESP_OK;
        }
        uint32_t finish_ms = LYRICS_UNKNOWN_END;
        if (duration != LYRICS_UNKNOWN_END) {
            if (duration > UINT32_MAX - start) { valid = false; return ESP_OK; }
            finish_ms = start + duration;
            if (h.duration != LYRICS_UNKNOWN_END && finish_ms - base > h.duration) {
                valid = false; return ESP_OK;
            }
        } else if (next != LYRICS_UNKNOWN_END) {
            if (next < start) { valid = false; return ESP_OK; }
            finish_ms = next;
        }
        if (*word_used > checkpoint) {
            const auto &prev = words[*word_used - 1U];
            if (start - base < prev.start_ms ||
                (prev.end_ms != LYRICS_UNKNOWN_END && start - base < prev.end_ms)) {
                valid = false; return ESP_OK;
            }
        }
        words[(*word_used)++] = {start - base,
            finish_ms == LYRICS_UNKNOWN_END ? LYRICS_UNKNOWN_END : finish_ms - base,
            off - text_begin, *text_used - text_begin};
        return ESP_OK;
    };
    for (const char *p = h.body; p < end;) {
        const char *after = nullptr;
        uint32_t start = 0, duration = 0;
        if (!lyrics_read_word_tag(p, end, h.style, &after, &start, &duration)) {
            ++p; continue;
        }
        const esp_err_t ret = suffix
            ? append(segment, p, true, start, duration, LYRICS_UNKNOWN_END)
            : append(segment, p, have_cue, cue_start, cue_duration, start);
        if (ret != ESP_OK) return ret;
        have_cue = true;
        cue_start = start;
        cue_duration = duration;
        segment = after;
        p = after;
    }
    const esp_err_t ret = append(segment, end, !suffix && have_cue, cue_start, cue_duration,
                                 LYRICS_UNKNOWN_END);
    if (ret != ESP_OK) return ret;
    pool[(*text_used)++] = '\0';
    if (!valid) *word_used = checkpoint;
    return ESP_OK;
}

static esp_err_t lyrics_parse_utf8_lrc(const char *data, size_t size, LyricsDocument *out)
{
    if (!data || !size || !out) return ESP_ERR_INVALID_ARG;
    if (size > 3U * LYRICS_FILE_MAX_BYTES) return ESP_ERR_INVALID_SIZE;
    int32_t offset = 0;
    size_t row_capacity = 0, word_capacity = 0;
    const char *end = data + size;
    for (const char *p = data; p < end;) {
        const char *line_end = lyrics_line_end(p, end);
        const auto h = lyrics_read_header(p, line_end, &offset);
        row_capacity += h.count;
        if (row_capacity > LYRICS_MAX_ROWS) return ESP_ERR_INVALID_SIZE;
        if (h.count && h.style != LyricsBodyStyle::Plain) {
            if (word_capacity < LYRICS_MAX_WORDS) ++word_capacity;
            for (const char *q = h.body; q < line_end && word_capacity < LYRICS_MAX_WORDS;) {
                const char *after = nullptr;
                uint32_t time, duration;
                if (lyrics_read_word_tag(q, line_end, h.style, &after, &time, &duration)) {
                    ++word_capacity; q = after;
                } else ++q;
            }
        }
        p = lyrics_next_line(line_end, end);
    }
    if (!row_capacity) return ESP_ERR_NOT_FOUND;
    LyricsDocument doc = {};
    doc.offset_ms = offset;
    doc.lines = static_cast<LyricsLineRow *>(lyrics_psram_alloc(row_capacity * sizeof(LyricsLineRow)));
    doc.text_pool = static_cast<char *>(lyrics_psram_alloc(size + 4U));
    doc.words = static_cast<LyricsWordRow *>(lyrics_psram_alloc(word_capacity * sizeof(LyricsWordRow)));
    if (!doc.lines || !doc.text_pool) {
        lyrics_document_release(&doc);
        return ESP_ERR_NO_MEM;
    }
    if (!doc.words) word_capacity = 0; // optional word timing -> plain text
    doc.text_pool[0] = '\0';
    uint32_t text_used = 1U, row_used = 0U, word_used = 0U;
    for (const char *p = data; p < end;) {
        const char *line_end = lyrics_line_end(p, end);
        const auto h = lyrics_read_header(p, line_end, nullptr);
        if (h.count) {
            const char *finish = line_end;
            while (finish > h.body && (finish[-1] == ' ' || finish[-1] == '\t')) --finish;
            uint32_t off = text_used;
            const uint32_t word_start = word_used;
            esp_err_t ret = h.style == LyricsBodyStyle::Plain
                ? lyrics_append_normalized_text(h.body, finish, doc.text_pool, size + 4U, &text_used, &off)
                : lyrics_append_timed_body(h, finish, doc.text_pool, size + 4U, &text_used,
                    doc.words, static_cast<uint32_t>(word_capacity), &word_used);
            if (ret != ESP_OK) {
                lyrics_document_release(&doc);
                return ret;
            }
            if (!doc.text_pool[off]) {
                text_used = off; word_used = word_start;
            } else {
                for (size_t i = 0; i < h.count; ++i) {
                    const int64_t raw = static_cast<int64_t>(h.times[i]) + offset;
                    const uint32_t adjusted = static_cast<uint32_t>(
                        std::max<int64_t>(0, std::min<int64_t>(UINT32_MAX, raw)));
                    doc.lines[row_used] = {adjusted, h.times[i], off, word_start,
                                          word_used - word_start, row_used, h.duration};
                    ++row_used;
                }
            }
        }
        p = lyrics_next_line(line_end, end);
    }
    if (!row_used) {
        lyrics_document_release(&doc);
        return ESP_ERR_NOT_FOUND;
    }
    qsort(doc.lines, row_used, sizeof(LyricsLineRow), lyrics_line_compare);
    // Collapse identical repeated lyrics, but retain up to three distinct rows
    // at the same timestamp in stable exporter order.
    uint32_t kept = 0U, group_begin = 0U;
    for (uint32_t i = 0; i < row_used; ++i) {
        if (!kept || doc.lines[i].time_ms != doc.lines[kept-1U].time_ms) group_begin = kept;
        if (kept - group_begin >= 1U + LYRICS_MAX_ALTERNATES) continue;
        bool duplicate = false;
        for (uint32_t j = group_begin; j < kept; ++j) {
            if (!strcmp(doc.text_pool + doc.lines[i].text_off, doc.text_pool + doc.lines[j].text_off)) {
                // Prefer timed version of the same text when it is present.
                if (!doc.lines[j].word_count && doc.lines[i].word_count) doc.lines[j] = doc.lines[i];
                duplicate = true;
                break;
            }
        }
        if (!duplicate) doc.lines[kept++] = doc.lines[i];
    }
    row_used = kept;
    // Keep simultaneous alternatives as independent rows in one time group.
    uint32_t groups = 1U;
    for (uint32_t i = 1; i < row_used; ++i)
        if (doc.lines[i].time_ms != doc.lines[i-1].time_ms) ++groups;
    if (groups != row_used) {
        doc.groups = static_cast<uint32_t *>(lyrics_psram_alloc(groups * sizeof(uint32_t)));
        if (doc.groups) {
            uint32_t group = 0;
            for (uint32_t i = 0; i < row_used; ++i)
                if (!i || doc.lines[i].time_ms != doc.lines[i-1].time_ms)
                    doc.groups[group++] = i;
        } else {
            // Memory pressure: keep first variant, drop optional alternatives.
            uint32_t compact = 0;
            for (uint32_t i = 0; i < row_used; ++i)
                if (!compact || doc.lines[i].time_ms != doc.lines[compact-1].time_ms)
                    doc.lines[compact++] = doc.lines[i];
            row_used = compact;
        }
    }
    doc.line_count = groups;
    doc.row_count = row_used;
    doc.word_count = word_used;
    doc.text_pool_size = text_used;
    if (!word_used) { heap_caps_free(doc.words); doc.words = nullptr; }
    *out = doc;
    return ESP_OK;
}

static uint32_t lyrics_group_first(const LyricsDocument &doc, uint32_t index)
{
    return doc.groups ? doc.groups[index] : index;
}

static const LyricsLineRow &lyrics_group_row(const LyricsDocument &doc, uint32_t index)
{
    return doc.lines[lyrics_group_first(doc, index)];
}

static void lyrics_copy_utf8(char *dest, size_t capacity, const char *src)
{
    if (!capacity) return;
    size_t n = std::min(strlen(src), capacity - 1U);
    while (n && (static_cast<unsigned char>(src[n]) & 0xc0U) == 0x80U) --n;
    memcpy(dest, src, n);
    dest[n] = '\0';
}

static void lyrics_project_words(const LyricsDocument &doc, const LyricsLineRow &line,
                                 uint64_t position_ms, LyricsWindowLine *dest)
{
    if (!doc.words || !line.word_count || line.word_start > doc.word_count ||
        line.word_count > doc.word_count - line.word_start) return;
    const uint32_t text_bytes = static_cast<uint32_t>(strlen(dest->text));
    const int64_t origin = static_cast<int64_t>(line.raw_time_ms) + doc.offset_ms;
    const uint64_t elapsed = origin < 0
        ? std::min<uint64_t>(position_ms, UINT32_MAX) + static_cast<uint64_t>(-origin)
        : position_ms >= static_cast<uint64_t>(origin) ? position_ms - origin : 0;
    dest->word_timed = true;
    for (uint32_t i = 0; i < line.word_count; ++i) {
        const auto &word = doc.words[line.word_start + i];
        if (word.start_ms > elapsed || word.begin_byte >= text_bytes) break;
        const uint16_t begin = static_cast<uint16_t>(word.begin_byte);
        const uint16_t finish = static_cast<uint16_t>(std::min(word.end_byte, text_bytes));
        if (word.end_ms == LYRICS_UNKNOWN_END || word.end_ms <= elapsed ||
            word.end_ms == word.start_ms) {
            dest->completed_utf8_bytes = finish;
            continue;
        }
        dest->active_word_begin = begin;
        dest->active_word_end = finish;
        dest->active_word_progress_permille = static_cast<uint16_t>(
            (elapsed - word.start_ms) * 1000ULL / (word.end_ms - word.start_ms));
        break;
    }
}

static esp_err_t lyrics_parse_lrc(char *data, size_t size, LyricsDocument *out_document)
{
    if (data == nullptr || size == 0U || out_document == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    TextEncoding::Detection detected = {};
    esp_err_t ret = TextEncoding::detect(
        reinterpret_cast<const uint8_t *>(data), size, &detected);
    if (ret != ESP_OK) {
        return ret;
    }

    if (detected.encoding == TextEncoding::Encoding::Utf8) {
        return lyrics_parse_utf8_lrc(
            data + detected.bom_bytes, size - detected.bom_bytes, out_document);
    }

    // TextEncoding's generic converter can fall back to internal RAM. Lyrics
    // are optional, so convert into an exact-size PSRAM-only buffer instead.
    const auto *source = reinterpret_cast<const uint8_t *>(data);
    size_t utf8_size = 0U;
    for (size_t pos = detected.bom_bytes; pos < size;) {
        uint32_t cp = 0U;
        size_t used = 0U;
        char bytes[4] = {};
        if (TextEncoding::decode_one(detected.encoding, source, size, pos, &cp, &used)
                != TextEncoding::DecodeResult::Ok || !used) return ESP_ERR_INVALID_RESPONSE;
        const size_t n = TextEncoding::encode_utf8(cp, bytes);
        if (!n || utf8_size > 3U * LYRICS_FILE_MAX_BYTES - n) return ESP_ERR_INVALID_SIZE;
        utf8_size += n;
        pos += used;
    }
    char *utf8 = static_cast<char *>(lyrics_psram_alloc(utf8_size + 1U));
    if (!utf8) return ESP_ERR_NO_MEM;
    size_t write = 0;
    for (size_t pos = detected.bom_bytes; pos < size;) {
        uint32_t cp = 0U;
        size_t used = 0U;
        char bytes[4] = {};
        if (TextEncoding::decode_one(detected.encoding, source, size, pos, &cp, &used)
                != TextEncoding::DecodeResult::Ok || !used) {
            heap_caps_free(utf8);
            return ESP_ERR_INVALID_RESPONSE;
        }
        const size_t n = TextEncoding::encode_utf8(cp, bytes);
        if (!n || n > utf8_size - write) {
            heap_caps_free(utf8);
            return ESP_ERR_INVALID_SIZE;
        }
        memcpy(utf8 + write, bytes, n);
        write += n;
        pos += used;
    }
    utf8[write] = '\0';
    ESP_LOGI(TAG, "LRC编码转换：%s -> UTF-8，source=%uB utf8=%uB",
        TextEncoding::encoding_name(detected.encoding),
        static_cast<unsigned>(size), static_cast<unsigned>(utf8_size));
    ret = lyrics_parse_utf8_lrc(utf8, utf8_size, out_document);
    heap_caps_free(utf8);
    return ret;
}

static const char *lyrics_document_text(const LyricsDocument &document, uint32_t offset)
{
    if (document.text_pool == nullptr || offset >= document.text_pool_size) {
        return "";
    }
    return document.text_pool + offset;
}

static void lyrics_task(void *arg)
{
    (void)arg;
    LyricsLoadRequest request = {};
    for (;;) {
        if (xQueueReceive(g_queue, &request, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        lyrics_mark_loading(request);

        char path[512] = {};
        LyricsDocument parsed = {};
        esp_err_t ret = ESP_ERR_NOT_FOUND;
        esp_err_t last_error = ESP_ERR_NOT_FOUND;
        // Prefer editable rich local files; retain the indexed LRC and basename
        // LRC as fallbacks. NAS continues using its indexed external locator.
        static constexpr const char *extensions[] = {".eslrc", ".yrc", ".qrc", nullptr, ".lrc"};
        for (const char *extension : extensions) {
            if (!lyrics_request_is_latest(request.request_id)) {
                ret = ESP_ERR_INVALID_STATE;
                break;
            }
            if (request.is_nas && extension) continue;
            const bool found = extension
                ? lyrics_copy_sibling_path(request, extension, path, sizeof(path))
                : lyrics_copy_external_lrc_path(request, path, sizeof(path));
            if (!found) continue;
            char *file_data = nullptr;
            size_t file_size = 0U;
            ret = request.is_nas
                ? lyrics_read_nas_lrc(request, path, &file_data, &file_size)
                : lyrics_read_file(request, path, &file_data, &file_size);
            if (ret == ESP_OK) ret = lyrics_parse_lrc(file_data, file_size, &parsed);
            heap_caps_free(file_data);
            if (ret == ESP_OK || ret == ESP_ERR_INVALID_STATE) break;
            if (ret != ESP_ERR_NOT_FOUND) {
                last_error = ret;
                ESP_LOGW(TAG, "歌词候选读取/解析失败，尝试后备：%s err=%s", path, esp_err_to_name(ret));
            }
        }
        if (!lyrics_request_is_latest(request.request_id)) {
            lyrics_document_release(&parsed);
            continue;
        }
        if (ret != ESP_OK) {
            if (ret == ESP_ERR_INVALID_STATE) continue;
            if (last_error != ESP_ERR_NOT_FOUND) ret = last_error;
            const LyricsLoadState state = ret == ESP_ERR_NOT_FOUND ? LyricsLoadState::NoLyrics :
                ret == ESP_ERR_NOT_SUPPORTED ? LyricsLoadState::Unsupported : LyricsLoadState::Failed;
            lyrics_publish_state(request, state, ret, nullptr);
            continue;
        }

        parsed.catalog_generation = request.catalog_generation;
        parsed.track_index = request.track_index;
        parsed.is_nas = request.is_nas;
        const uint32_t line_count = parsed.line_count;
        const uint32_t pool_size = parsed.text_pool_size;
        const uint32_t word_count = parsed.word_count;
        const uint32_t row_count = parsed.row_count;
        lyrics_publish_state(request, LyricsLoadState::Ready, ESP_OK, &parsed);
        ESP_LOGI(TAG, "歌词已就绪：track=%lu lines=%lu rows=%lu words=%lu text_pool=%luB path=%s",
            static_cast<unsigned long>(request.track_index),
            static_cast<unsigned long>(line_count), static_cast<unsigned long>(row_count),
            static_cast<unsigned long>(word_count), static_cast<unsigned long>(pool_size), path);
    }
}

} // namespace

const char *lyrics_load_state_name_cn(LyricsLoadState state)
{
    switch (state) {
        case LyricsLoadState::Idle: return "空闲";
        case LyricsLoadState::Loading: return "加载中";
        case LyricsLoadState::Ready: return "就绪";
        case LyricsLoadState::NoLyrics: return "无歌词";
        case LyricsLoadState::Unsupported: return "不支持";
        case LyricsLoadState::Failed: return "失败";
    }
    return "未知";
}

esp_err_t lyrics_service_start()
{
    if (g_ready) {
        return ESP_OK;
    }
    g_mutex = xSemaphoreCreateMutex();
    g_queue = xQueueCreate(1, sizeof(LyricsLoadRequest));
    if (g_mutex == nullptr || g_queue == nullptr) {
        if (g_queue != nullptr) vQueueDelete(g_queue);
        if (g_mutex != nullptr) vSemaphoreDelete(g_mutex);
        g_queue = nullptr;
        g_mutex = nullptr;
        return ESP_ERR_NO_MEM;
    }

    const BaseType_t created = xTaskCreatePinnedToCore(
        lyrics_task,
        "LyricsTask",
        LYRICS_TASK_STACK,
        nullptr,
        LYRICS_TASK_PRIORITY,
        &g_task,
        LYRICS_TASK_CORE);
    if (created != pdPASS) {
        vQueueDelete(g_queue);
        vSemaphoreDelete(g_mutex);
        g_queue = nullptr;
        g_mutex = nullptr;
        return ESP_ERR_NO_MEM;
    }

    g_ready = true;
#if APP_DIAG_BOOT_VERBOSE
    ESP_LOGI(TAG,
        "LyricsTask 已启动：core=%d priority=%u stack=%uB chunk=%uB FLAC安全水位=%u%%，External LRC=UTF-8/UTF-16(BOM)/GBK",
        static_cast<int>(LYRICS_TASK_CORE),
        static_cast<unsigned>(LYRICS_TASK_PRIORITY),
        static_cast<unsigned>(LYRICS_TASK_STACK),
        static_cast<unsigned>(LYRICS_READ_CHUNK_BYTES),
        static_cast<unsigned>(LYRICS_FLAC_SAFE_PERCENT));
#endif
    return ESP_OK;
}

bool lyrics_service_is_ready()
{
    return g_ready;
}

bool lyrics_service_prepare_storage_handoff(TickType_t timeout_ticks)
{
    if (!g_ready) return true;

    if (g_mutex != nullptr && xSemaphoreTake(g_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        g_storage_handoff = true;
        // 让正在读的 request 在下一个 2KB slice 退出；队列中的旧请求也不再成为 latest。
        ++g_latest_request_id;
        if (g_latest_request_id == 0U) g_latest_request_id = 1U;
        xSemaphoreGive(g_mutex);
    } else {
        g_storage_handoff = true;
    }
    if (g_queue != nullptr) xQueueReset(g_queue);

    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        {
            StorageSdLockGuard guard(pdMS_TO_TICKS(20));
            if (guard && !g_sd_file_open) return true;
        }
        if (timeout_ticks != portMAX_DELAY && xTaskGetTickCount() - start >= timeout_ticks) {
            ESP_LOGE(TAG, "USB接管等待歌词文件关闭超时");
            return false;
        }
        vTaskDelay(1);
    }
}

void lyrics_service_resume_storage_after_handoff()
{
    g_storage_handoff = false;
}

bool lyrics_service_request_track(uint32_t track_index)
{
    const bool is_nas = player_state_get_source() == PlayerMediaSource::Nas;
    if (g_storage_handoff || !g_ready || g_queue == nullptr || g_mutex == nullptr ||
        (is_nas ? (!nas_library_source_ready() || track_index >= nas_library_source_track_count())
                : (!media_catalog_v2_ready() || track_index >= media_catalog_v2_current()->track_count))) {
        return false;
    }

    LyricsLoadRequest request = {};
    request.catalog_generation = is_nas ? nas_library_source_generation() : media_catalog_v2_generation();
    request.track_index = track_index;
    request.is_nas = is_nas;

    if (xSemaphoreTake(g_mutex, portMAX_DELAY) != pdTRUE) {
        return false;
    }

    // 同一 Catalog 的同一首歌词若已经得到稳定结果，直接复用现有文档/状态。
    // Failed 仍允许重试；Loading 不在这里去重，因为 USB/TF 存储接管可能取消正在读取的请求，
    // 此时必须允许恢复后重新提交，而不能被一个已经失效的 Loading 状态永久挡住。
    const bool same_track =
        g_loading_generation == request.catalog_generation &&
        g_loading_track == request.track_index &&
        g_loading_is_nas == request.is_nas;
    if (same_track &&
        (g_state == LyricsLoadState::Ready ||
         g_state == LyricsLoadState::NoLyrics ||
         g_state == LyricsLoadState::Unsupported)) {
        xSemaphoreGive(g_mutex);
        return true;
    }

    request.request_id = g_next_request_id++;
    if (g_next_request_id == 0U) {
        g_next_request_id = 1U;
    }
    g_latest_request_id = request.request_id;
    g_state = LyricsLoadState::Loading;
    g_result = ESP_OK;
    g_loading_generation = request.catalog_generation;
    g_loading_track = request.track_index;
    g_loading_is_nas = request.is_nas;
    ++g_revision;
    xSemaphoreGive(g_mutex);

    return xQueueOverwrite(g_queue, &request) == pdPASS;
}

bool lyrics_service_get_window(uint32_t track_index, uint64_t position_ms, LyricsWindowSnapshot *out_snapshot, uint8_t variant)
{
    if (!g_ready || g_mutex == nullptr || out_snapshot == nullptr) {
        return false;
    }
    *out_snapshot = {};

    if (xSemaphoreTake(g_mutex, portMAX_DELAY) != pdTRUE) {
        return false;
    }

    out_snapshot->state = g_state;
    out_snapshot->result = g_result;
    out_snapshot->revision = g_revision;
    out_snapshot->catalog_generation = g_loading_generation;
    out_snapshot->track_index = g_loading_track;
    out_snapshot->is_nas = g_loading_is_nas;

    if (g_state != LyricsLoadState::Ready || g_document.track_index != track_index ||
        g_document.is_nas != (player_state_get_source() == PlayerMediaSource::Nas) ||
        g_document.catalog_generation != g_loading_generation ||
        g_document.lines == nullptr || g_document.line_count == 0U) {
        xSemaphoreGive(g_mutex);
        return true;
    }

    out_snapshot->line_count = g_document.line_count;
    uint32_t current = UINT32_MAX;
    uint32_t low = 0U;
    uint32_t high = g_document.line_count;
    while (low < high) {
        const uint32_t mid = low + (high - low) / 2U;
        if (static_cast<uint64_t>(lyrics_group_row(g_document, mid).time_ms) <= position_ms) {
            low = mid + 1U;
        } else {
            high = mid;
        }
    }
    if (low > 0U) {
        current = low - 1U;
    }
    out_snapshot->current_line_index = current;

    // 五行窗口固定把“当前行”放在中间槽位。歌曲开头/结尾用空白占位，
    // 不让第一句突然顶到最上面，也避免最后几句上下跳位。
    const int64_t center_index = current == UINT32_MAX ? 0 : static_cast<int64_t>(current);
    for (size_t slot = 0U; slot < LYRICS_VIEW_WINDOW_LINES; ++slot) {
        const int64_t line_index_signed = center_index + static_cast<int64_t>(slot) - 2;
        if (line_index_signed < 0 || line_index_signed >= static_cast<int64_t>(g_document.line_count)) {
            continue;
        }
        const uint32_t line_index = static_cast<uint32_t>(line_index_signed);
        LyricsWindowLine &dest = out_snapshot->lines[slot];
        const uint32_t first = lyrics_group_first(g_document, line_index);
        const uint32_t next = line_index + 1U < g_document.line_count
            ? lyrics_group_first(g_document, line_index + 1U) : g_document.row_count;
        const uint32_t variants = std::min<uint32_t>(next - first, 1U + LYRICS_MAX_ALTERNATES);
        const LyricsLineRow &source = g_document.lines[first + (variant < variants ? variant : 0U)];
        dest.valid = true;
        dest.current = line_index == current;
        dest.time_ms = source.time_ms;
        if (source.duration_ms != LYRICS_UNKNOWN_END) {
            const int64_t end_ms = static_cast<int64_t>(source.raw_time_ms) +
                g_document.offset_ms + source.duration_ms;
            dest.end_ms = static_cast<uint32_t>(std::max<int64_t>(0, std::min<int64_t>(UINT32_MAX, end_ms)));
            dest.has_explicit_end = true;
        } else if (line_index + 1U < g_document.line_count) {
            dest.end_ms = lyrics_group_row(g_document, line_index + 1U).time_ms;
        }
        lyrics_copy_utf8(dest.text, sizeof(dest.text),
                         lyrics_document_text(g_document, source.text_off));
        if (dest.current) {
            lyrics_project_words(g_document, source, position_ms, &dest);
            out_snapshot->alternate_count = static_cast<uint8_t>(variants - 1U);
        }
    }

    xSemaphoreGive(g_mutex);
    return true;
}

