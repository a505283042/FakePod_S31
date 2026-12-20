#include "usb_storage_service.h"

#include <stdint.h>
#include <stdlib.h>
#include <atomic>

#include "sdkconfig.h"

#include "driver/sdmmc_host.h"
#include "driver/gpio.h"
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
#error "DUAL.4 requires ESP32-S31 Native USB High-Speed"
#endif
#if !CONFIG_TINYUSB_MSC_ENABLED || CONFIG_TINYUSB_CDC_ENABLED || (CFG_TUD_MSC != 1) || CFG_TUD_CDC || \
    CFG_TUD_MTP || CFG_TUD_HID || CFG_TUD_MIDI || CFG_TUD_VENDOR || CFG_TUD_ECM_RNDIS || \
    CFG_TUD_NCM || CFG_TUD_DFU || CFG_TUD_DFU_RUNTIME || CFG_TUD_BTH
#error "DUAL.4 requires TinyUSB MSC-only; regenerate sdkconfig.fakepod_s31_dual_hs_msc"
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
static bool g_active = false;
// R7 keeps SEL low during reset; only an active MSC session needs USB OTG.
static bool g_selector_initialized = false;
static bool g_data_route = false;
static constexpr uint32_t kUsbDisconnectMs = 120U;
static volatile bool g_runtime_transitioning = false;
static volatile bool g_host_seen = false;
static volatile bool g_host_attached = false;
// Keep the last real enumeration speed for diagnostics after native serial returns.
static std::atomic<uint32_t> g_last_link_speed_mbps{0U};
static volatile bool g_host_ejected = false;
static volatile bool g_auto_return_requested = false;
static TickType_t g_service_start_tick = 0;
static TickType_t g_host_release_tick = 0;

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
            g_host_ejected = false;
            g_host_release_tick = 0;
            ESP_LOGI(TAG, "USB Host已连接并完成配置：link=%lu Mbps",
                static_cast<unsigned long>(mbps));
            break;
        }
        case TINYUSB_EVENT_DETACHED:
            g_host_seen = true;
            g_host_attached = false;
            g_host_ejected = true;
            g_host_release_tick = xTaskGetTickCount();
            ESP_LOGI(TAG, "USB Host已断开：TF卡可安全归还FakePod");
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
            break;
        case TINYUSB_MSC_EVENT_MOUNT_COMPLETE:
            ESP_LOGI(TAG, "MSC挂载完成：owner=%s",
                event->mount_point == TINYUSB_MSC_STORAGE_MOUNT_USB ? "USB" : "APP");
            // 实机已确认 Windows “安全弹出”最终会把 MSC storage 切回 APP owner。
            // V3.5 以这条 storage-owner 事件作为唯一自动归还触发。
            if (event->mount_point == TINYUSB_MSC_STORAGE_MOUNT_APP) {
                g_host_seen = true;
                g_host_attached = false;
                g_host_ejected = true;
                g_host_release_tick = xTaskGetTickCount();
                // 实机 Windows 安全弹出已确认会走到 owner=APP。只用这个 storage-owner
                // 事件触发自动归还；不要用早期 USB DETACHED，后者在首次枚举时也会抖动。
                if (g_active) g_auto_return_requested = true;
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

static esp_err_t set_data_route(bool data)
{
    const gpio_num_t pin = static_cast<gpio_num_t>(FAKEPOD_USB_SELECT);
    if (!g_selector_initialized) {
        // Preload the low output latch before enabling push-pull output.
        esp_err_t ret = gpio_set_level(pin, FAKEPOD_USB_DOWNLOAD_LEVEL);
        if (ret != ESP_OK) return ret;
        gpio_config_t cfg = {};
        cfg.pin_bit_mask = 1ULL << FAKEPOD_USB_SELECT;
        cfg.mode = GPIO_MODE_OUTPUT;
        cfg.pull_up_en = GPIO_PULLUP_DISABLE;
        cfg.pull_down_en = GPIO_PULLDOWN_DISABLE; // R7 = 10k external pull-down
        ret = gpio_config(&cfg);
        if (ret != ESP_OK) return ret;
        g_selector_initialized = true;
    }
    const int level = data ? FAKEPOD_USB_DATA_LEVEL : FAKEPOD_USB_DOWNLOAD_LEVEL;
    const esp_err_t ret = gpio_set_level(pin, level);
    if (ret == ESP_OK) {
        g_data_route = data;
        ESP_LOGI(TAG, "GPIO%d=%d USB路由=%s", FAKEPOD_USB_SELECT, level,
            data ? "OTG MSC" : "原生USB Serial/JTAG");
    } else {
        ESP_LOGE(TAG, "GPIO%d USB路由切换失败：%s", FAKEPOD_USB_SELECT, esp_err_to_name(ret));
    }
    return ret;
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

// Call only after MSC storage/LUN is removed (or before exposing it to the host).
// Keep SEL at OTG while disconnecting, so the host observes a real detach before
// seeing the original USB Serial/JTAG pull-up on the other physical port.
static esp_err_t restore_serial_route()
{
    const bool was_data = g_data_route;
    if (g_tinyusb_installed) (void)tud_disconnect();
    const esp_err_t usb_ret = uninstall_tinyusb_profile();
    if (was_data) vTaskDelay(pdMS_TO_TICKS(kUsbDisconnectMs));
    const esp_err_t sel_ret = set_data_route(false);
    if (usb_ret != ESP_OK) {
        ESP_LOGE(TAG, "TinyUSB卸载失败：%s；TF已释放，串口异常时请重启",
            esp_err_to_name(usb_ret));
    }
    return sel_ret != ESP_OK ? sel_ret : usb_ret;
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

esp_err_t usb_storage_service_init_serial_mode()
{
    // Normal runtime uses the native USB Serial/JTAG port, not TinyUSB CDC-only.
    if (g_active || g_runtime_transitioning || usb_storage_service_has_raw_owner())
        return ESP_ERR_INVALID_STATE;
    return set_data_route(false);
}

bool usb_storage_service_has_raw_owner()
{
    return g_storage != nullptr || g_card != nullptr || g_host_initialized;
}

esp_err_t usb_storage_service_start()
{
    if (g_active) return ESP_OK;
    if (usb_storage_service_has_raw_owner()) return ESP_ERR_INVALID_STATE;
    // The runtime transition gate may already be held by the caller. It is
    // expected, not an error. Keep the physical download port until MSC is ready.
    esp_err_t ret = restore_serial_route();
    if (ret != ESP_OK) return ret;

    g_host_seen = false;
    g_host_attached = false;
    g_host_ejected = false;
    g_auto_return_requested = false;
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

    ret = install_tinyusb_msc();
    if (ret != ESP_OK) goto fail;

    // OTG is initialized behind the disconnected physical route. Deassert its
    // pull-up BEFORE moving SEL, then wait for the host to observe the detach.
    if (!tud_disconnect()) {
        ret = ESP_FAIL;
        goto fail;
    }
    ret = set_data_route(true);
    if (ret != ESP_OK) goto fail;
    vTaskDelay(pdMS_TO_TICKS(kUsbDisconnectMs));

    // Ignore descriptor/driver setup events before the actual host connection.
    g_host_seen = false;
    g_host_attached = false;
    g_host_ejected = false;
    g_auto_return_requested = false;
    g_host_release_tick = 0;
    g_service_start_tick = xTaskGetTickCount();
    g_last_link_speed_mbps.store(0U, std::memory_order_relaxed);
    g_active = true;
    if (!tud_connect()) {
        g_active = false;
        ret = ESP_FAIL;
        goto fail;
    }
    ESP_LOGI(TAG, "FakePod USB服务已启动：GPIO1=高，TF=HS MSC-only；等待Host协商");
    return ESP_OK;

fail:
    // No successful OTG connection yet. Never free a retained MSC storage
    // object or allow the app to remount TF when delete_storage fails.
    {
        const esp_err_t cleanup_ret = delete_storage_after_host_release();
        if (cleanup_ret != ESP_OK) {
            ESP_LOGE(TAG, "USB启动回滚未能释放MSC storage；保留TF独占，请重启");
            return ret;
        }
        raw_sd_cleanup();
        (void)restore_serial_route();
    }
    return ret;
}

esp_err_t usb_storage_service_stop()
{
    if (!g_active && !usb_storage_service_has_raw_owner()) return ESP_OK;

    esp_err_t ret = delete_storage_after_host_release();
    if (ret != ESP_OK) return ret;

    // storage/LUN 已经安全删除，此刻先释放 raw SDMMC，确保下一步普通 VFS 可以重新接管。
    raw_sd_cleanup();
    g_active = false;
    g_auto_return_requested = false;

    // The LUN has been safely removed. Tear down TinyUSB and restore the
    // native USB Serial/JTAG port; no resident TinyUSB profile.
    const esp_err_t usb_ret = restore_serial_route();
    if (usb_ret != ESP_OK) {
        // TF ownership is already released. Do not block VFS recovery just
        // because the USB serial route/driver failed to recover.
        ESP_LOGE(TAG, "原生串口恢复失败：%s；TF仍可归还FakePod，串口异常时请重启",
            esp_err_to_name(usb_ret));
    }

    g_host_seen = false;
    g_host_attached = false;
    g_host_ejected = false;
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
    return g_active && !g_runtime_transitioning && g_auto_return_requested;
}

bool usb_storage_service_host_safe_to_return()
{
    if (!g_active || g_runtime_transitioning) return false;

    // V3.5 实机确认：Windows 安全弹出最终会产生 MSC MOUNT_COMPLETE owner=APP。
    // 首次 TinyUSB 枚举也可能出现 DETACHED，因此不再把 device detach 单独当作自动安全信号。
    if (g_auto_return_requested && g_host_release_tick != 0 &&
        xTaskGetTickCount() - g_host_release_tick >= pdMS_TO_TICKS(250)) {
        return true;
    }

    // 如果根本没有电脑枚举过设备，1.5 秒后仍允许手动恢复。
    if (!g_host_seen && g_service_start_tick != 0 &&
        xTaskGetTickCount() - g_service_start_tick >= pdMS_TO_TICKS(1500)) {
        return true;
    }
    return false;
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

    const bool host_reported_safe = usb_storage_service_host_safe_to_return();
    if (!host_reported_safe && !user_confirmed_eject) return false;

    if (!host_reported_safe && user_confirmed_eject) {
        // 手动按钮仍作为兜底；正常 V3.5 流程由 owner=APP 自动触发。
        ESP_LOGW(TAG, "使用用户确认执行MSC热归还：未收到owner=APP，确认电脑已安全弹出");
    }

    g_auto_return_requested = false;
    g_runtime_transitioning = true;
    return true;
}

void usb_storage_service_cancel_runtime_return()
{
    if (g_active) g_runtime_transitioning = false;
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
