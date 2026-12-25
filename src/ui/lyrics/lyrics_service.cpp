#include "lyrics_service.h"

#include <algorithm>
#include <new>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "device_settings.h"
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

enum class LyricsRole : uint8_t { Original, Translation, Romanization, Unknown };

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
    LyricsDocument *translation = nullptr;
    LyricsDocument *romanization = nullptr;
    LyricsRole layout[3] = {};
    uint8_t layout_count = 0;
    uint8_t widest_group = 1;
    bool lddc_export = false;
    bool typed_groups = false;
    bool untyped_groups = false;
    bool explicit_gaps = false; // SRT/ASS have independent start and end times.
    bool unsynced = false; // real text, never fabricate playback timestamps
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
static LyricsDisplayMode g_display_mode = LyricsDisplayMode::Original;
static_assert(static_cast<uint8_t>(LyricsDisplayMode::Count)-1U == DEVICE_LYRICS_MODE_MAX,
              "Persisted lyrics mode values must remain stable");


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
    if (doc->translation) {
        lyrics_document_release(doc->translation);
        heap_caps_free(doc->translation);
    }
    if (doc->romanization) {
        lyrics_document_release(doc->romanization);
        heap_caps_free(doc->romanization);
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

    if (g_storage_handoff || request.request_id != g_latest_request_id) {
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
    size_t *out_size,
    uint64_t offset = 0U,
    uint32_t range_size = 0U)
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

    const uint64_t actual = info.st_size > 0 ? static_cast<uint64_t>(info.st_size) : 0U;
    const uint64_t wanted_size = range_size ? range_size : actual;
    if (!wanted_size || wanted_size > LYRICS_FILE_MAX_BYTES || offset > actual ||
        wanted_size > actual-offset || offset > static_cast<uint64_t>(LONG_MAX)) {
        return ESP_ERR_INVALID_SIZE;
    }

    const size_t size = static_cast<size_t>(wanted_size);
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
        if (file != nullptr && offset && fseek(file,static_cast<long>(offset),SEEK_SET)!=0) {
            fclose(file);
            file=nullptr;
        }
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

// Optional FakePod layout declaration: [fakepod:roma,orig,ts] etc.
// It is deliberately independent of lyric language/script heuristics.
static void lyrics_read_layout_tag(const char *p, const char *end, LyricsDocument *doc)
{
    static constexpr char kLddc[] = "[tool:LDDC";
    static constexpr char kLayout[] = "[fakepod:";
    const size_t size = static_cast<size_t>(end - p);
    if (size > sizeof(kLddc) - 1U && !memcmp(p, kLddc, sizeof(kLddc) - 1U) &&
        (p[sizeof(kLddc)-1U] == ' ' || p[sizeof(kLddc)-1U] == ']')) {
        doc->lddc_export = true;
    }
    if (size <= sizeof(kLayout) || memcmp(p, kLayout, sizeof(kLayout)-1U) || end[-1] != ']') return;
    p += sizeof(kLayout) - 1U;
    --end;
    LyricsRole roles[3] = {};
    uint8_t count = 0, seen = 0;
    while (p < end && count < 3U) {
        const char *comma = static_cast<const char *>(memchr(p, ',', end - p));
        const char *last = comma ? comma : end;
        const size_t len = static_cast<size_t>(last-p);
        LyricsRole role = LyricsRole::Unknown;
        if (len == 4 && !memcmp(p, "orig", 4)) role = LyricsRole::Original;
        else if (len == 2 && !memcmp(p, "ts", 2)) role = LyricsRole::Translation;
        else if (len == 4 && !memcmp(p, "roma", 4)) role = LyricsRole::Romanization;
        else return;
        const uint8_t bit = 1U << static_cast<uint8_t>(role);
        if (seen & bit) return;
        seen |= bit;
        roles[count++] = role;
        p = comma ? comma + 1 : end;
        if (comma && p == end) return;
    }
    if (p != end || !(seen & 1U) || count < 2U) return;
    memcpy(doc->layout, roles, count * sizeof(LyricsRole));
    doc->layout_count = count;
}

static esp_err_t lyrics_finalize_document(LyricsDocument &doc,uint32_t row_used,
        uint32_t word_used,uint32_t text_used,LyricsDocument *out)
{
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
    // A 3-line LDDC export normally uses roma/orig/ts, but customized or
    // partial exports are ambiguous. Explicit FakePod metadata overrides it.
    for (uint32_t gi = 0; gi < groups; ++gi) {
        const uint32_t first = doc.groups ? doc.groups[gi] : gi;
        const uint32_t next = gi + 1U == groups ? row_used :
            (doc.groups ? doc.groups[gi+1U] : gi+1U);
        doc.widest_group = std::max<uint8_t>(doc.widest_group, static_cast<uint8_t>(next-first));
    }
    if (!doc.layout_count && doc.lddc_export && doc.widest_group == 3U) {
        doc.layout[0] = LyricsRole::Romanization;
        doc.layout[1] = LyricsRole::Original;
        doc.layout[2] = LyricsRole::Translation;
        doc.layout_count = 3U;
    }
    if (!doc.layout_count && doc.lddc_export && doc.widest_group == 2U) {
        // Default LDDC orig/translation export: original can have many word
        // cues while the translation is a single timed sentence. Only use
        // this layout when all *informative* pairs agree; otherwise retain
        // neutral alternatives. Explicit layout tags are preferred.
        bool evidence = false, conflict = false;
        for (uint32_t gi = 0; gi < groups; ++gi) {
            const uint32_t first = doc.groups ? doc.groups[gi] : gi;
            const uint32_t next = gi + 1U == groups ? row_used :
                (doc.groups ? doc.groups[gi+1U] : gi+1U);
            if (next-first != 2U) continue;
            const auto a = doc.lines[first].word_count;
            const auto b = doc.lines[first+1U].word_count;
            if (a > 1U && b <= 1U) evidence = true;
            else if (b > 1U) conflict = true;
        }
        if (evidence && !conflict) {
            doc.layout[0] = LyricsRole::Original;
            doc.layout[1] = LyricsRole::Translation;
            doc.layout_count = 2U;
        }
    }
    for (uint32_t gi = 0; gi < groups; ++gi) {
        const uint32_t first = doc.groups ? doc.groups[gi] : gi;
        const uint32_t next = gi + 1U == groups ? row_used :
            (doc.groups ? doc.groups[gi+1U] : gi+1U);
        if (next-first > 1U) {
            if (next-first == doc.layout_count) doc.typed_groups = true;
            else doc.untyped_groups = true;
        }
    }
    doc.word_count = word_used;
    doc.text_pool_size = text_used;
    if (!word_used) { heap_caps_free(doc.words); doc.words = nullptr; }
    *out = doc;
    return ESP_OK;
}

static esp_err_t lyrics_parse_utf8_lrc(const char *data, size_t size, LyricsDocument *out)
{
    if (!data || !size || !out) return ESP_ERR_INVALID_ARG;
    if (size > 3U * LYRICS_FILE_MAX_BYTES) return ESP_ERR_INVALID_SIZE;
    int32_t offset = 0;
    LyricsDocument doc = {};
    size_t row_capacity = 0, word_capacity = 0;
    const char *end = data + size;
    for (const char *p = data; p < end;) {
        const char *line_end = lyrics_line_end(p, end);
        lyrics_read_layout_tag(p, line_end, &doc);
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
    return lyrics_finalize_document(doc,row_used,word_used,text_used,out);
}

#include "lyrics_subtitle_parser.inc"
#include "lyrics_embedded_parser.inc"

static uint32_t lyrics_group_first(const LyricsDocument &doc, uint32_t index)
{
    return doc.groups ? doc.groups[index] : index;
}

static const LyricsLineRow &lyrics_group_row(const LyricsDocument &doc, uint32_t index)
{
    return doc.lines[lyrics_group_first(doc, index)];
}

static uint32_t lyrics_group_variants(const LyricsDocument &doc, uint32_t group)
{
    const uint32_t first = lyrics_group_first(doc, group);
    const uint32_t end = group + 1U < doc.line_count
        ? lyrics_group_first(doc, group+1U) : doc.row_count;
    return end - first;
}

static const LyricsLineRow *lyrics_role_row(const LyricsDocument &doc, uint32_t group,
                                            LyricsRole role)
{
    const uint32_t first = lyrics_group_first(doc, group);
    const uint32_t count = lyrics_group_variants(doc, group);
    if (count > 1U && count == doc.layout_count) {
        for (uint32_t i = 0; i < count; ++i)
            if (doc.layout[i] == role) return &doc.lines[first+i];
    }
    // Single-line / ambiguous groups keep original file order. Never assign an
    // uncertain second line to a semantic role.
    if (role != LyricsRole::Original) return nullptr;
    if (count <= 1U) return &doc.lines[first];
    // 部分时间组少了一条（如缺翻译）时无法按 layout 下标映射，而三行导出文件的
    // 组内顺序是“罗马音 / 原文 / 翻译”，直接取首行会把引子行显示成罗马音。
    // 这里按字符构成判断：原文多为中日文，罗马音几乎全 ASCII，取非 ASCII 比例
    // 最高的最早一行；两者都是中日文时也会优先靠前的原文。
    const LyricsLineRow *best = &doc.lines[first];
    int32_t best_score = -1;
    for (uint32_t i = 0; i < count; ++i) {
        const char *text = "";
        if (doc.text_pool && doc.lines[first+i].text_off < doc.text_pool_size)
            text = doc.text_pool + doc.lines[first+i].text_off;
        int32_t total = 0;
        int32_t wide = 0;
        for (const unsigned char *p = reinterpret_cast<const unsigned char *>(text); *p; ++p) {
            if ((*p & 0xC0U) == 0x80U) continue;
            ++total;
            if (*p >= 0x80U) ++wide;
        }
        const int32_t score = total > 0 ? wide * 1000 / total : 0;
        if (score > best_score) {
            best_score = score;
            best = &doc.lines[first+i];
        }
    }
    return best;
}

static const LyricsLineRow &lyrics_alternate_row(const LyricsDocument &doc, uint32_t group,
                                                 uint8_t alternate)
{
    const LyricsLineRow *primary = lyrics_role_row(doc, group, LyricsRole::Original);
    const uint32_t first = lyrics_group_first(doc, group);
    const uint32_t count = lyrics_group_variants(doc, group);
    if (alternate) {
        for (uint32_t i = 0; i < count; ++i) {
            const auto *row = &doc.lines[first+i];
            if (row != primary && --alternate == 0U) return *row;
        }
    }
    return *primary;
}

static uint16_t lyrics_available_modes(const LyricsDocument &doc)
{
    bool translation = doc.translation != nullptr;
    bool roma = doc.romanization != nullptr;
    if (doc.typed_groups) {
        for (uint8_t i = 0; i < doc.layout_count; ++i) {
            translation |= doc.layout[i] == LyricsRole::Translation;
            roma |= doc.layout[i] == LyricsRole::Romanization;
        }
    }
    uint16_t mask = lyrics_mode_bit(LyricsDisplayMode::Original);
    if (translation) mask |= lyrics_mode_bit(LyricsDisplayMode::Translation) |
        lyrics_mode_bit(LyricsDisplayMode::OriginalTranslation);
    if (roma) mask |= lyrics_mode_bit(LyricsDisplayMode::Romanization) |
        lyrics_mode_bit(LyricsDisplayMode::OriginalRomanization);
    if (translation && roma) mask |= lyrics_mode_bit(LyricsDisplayMode::All);
    if (doc.untyped_groups) {
        mask |= lyrics_mode_bit(LyricsDisplayMode::Alternate1);
        if (doc.widest_group > 2U) mask |= lyrics_mode_bit(LyricsDisplayMode::Alternate2);
    }
    return mask;
}

static LyricsDisplayMode lyrics_effective_mode(const LyricsDocument &doc, LyricsDisplayMode wanted)
{
    const uint16_t mask = lyrics_available_modes(doc);
    if (mask & lyrics_mode_bit(wanted)) return wanted;
    // Preserve preference while a song lacks some or all of its language tracks.
    if (wanted == LyricsDisplayMode::All) {
        if (mask & lyrics_mode_bit(LyricsDisplayMode::OriginalTranslation))
            return LyricsDisplayMode::OriginalTranslation;
        if (mask & lyrics_mode_bit(LyricsDisplayMode::OriginalRomanization))
            return LyricsDisplayMode::OriginalRomanization;
    }
    return LyricsDisplayMode::Original;
}

static uint32_t lyrics_group_at(const LyricsDocument &doc, uint64_t time)
{
    uint32_t low = 0U, high = doc.line_count;
    while (low < high) {
        const uint32_t mid = low + (high-low)/2U;
        if (lyrics_group_row(doc, mid).time_ms <= time) low = mid + 1U;
        else high = mid;
    }
    return low ? low-1U : UINT32_MAX;
}

// For combined display a translated line must belong to this original line,
// not merely be the last active sentence. Prefer closest starts within 500 ms
// and disallow reusing a sidecar sentence for the neighboring original line.
static uint32_t lyrics_nearest_group(const LyricsDocument &doc, uint32_t time)
{
    if (!doc.line_count) return UINT32_MAX;
    uint32_t before = lyrics_group_at(doc, time);
    if (before == UINT32_MAX) return 0U;
    if (before + 1U == doc.line_count) return before;
    const uint32_t bt = lyrics_group_row(doc,before).time_ms;
    const uint32_t at = lyrics_group_row(doc,before+1U).time_ms;
    return time-bt <= at-time ? before : before+1U;
}

static const LyricsLineRow *lyrics_matching_sidecar(const LyricsDocument &primary,
        uint32_t group, const LyricsDocument &sidecar)
{
    const uint32_t time = lyrics_group_row(primary,group).time_ms;
    const uint32_t index = lyrics_nearest_group(sidecar,time);
    if (index == UINT32_MAX) return nullptr;
    const uint32_t candidate = lyrics_group_row(sidecar,index).time_ms;
    const uint32_t diff = candidate > time ? candidate-time : time-candidate;
    if (diff > 500U || lyrics_nearest_group(primary,candidate) != group) return nullptr;
    return lyrics_role_row(sidecar,index,LyricsRole::Original);
}

static const LyricsLineRow *lyrics_language_row(const LyricsDocument &primary, uint32_t group,
                                                 LyricsRole role, const LyricsDocument **owner)
{
    const LyricsDocument *sidecar = role == LyricsRole::Translation ? primary.translation :
        role == LyricsRole::Romanization ? primary.romanization : nullptr;
    if (sidecar) {
        const auto *row = lyrics_matching_sidecar(primary,group,*sidecar);
        if (row) { *owner = sidecar; return row; }
    }
    *owner = &primary;
    return lyrics_role_row(primary,group,role);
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
    if (origin > 0 && position_ms < static_cast<uint64_t>(origin)) return;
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

static esp_err_t lyrics_parse_lrc(char *data, size_t size, LyricsDocument *out_document,
                                  LyricsFormat format = LyricsFormat::Lrc)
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

    auto parse_utf8 = [&](const char *utf8,size_t bytes) {
        return format==LyricsFormat::Lrc ? lyrics_parse_utf8_lrc(utf8,bytes,out_document) :
            lyrics_parse_utf8_subtitle(utf8,bytes,format,out_document);
    };
    if (detected.encoding == TextEncoding::Encoding::Utf8) {
        return parse_utf8(data + detected.bom_bytes, size - detected.bom_bytes);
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
    ret = parse_utf8(utf8, utf8_size);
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

// The display deadline is the earliest known line/word end or next line.
static void lyrics_fill_window_line(const LyricsDocument &doc, const LyricsLineRow &row,
        uint32_t group, bool current, uint64_t position_ms, LyricsWindowLine &dest)
{
    dest.valid = true;
    dest.current = current;
    dest.time_ms = row.time_ms;
    if (group+1U < doc.line_count)
        dest.end_ms = lyrics_group_row(doc,group+1U).time_ms;
    auto limit_end = [&](uint32_t relative_end) {
        if (relative_end == LYRICS_UNKNOWN_END) return;
        const int64_t end = int64_t(row.raw_time_ms) + doc.offset_ms + relative_end;
        if (end > dest.time_ms && end < UINT32_MAX) {
            dest.end_ms = std::min(dest.end_ms, static_cast<uint32_t>(end));
            dest.has_explicit_end = true;
        }
    };
    limit_end(row.duration_ms);
    if (doc.words && row.word_count && row.word_start <= doc.word_count &&
        row.word_count <= doc.word_count - row.word_start)
        limit_end(doc.words[row.word_start + row.word_count - 1U].end_ms);
    lyrics_copy_utf8(dest.text,sizeof(dest.text),lyrics_document_text(doc,row.text_off));
    if (current) lyrics_project_words(doc,row,position_ms,&dest);
}

static void lyrics_build_window(const LyricsDocument &primary, uint64_t position_ms,
        LyricsDisplayMode wanted, uint8_t variant, LyricsWindowSnapshot *out,
        LyricsWindowExtras *extras,uint32_t manual_page = 0U)
{
    if (primary.unsynced) {
        out->unsynced=true;
        out->line_count=primary.line_count;
        const uint32_t last_page=(primary.line_count-1U)/LYRICS_VIEW_WINDOW_LINES;
        const uint32_t page=std::min(manual_page,last_page);
        out->current_line_index=page;
        const uint32_t first=page*LYRICS_VIEW_WINDOW_LINES;
        for (size_t slot=0;slot<LYRICS_VIEW_WINDOW_LINES && first+slot<primary.line_count;++slot)
            lyrics_fill_window_line(primary,primary.lines[first+slot],first+slot,false,0,out->lines[slot]);
        return;
    }
    out->available_modes = lyrics_available_modes(primary);
    const auto mode = variant == LYRICS_USE_DISPLAY_MODE ? lyrics_effective_mode(primary,wanted) :
        variant == 1U ? LyricsDisplayMode::Alternate1 :
        variant == 2U ? LyricsDisplayMode::Alternate2 : LyricsDisplayMode::Original;
    out->effective_mode = mode;
    const LyricsDocument *selected = &primary;
    const LyricsRole role = mode == LyricsDisplayMode::Translation ? LyricsRole::Translation :
        mode == LyricsDisplayMode::Romanization ? LyricsRole::Romanization : LyricsRole::Original;
    if (role == LyricsRole::Translation && primary.translation) selected = primary.translation;
    if (role == LyricsRole::Romanization && primary.romanization) selected = primary.romanization;
    const uint8_t alternate = mode == LyricsDisplayMode::Alternate1 ? 1U :
        mode == LyricsDisplayMode::Alternate2 ? 2U : 0U;
    out->line_count = selected->line_count;
    const uint32_t group_at_position = lyrics_group_at(*selected,position_ms);
    uint32_t current = group_at_position;
    if (selected->explicit_gaps && current != UINT32_MAX) {
        const auto &row = lyrics_alternate_row(*selected,current,alternate);
        if (row.duration_ms != LYRICS_UNKNOWN_END &&
            position_ms >= uint64_t(row.time_ms) + row.duration_ms)
            current = UINT32_MAX;
    }
    out->current_line_index = current;
    const int64_t center = group_at_position == UINT32_MAX ? 0 : group_at_position;
    for (size_t slot = 0U; slot < LYRICS_VIEW_WINDOW_LINES; ++slot) {
        const int64_t index = center + static_cast<int64_t>(slot) - 2;
        if (index < 0 || index >= selected->line_count) continue;
        const uint32_t group = static_cast<uint32_t>(index);
        const LyricsLineRow *row = &lyrics_alternate_row(*selected,group,alternate);
        if (!alternate && selected == &primary && role != LyricsRole::Original) {
            const auto *typed = lyrics_role_row(primary,group,role);
            if (typed) row = typed; // missing single-language line falls back to original
        }
        // Keep neighbouring subtitle previews but blank the expired center.
        if (selected->explicit_gaps && current == UINT32_MAX && slot == 2U) continue;
        auto &dest = out->lines[slot];
        lyrics_fill_window_line(*selected,*row,group,group == current,position_ms,dest);
        if (!dest.current) continue;
        out->alternate_count = static_cast<uint8_t>(lyrics_group_variants(*selected,group)-1U);
        if (!extras) continue;
        const bool ts = mode == LyricsDisplayMode::OriginalTranslation || mode == LyricsDisplayMode::All;
        const bool roma = mode == LyricsDisplayMode::OriginalRomanization || mode == LyricsDisplayMode::All;
        const LyricsRole roles[] = {LyricsRole::Translation,LyricsRole::Romanization};
        for (auto companion : roles) {
            if ((companion == LyricsRole::Translation && !ts) ||
                (companion == LyricsRole::Romanization && !roma)) continue;
            const LyricsDocument *owner = nullptr;
            const auto *extra = lyrics_language_row(primary,group,companion,&owner);
            if (!extra || !owner) continue;
            const char *text = lyrics_document_text(*owner,extra->text_off);
            if (!*text || !strcmp(text,dest.text)) continue;
            auto &companion_line = extras->lines[extras->count++];
            const uint32_t own_group = lyrics_group_at(*owner,extra->time_ms);
            lyrics_fill_window_line(*owner,*extra,own_group,true,position_ms,companion_line);
            if (dest.end_ms > companion_line.time_ms)
                companion_line.end_ms = std::min(companion_line.end_ms,dest.end_ms);
        }
    }
}

static LyricsDocument *lyrics_take_optional_document(LyricsDocument *parsed)
{
    auto *slot = static_cast<LyricsDocument *>(lyrics_psram_alloc(sizeof(LyricsDocument)));
    if (!slot) { lyrics_document_release(parsed); return nullptr; }
    new (slot) LyricsDocument(*parsed);
    *parsed = {};
    return slot;
}

static void lyrics_attach_sidecar(const LyricsLoadRequest &request,
                                  LyricsRole role, LyricsDocument *parsed)
{
    // Transfer independent buffers atomically; interrupted reads never change
    // current lyrics or playback state. Allocation occurs outside the mutex.
    auto *slot = lyrics_take_optional_document(parsed);
    if (!slot) {
        ESP_LOGW(TAG,"可选语言歌词索引内存不足，保留原文");
        return;
    }
    bool attached = false;
    if (g_mutex && xSemaphoreTake(g_mutex, portMAX_DELAY) == pdTRUE) {
        if (!g_storage_handoff && request.request_id == g_latest_request_id &&
            g_state == LyricsLoadState::Ready && g_document.track_index == request.track_index &&
            g_document.catalog_generation == request.catalog_generation && g_document.is_nas == request.is_nas) {
            LyricsDocument *&target = role == LyricsRole::Translation
                ? g_document.translation : g_document.romanization;
            if (!target) {
                target = slot;
                ++g_revision;
                attached = true;
            }
        }
        xSemaphoreGive(g_mutex);
    }
    if (!attached) { lyrics_document_release(slot); heap_caps_free(slot); }
}

static void lyrics_load_local_language(const LyricsLoadRequest &request, LyricsRole role,
                                       char *path, size_t path_capacity)
{
    // Named sidecars are opt-in; no new NAS HTTP probes or catalog changes.
    const char *const translation[] = {".translation.lrc", ".trans.lrc"};
    const char *const romanization[] = {".roma.lrc", ".roman.lrc"};
    const char *const *extensions = role == LyricsRole::Translation ? translation : romanization;
    for (size_t i = 0; i < 2U; ++i) {
        if (!lyrics_request_is_latest(request.request_id)) return;
        if (!lyrics_copy_sibling_path(request,extensions[i],path,path_capacity)) continue;
        char *data = nullptr;
        size_t size = 0;
        esp_err_t ret = lyrics_read_file(request,path,&data,&size);
        LyricsDocument doc = {};
        if (ret == ESP_OK) ret = lyrics_parse_lrc(data,size,&doc);
        heap_caps_free(data);
        if (ret == ESP_OK) {
            lyrics_attach_sidecar(request,role,&doc);
            ESP_LOGI(TAG,"可选语言歌词已解析：%s",path);
            return;
        }
        lyrics_document_release(&doc);
        if (ret == ESP_ERR_INVALID_STATE) return;
        if (ret != ESP_ERR_NOT_FOUND)
            ESP_LOGW(TAG,"忽略可选语言歌词：%s err=%s",path,esp_err_to_name(ret));
    }
}

static esp_err_t lyrics_load_embedded(const LyricsLoadRequest &request,char *path,size_t capacity,
                                      LyricsDocument *parsed)
{
    if (request.is_nas) return ESP_ERR_NOT_FOUND;
    LyricsDocument fallback{};
    auto cancelled=[&]() {
        lyrics_document_release(&fallback);
        return ESP_ERR_INVALID_STATE;
    };
    // Synced locators first, then USLT/Vorbis lyrics. Do not read large tags or
    // hold Catalog pointers across TF QoS waits. Bound malformed ref counts.
    for (unsigned pass=0;pass<2;++pass) {
        for (uint16_t ordinal=0;ordinal<32U;++ordinal) {
            if (!lyrics_request_is_latest(request.request_id)) return cancelled();
            LyricsRefV2 ref{};
            {
                MediaTrackViewV2 track{};
                if (!media_catalog_v2_get_track_view(request.track_index,&track) || !track.row ||
                    !track.path || track.generation!=request.catalog_generation) return cancelled();
                const auto *catalog=media_catalog_v2_current();
                if (!catalog || ordinal>=track.row->lyrics_ref_count) break;
                const uint64_t index=uint64_t(track.row->lyrics_ref_start)+ordinal;
                if (index>=catalog->lyrics_ref_count) break;
                ref=catalog->lyrics_refs[index];
                if (ref.source!=MediaLyricsSourceV2::EmbeddedTag || !ref.data_size ||
                    ref.data_size>LYRICS_FILE_MAX_BYTES ||
                    (pass==0)!=(ref.kind==MediaLyricsKindV2::Synced)) continue;
                if (strlen(track.path)>=capacity) continue;
                memcpy(path,track.path,strlen(track.path)+1U);
                if (media_catalog_v2_generation()!=request.catalog_generation) return cancelled();
            }
            char *raw=nullptr; size_t size=0;
            esp_err_t ret=lyrics_read_file(request,path,&raw,&size,ref.data_offset,ref.data_size);
            if (ret==ESP_OK) ret=lyrics_parse_embedded(raw,size,
                (ref.flags&MEDIA_LYRICS_REF_ID3_FRAME_PAYLOAD_V2)!=0,
                (ref.flags&MEDIA_LYRICS_REF_NEEDS_ID3_UNSYNC_V2)!=0,
                ref.kind==MediaLyricsKindV2::Synced,parsed);
            heap_caps_free(raw);
            if (ret==ESP_ERR_INVALID_STATE) return cancelled();
            if (ret==ESP_OK && !parsed->unsynced) {
                lyrics_document_release(&fallback);
                return ESP_OK;
            }
            if (ret==ESP_OK && !fallback.lines) {
                fallback=*parsed;
                *parsed={};
            } else lyrics_document_release(parsed);
            // Under memory pressure preserve the already usable text.
            if (ret==ESP_ERR_NO_MEM && fallback.lines) {
                *parsed=fallback;
                return ESP_OK;
            }
        }
    }
    if (fallback.lines) { *parsed=fallback; return ESP_OK; }
    return ESP_ERR_NOT_FOUND;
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
        static constexpr const char *extensions[] = {".eslrc", ".yrc", ".qrc", nullptr, ".lrc", ".ass", ".srt"};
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
            if (ret == ESP_OK) {
                const char *suffix = strrchr(path,'.');
                const char *suffix_end = suffix ? suffix+strlen(suffix) : nullptr;
                const LyricsFormat format = suffix && subtitle_iequal(suffix,suffix_end,".ass") ?
                    LyricsFormat::Ass : suffix && subtitle_iequal(suffix,suffix_end,".srt") ?
                    LyricsFormat::Srt : LyricsFormat::Lrc;
                ret = lyrics_parse_lrc(file_data, file_size, &parsed,format);
            }
            heap_caps_free(file_data);
            if (ret == ESP_OK || ret == ESP_ERR_INVALID_STATE) break;
            if (ret != ESP_ERR_NOT_FOUND) {
                last_error = ret;
                ESP_LOGW(TAG, "歌词候选读取/解析失败，尝试后备：%s err=%s", path, esp_err_to_name(ret));
            }
        }
        if (ret!=ESP_OK && ret!=ESP_ERR_INVALID_STATE && !request.is_nas) {
            ret=lyrics_load_embedded(request,path,sizeof(path),&parsed);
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
        const bool parsed_unsynced=parsed.unsynced;
        lyrics_publish_state(request, LyricsLoadState::Ready, ESP_OK, &parsed);
        ESP_LOGI(TAG, "歌词已就绪：track=%lu lines=%lu rows=%lu words=%lu text_pool=%luB path=%s",
            static_cast<unsigned long>(request.track_index),
            static_cast<unsigned long>(line_count), static_cast<unsigned long>(row_count),
            static_cast<unsigned long>(word_count), static_cast<unsigned long>(pool_size), path);
        // Original is already Ready even if optional reads are slow, malformed,
        // or fail allocation. Each track is independently cancellable.
        if (!request.is_nas && !parsed_unsynced) {
            lyrics_load_local_language(request,LyricsRole::Translation,path,sizeof(path));
            lyrics_load_local_language(request,LyricsRole::Romanization,path,sizeof(path));
        }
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

    const uint8_t saved_mode = device_settings_lyrics_mode();
    if (saved_mode < static_cast<uint8_t>(LyricsDisplayMode::Count))
        g_display_mode = static_cast<LyricsDisplayMode>(saved_mode);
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

bool lyrics_service_set_display_mode(LyricsDisplayMode mode)
{
    if (!g_ready || !g_mutex || static_cast<uint8_t>(mode) >=
        static_cast<uint8_t>(LyricsDisplayMode::Count)) return false;
    if (xSemaphoreTake(g_mutex, portMAX_DELAY) != pdTRUE) return false;
    const bool allowed = g_state == LyricsLoadState::Ready &&
        (lyrics_available_modes(g_document) & lyrics_mode_bit(mode));
    const bool changed = allowed && mode != g_display_mode;
    if (changed) { g_display_mode = mode; ++g_revision; }
    xSemaphoreGive(g_mutex);
    // Preserve session choice even if NVS is unavailable; no playback failure.
    if (changed) device_settings_set_lyrics_mode(static_cast<uint8_t>(mode));
    return allowed;
}

bool lyrics_service_get_window(uint32_t track_index, uint64_t position_ms,
                               LyricsWindowSnapshot *out_snapshot, uint8_t variant,
                               LyricsWindowExtras *extras,uint32_t manual_page)
{
    if (!g_ready || !g_mutex || !out_snapshot) return false;
    *out_snapshot = {};
    if (extras) *extras = {};
    if (xSemaphoreTake(g_mutex, portMAX_DELAY) != pdTRUE) return false;
    out_snapshot->state = g_state;
    out_snapshot->result = g_result;
    out_snapshot->revision = g_revision;
    out_snapshot->catalog_generation = g_loading_generation;
    out_snapshot->track_index = g_loading_track;
    out_snapshot->is_nas = g_loading_is_nas;
    out_snapshot->preferred_mode = g_display_mode;

    if (g_state == LyricsLoadState::Ready && g_document.track_index == track_index &&
        g_document.is_nas == (player_state_get_source() == PlayerMediaSource::Nas) &&
        g_document.catalog_generation == g_loading_generation &&
        g_document.lines && g_document.line_count) {
        lyrics_build_window(g_document, position_ms, g_display_mode, variant, out_snapshot, extras, manual_page);
    }
    xSemaphoreGive(g_mutex);
    return true;
}
