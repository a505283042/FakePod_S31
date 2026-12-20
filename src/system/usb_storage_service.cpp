#include "usb_storage_service.h"

#include <stdint.h>
#include <stdlib.h>
#include <atomic>

#include "sdkconfig.h"

#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdmmc_cmd.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_msc.h"
#include "tusb.h"

#include "board_pins.h"

// This hardware branch must never silently inherit the old S3/MSC+CDC config.
// esp_tinyusb 3.0.1 supplies native HS (512 B) and FS (64 B) MSC descriptors.
#if !CONFIG_IDF_TARGET_ESP32S31 || !TUD_OPT_HIGH_SPEED
#error "R149.5 requires ESP32-S31 Native USB High-Speed"
#endif
#if !CONFIG_TINYUSB_MSC_ENABLED || CONFIG_TINYUSB_CDC_ENABLED || (CFG_TUD_MSC != 1) || CFG_TUD_CDC || \
    CFG_TUD_MTP || CFG_TUD_HID || CFG_TUD_MIDI || CFG_TUD_VENDOR || CFG_TUD_ECM_RNDIS || \
    CFG_TUD_NCM || CFG_TUD_DFU || CFG_TUD_DFU_RUNTIME || CFG_TUD_BTH
#error "R149.5 requires TinyUSB MSC-only; regenerate sdkconfig.fakepod_s31_bt_native_hs_msc"
#endif
static_assert(CONFIG_TINYUSB_MSC_BUFSIZE >= 512 && CONFIG_TINYUSB_MSC_BUFSIZE % 512 == 0,
    "MSC FIFO must be aligned to 512-byte sectors/HS Bulk packets");

namespace {

static const char *TAG = "USB存储";

static sdmmc_card_t *g_card = nullptr;
static sdmmc_host_t g_host = {};
static bool g_host_initialized = false;
static tinyusb_msc_storage_handle_t g_storage = nullptr;
static bool g_tinyusb_installed = false;
static std::atomic<bool> g_active{false};
static constexpr uint32_t kUsbDisconnectMs = 120U;
static constexpr uint32_t kOwnerAppSettleMs = 250U;
static constexpr uint32_t kHostDetachSettleMs = 3000U;
static constexpr uint32_t kAutoRetryMs = 1000U;
// USB callbacks, LVGL polling and the return worker run in different tasks.
static std::atomic<bool> g_runtime_transitioning{false};
static std::atomic<bool> g_host_seen{false}; // only a completed USB enumeration
static std::atomic<bool> g_host_attached{false};
// Keep the last real enumeration speed for diagnostics after OTG stops.
static std::atomic<uint32_t> g_last_link_speed_mbps{0U};
enum class HostRelease : uint8_t { None, OwnerApp, Detached };
enum class ReturnPermission : uint8_t { None, User, HostRelease, NeverConnected };
static std::atomic<HostRelease> g_host_release{HostRelease::None};
static std::atomic<TickType_t> g_host_release_tick{0};
static std::atomic<TickType_t> g_service_start_tick{0};
static std::atomic<ReturnPermission> g_return_permission{ReturnPermission::None};
static std::atomic<bool> g_return_retry_pending{false};
static std::atomic<TickType_t> g_return_retry_tick{0};

static void clear_host_release()
{
    g_host_release = HostRelease::None;
    g_return_retry_pending = false;
}

static void record_host_release(HostRelease reason)
{
    g_host_release_tick = xTaskGetTickCount();
    g_host_release = reason;
}

static HostRelease ready_host_release()
{
    const HostRelease reason = g_host_release.load();
    if (reason == HostRelease::None || g_host_attached) return HostRelease::None;
    // DETACHED can also be caused by a reset/unconfigure. Check on each poll,
    // even during the debounce. A newly configured interface invalidates this
    // evidence before an ATTACHED callback arrives.
    if (reason == HostRelease::Detached && (!g_host_seen || tud_mounted())) {
        HostRelease expected = HostRelease::Detached;
        (void)g_host_release.compare_exchange_strong(expected, HostRelease::None);
        return HostRelease::None;
    }
    const TickType_t since = g_host_release_tick.load();
    const uint32_t settle_ms = reason == HostRelease::OwnerApp ?
        kOwnerAppSettleMs : kHostDetachSettleMs;
    if (xTaskGetTickCount() - since < pdMS_TO_TICKS(settle_ms)) return HostRelease::None;
    // Re-check the evidence in case the callback raced with our snapshot.
    return g_host_release.load() == reason && g_host_release_tick.load() == since &&
        !g_host_attached ? reason : HostRelease::None;
}

static bool never_connected_ready()
{
    return !g_host_seen && !tud_mounted() &&
        xTaskGetTickCount() - g_service_start_tick.load() >= pdMS_TO_TICKS(1500);
}

static void raw_sd_cleanup()
{
    if (g_card != nullptr) {
        free(g_card);
        g_card = nullptr;
    }

    if (g_host_initialized) {
        if ((g_host.flags & SDMMC_HOST_FLAG_DEINIT_ARG) != 0 && g_host.deinit_p != nullptr) {
            (void)g_host.deinit_p(g_host.slot);
        } else if (g_host.deinit != nullptr) {
            (void)g_host.deinit();
        }
        g_host_initialized = false;
    }
}

static esp_err_t raw_sd_init()
{
    g_host = SDMMC_HOST_DEFAULT();
    // 与 sdcard.cpp 保持一致：40MHz High Speed（卡片不支持时驱动自动回落 20MHz）。
    g_host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.clk = static_cast<gpio_num_t>(FAKEPOD_SD_CLK);
    slot.cmd = static_cast<gpio_num_t>(FAKEPOD_SD_CMD);
    slot.d0 = static_cast<gpio_num_t>(FAKEPOD_SD_D0);
    slot.d1 = static_cast<gpio_num_t>(FAKEPOD_SD_D1);
    slot.d2 = static_cast<gpio_num_t>(FAKEPOD_SD_D2);
    slot.d3 = static_cast<gpio_num_t>(FAKEPOD_SD_D3);

    esp_err_t ret = g_host.init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SDMMC Host初始化失败：%s", esp_err_to_name(ret));
        return ret;
    }
    g_host_initialized = true;

    ret = sdmmc_host_init_slot(g_host.slot, &slot);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SDMMC Slot初始化失败：%s", esp_err_to_name(ret));
        raw_sd_cleanup();
        return ret;
    }

    g_card = static_cast<sdmmc_card_t *>(calloc(1U, sizeof(sdmmc_card_t)));
    if (g_card == nullptr) {
        raw_sd_cleanup();
        return ESP_ERR_NO_MEM;
    }

    ret = sdmmc_card_init(&g_host, g_card);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "TF卡初始化失败：%s", esp_err_to_name(ret));
        raw_sd_cleanup();
        return ret;
    }

    const uint64_t bytes =
        static_cast<uint64_t>(g_card->csd.capacity) * g_card->csd.sector_size;
    ESP_LOGI(TAG, "TF卡原始块设备就绪：%llu MB，未挂载到VFS",
        static_cast<unsigned long long>(bytes / 1024ULL / 1024ULL));
    return ESP_OK;
}

static void tinyusb_device_event_cb(tinyusb_event_t *event, void *)
{
    if (event == nullptr) return;

    switch (event->id) {
        case TINYUSB_EVENT_ATTACHED: {
            // Attach is emitted by esp_tinyusb's tud_mount_cb(), after enumeration.
            const auto speed = tud_speed_get();
            const uint32_t mbps = speed == TUSB_SPEED_HIGH ? 480U :
                speed == TUSB_SPEED_FULL ? 12U : 0U;
            g_last_link_speed_mbps.store(mbps, std::memory_order_relaxed);
            g_host_seen = true;
            g_host_attached = true;
            clear_host_release();
            ESP_LOGI(TAG, "USB Host已连接并完成配置：link=%lu Mbps",
                static_cast<unsigned long>(mbps));
            break;
        }
        case TINYUSB_EVENT_DETACHED:
            g_host_attached = false;
            // Preserve a stronger owner=APP event and do not extend the
            // debounce on duplicate DETACHED events. Ignore pre-enumeration noise.
            if (g_active && g_host_seen && g_host_release == HostRelease::None) {
                record_host_release(HostRelease::Detached);
                ESP_LOGI(TAG, "USB Host断开：等待%lu ms稳定且无重连后尝试归还TF",
                    static_cast<unsigned long>(kHostDetachSettleMs));
            }
            break;
        default:
            break;
    }
}

static void storage_event_cb(
    tinyusb_msc_storage_handle_t,
    tinyusb_msc_event_t *event,
    void *)
{
    if (event == nullptr) return;

    switch (event->id) {
        case TINYUSB_MSC_EVENT_MOUNT_START:
            ESP_LOGI(TAG, "MSC挂载切换开始");
            // Reclaiming the LUN for USB cancels an earlier release, including
            // one received while the interface stayed enumerated.
            if (event->mount_point == TINYUSB_MSC_STORAGE_MOUNT_USB) {
                clear_host_release();
            }
            break;
        case TINYUSB_MSC_EVENT_MOUNT_COMPLETE:
            ESP_LOGI(TAG, "MSC挂载完成：owner=%s",
                event->mount_point == TINYUSB_MSC_STORAGE_MOUNT_USB ? "USB" : "APP");
            if (event->mount_point == TINYUSB_MSC_STORAGE_MOUNT_APP) {
                g_host_attached = false;
                // Explicit storage-owner transfer is the preferred fast path.
                if (g_active && g_host_release != HostRelease::OwnerApp) {
                    record_host_release(HostRelease::OwnerApp);
                }
            } else if (event->mount_point == TINYUSB_MSC_STORAGE_MOUNT_USB) {
                clear_host_release();
                if (g_active) g_host_attached = tud_mounted();
            }
            break;
        case TINYUSB_MSC_EVENT_MOUNT_FAILED:
            ESP_LOGE(TAG, "MSC挂载失败");
            break;
        case TINYUSB_MSC_EVENT_FORMAT_REQUIRED:
            // FakePod 从不在设备端自动格式化用户 TF 卡。
            ESP_LOGE(TAG, "TF卡文件系统需要格式化；FakePod不会自动格式化");
            break;
        default:
            break;
    }
}

static esp_err_t uninstall_tinyusb_profile()
{
    if (!g_tinyusb_installed) return ESP_OK;
    const esp_err_t ret = tinyusb_driver_uninstall();
    if (ret != ESP_OK) return ret;
    g_tinyusb_installed = false;
    return ESP_OK;
}

static esp_err_t install_tinyusb_msc()
{
    if (g_tinyusb_installed) return ESP_ERR_INVALID_STATE;
    // Single native HS OTG port; the driver chooses S31's UTMI PHY and uses
    // its official HS/FS MSC-only descriptors. No CDC and no console redirect.
    tinyusb_config_t tusb_cfg = TINYUSB_CONFIG_HIGH_SPEED(tinyusb_device_event_cb, nullptr);
    ESP_LOGI(TAG, "S31 Native HS MSC-only：FIFO=%uB，HS/FS Bulk=512/64B",
        static_cast<unsigned>(CONFIG_TINYUSB_MSC_BUFSIZE));
    const esp_err_t ret = tinyusb_driver_install(&tusb_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "TinyUSB HS MSC安装失败：%s", esp_err_to_name(ret));
        return ret;
    }
    g_tinyusb_installed = true;
    return ESP_OK;
}

// Call only after deleting the MSC storage/LUN (or before creating one).
// The legacy board routes USB using Type-C orientation, without a GPIO selector.
static esp_err_t shutdown_tinyusb_msc()
{
    const bool was_installed = g_tinyusb_installed;
    if (was_installed) (void)tud_disconnect();
    const esp_err_t ret = uninstall_tinyusb_profile();
    if (was_installed) vTaskDelay(pdMS_TO_TICKS(kUsbDisconnectMs));
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "TinyUSB卸载失败：%s；TF已释放，USB异常时请重启",
            esp_err_to_name(ret));
    }
    return ret;
}

static esp_err_t delete_storage_after_host_release()
{
    if (g_storage == nullptr) return ESP_OK;

    // delete_storage 会拒绝仍有 deferred write 的 storage。Host 已安全弹出后保留 TinyUSB task
    // 最多 1 秒让队尾写入真正落盘，避免为了“快”而在缓存未清空时拆 LUN。
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    for (uint8_t retry = 0; retry < 40U; ++retry) {
        ret = tinyusb_msc_delete_storage(g_storage);
        if (ret == ESP_OK) {
            g_storage = nullptr;
            return ESP_OK;
        }
        if (ret != ESP_ERR_INVALID_STATE) break;
        vTaskDelay(pdMS_TO_TICKS(25));
    }

    ESP_LOGE(TAG, "删除MSC storage失败：%s", esp_err_to_name(ret));
    return ret;
}

} // namespace

bool usb_storage_service_has_raw_owner()
{
    return g_storage != nullptr || g_card != nullptr || g_host_initialized;
}

esp_err_t usb_storage_service_start()
{
    if (g_active) return ESP_OK;
    if (usb_storage_service_has_raw_owner()) return ESP_ERR_INVALID_STATE;
    // The runtime transition gate may already be held by the caller. It is
    // expected, not an error. Retry cleanup of any previous OTG driver.
    esp_err_t ret = shutdown_tinyusb_msc();
    if (ret != ESP_OK) return ret;

    g_host_seen = false;
    g_host_attached = false;
    clear_host_release();
    g_return_permission = ReturnPermission::None;
    g_service_start_tick = 0;
    g_host_release_tick = 0;
    g_last_link_speed_mbps.store(0U, std::memory_order_relaxed);

    ret = raw_sd_init();
    if (ret != ESP_OK) return ret;

    tinyusb_msc_storage_config_t storage_cfg = {};
    storage_cfg.mount_point = TINYUSB_MSC_STORAGE_MOUNT_USB;
    storage_cfg.fat_fs.base_path = nullptr;
    storage_cfg.fat_fs.config.max_files = 5;
    storage_cfg.fat_fs.format_flags = 0;
    storage_cfg.medium.card = g_card;

    // MSC storage needs a contiguous DMA object.
    // Preserve the standard S31 baseline (8192B FIFO); tune only after measurement.
    ret = tinyusb_msc_new_storage_sdmmc(&storage_cfg, &g_storage);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "创建SDMMC MSC存储失败：%s", esp_err_to_name(ret));
        goto fail;
    }

    ret = tinyusb_msc_set_storage_callback(storage_event_cb, nullptr);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "注册MSC存储回调失败：%s", esp_err_to_name(ret));
        goto fail;
    }

    // On the legacy board the OTG port may already be physically connected.
    // The driver exposes MSC upon install; establish the active state first
    // so enumeration and an early owner=APP event are not lost.
    g_service_start_tick = xTaskGetTickCount();
    g_active = true;
    ret = install_tinyusb_msc();
    if (ret != ESP_OK) {
        g_active = false;
        clear_host_release();
        goto fail;
    }
    ESP_LOGI(TAG, "FakePod USB服务已启动：TF=HS MSC-only；Type-C数据方向，等待Host协商");
    return ESP_OK;

fail:
    // Startup failed. Never free a retained MSC storage
    // object or allow the app to remount TF when delete_storage fails.
    {
        const esp_err_t cleanup_ret = delete_storage_after_host_release();
        if (cleanup_ret != ESP_OK) {
            ESP_LOGE(TAG, "USB启动回滚未能释放MSC storage；保留TF独占，请重启");
            return ret;
        }
        raw_sd_cleanup();
        (void)shutdown_tinyusb_msc();
    }
    return ret;
}

esp_err_t usb_storage_service_stop()
{
    if (!g_active && !usb_storage_service_has_raw_owner()) return ESP_OK;

    // A queued auto-return may lose its permission before the worker runs.
    // Revalidate before changing the LUN/raw TF owner. A user-confirmed
    // recovery and the existing explicit maintenance stop retain their semantics.
    const ReturnPermission permission = g_return_permission.load();
    if (permission == ReturnPermission::HostRelease || permission == ReturnPermission::NeverConnected) {
        const HostRelease reason = ready_host_release();
        if (reason == HostRelease::None &&
            !(permission == ReturnPermission::NeverConnected && never_connected_ready())) {
            ESP_LOGW(TAG, "USB Host已重新连接或收回LUN：取消本次自动归还");
            return ESP_ERR_INVALID_STATE;
        }
        // Close the USB data path before deleting a released LUN, so a later
        // host rediscovery cannot start new I/O while deferred writes drain.
        // DETACHED alone does not prove that the host flushed its own caches;
        // the user must still perform OS safe eject before disconnecting.
        if (!tud_disconnect()) {
            ESP_LOGW(TAG, "USB断开失败：保留MSC及TF独占，稍后重试");
            return ESP_ERR_INVALID_STATE;
        }
        // The callback may have observed a reset/new session during close.
        // In that case keep the raw owner and wait for fresh release evidence.
        if (ready_host_release() == HostRelease::None &&
            !(permission == ReturnPermission::NeverConnected && never_connected_ready())) {
            ESP_LOGW(TAG, "USB关闭期间释放状态变化：保留TF独占，等待新释放信号");
            return ESP_ERR_INVALID_STATE;
        }
    }

    esp_err_t ret = delete_storage_after_host_release();
    if (ret != ESP_OK) return ret;

    // storage/LUN 已经安全删除，此刻先释放 raw SDMMC，确保下一步普通 VFS 可以重新接管。
    raw_sd_cleanup();
    g_active = false;
    clear_host_release();
    g_return_permission = ReturnPermission::None;

    // The LUN has been safely removed. Tear down OTG; no resident TinyUSB
    // profile. Native USB Serial/JTAG is available in the other orientation.
    const esp_err_t usb_ret = shutdown_tinyusb_msc();
    if (usb_ret != ESP_OK) {
        // TF ownership is already released. Do not block VFS recovery just
        // because the OTG driver failed to stop.
        ESP_LOGE(TAG, "OTG停止失败：%s；TF仍可归还FakePod，USB异常时请重启",
            esp_err_to_name(usb_ret));
    }

    g_host_seen = false;
    g_host_attached = false;
    g_service_start_tick = 0;
    g_host_release_tick = 0;
    ESP_LOGI(TAG, "USB MSC服务已停止：raw SDMMC已释放，last_link=%lu Mbps，等待普通VFS重新挂载",
        static_cast<unsigned long>(usb_storage_service_last_speed_mbps()));
    return ESP_OK;
}

bool usb_storage_service_is_active()
{
    return g_active;
}

uint32_t usb_storage_service_last_speed_mbps()
{
    return g_last_link_speed_mbps.load(std::memory_order_relaxed);
}

uint32_t usb_storage_service_connected_speed_mbps()
{
    return g_active && g_host_attached ? usb_storage_service_last_speed_mbps() : 0U;
}

bool usb_storage_service_auto_return_requested()
{
    if (!g_active || g_runtime_transitioning) return false;
    if (g_return_retry_pending &&
        xTaskGetTickCount() - g_return_retry_tick.load() < pdMS_TO_TICKS(kAutoRetryMs)) {
        return false;
    }
    // Never auto-return just because a cable/host was never connected.
    return ready_host_release() != HostRelease::None;
}

bool usb_storage_service_host_safe_to_return()
{
    if (!g_active || g_runtime_transitioning) return false;
    return ready_host_release() != HostRelease::None || never_connected_ready();
}

bool usb_storage_service_begin_runtime_transition()
{
    if (g_active || g_runtime_transitioning || usb_storage_service_has_raw_owner()) return false;
    g_runtime_transitioning = true;
    return true;
}

void usb_storage_service_cancel_runtime_transition()
{
    if (!g_active && !usb_storage_service_has_raw_owner()) g_runtime_transitioning = false;
}

void usb_storage_service_finish_runtime_transition()
{
    if (g_active) g_runtime_transitioning = false;
}

bool usb_storage_service_begin_runtime_return(bool user_confirmed_eject)
{
    if (!g_active || g_runtime_transitioning) return false;

    const HostRelease reason = ready_host_release();
    const bool no_host = never_connected_ready();
    if (!user_confirmed_eject && reason == HostRelease::None && !no_host) return false;

    if (user_confirmed_eject && reason == HostRelease::None && !no_host) {
        ESP_LOGW(TAG, "使用用户确认执行MSC热归还：确认电脑已安全弹出");
    }

    bool expected = false;
    if (!g_runtime_transitioning.compare_exchange_strong(expected, true)) return false;
    g_return_permission = user_confirmed_eject ? ReturnPermission::User :
        reason != HostRelease::None ? ReturnPermission::HostRelease : ReturnPermission::NeverConnected;
    // Do not consume release evidence until stop succeeds. A failed task
    // allocation or a busy deferred-write queue must permit automatic retry.
    ESP_LOGI(TAG, "MSC热归还请求：source=%s",
        user_confirmed_eject ? "manual" : reason == HostRelease::OwnerApp ? "owner=APP" :
        reason == HostRelease::Detached ? "stable_detach" : "never_connected");
    return true;
}

void usb_storage_service_cancel_runtime_return()
{
    if (g_active) {
        g_return_permission = ReturnPermission::None;
        g_return_retry_tick = xTaskGetTickCount();
        g_return_retry_pending = true;
        g_runtime_transitioning = false;
    }
}

void usb_storage_service_finish_runtime_return(bool app_storage_ready)
{
    if (app_storage_ready && !g_active) {
        g_runtime_transitioning = false;
    }
    // app_storage_ready=false 时故意保留 transition gate，避免 TF 未恢复却重新放行业务访问。
}

bool usb_storage_service_blocks_normal_runtime()
{
    return g_runtime_transitioning || g_active || usb_storage_service_has_raw_owner();
}
