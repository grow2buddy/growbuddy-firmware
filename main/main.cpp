/*
 * GrowBuddy 书桌终端（ESP32-S3-Touch-RLCD-4.2B）第一阶段固件。
 * 默认页只展示 8 项信息 + 2 个入口；提醒层在所有 App 之上。
 */

#include <new>
#include <cstdio>

#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "esp_brookesia.hpp"
#include "GbDesktopApp.hpp"
#include "Settings.hpp"
#include "xz_app.hpp"
#include "xz_app_bridge.h"
#include "xz_ui.h"
#include "gb_xz_audio.h"
#include "gb_terminal.h"
#include "settings_service.h"
#include "stylesheet.hpp"
#include "wifi_manager.h"

using namespace esp_brookesia;
using namespace esp_brookesia::gui;
using namespace esp_brookesia::systems::phone;
using namespace esp_brookesia::apps;

static const char *TAG = "main";

static void fb_dump_once(const char *tag)
{
    if (!bsp_display_lock(0)) return;
    gb_ui_dump_tree();
    /* 先整屏同步重绘一次：否则抓到的是“刷到一半”的帧，会出现横向撕裂线。 */
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(nullptr);
    const uint8_t *fb = bsp_display_get_framebuffer();
    const size_t fb_size = bsp_display_get_framebuffer_size();
    ESP_LOGI(TAG, "%sDUMP %u", tag, static_cast<unsigned>(fb_size));
    char line[2 * 32 + 1];
    for (size_t off = 0; off < fb_size; off += 32) {
        const size_t n = (fb_size - off) < 32 ? (fb_size - off) : 32;
        for (size_t i = 0; i < n; i++) {
            snprintf(line + i * 2, 3, "%02x", fb[off + i]);
        }
        line[n * 2] = '\0';
        ESP_LOGI(TAG, "%s %04x %s", tag, static_cast<unsigned>(off), line);
        vTaskDelay(pdMS_TO_TICKS(2));
    }
    ESP_LOGI(TAG, "%sEND", tag);
    bsp_display_unlock();
}

static void fb_dump_task(void *)
{
    vTaskDelay(pdMS_TO_TICKS(3000));
    fb_dump_once("FB");
    /* 41 秒后再导一帧：此时已过 /state 首轮同步，能拍到真实数据。 */
    vTaskDelay(pdMS_TO_TICKS(41000));
    fb_dump_once("FB2");
#if CONFIG_XIAOZHI_LOOPBACK_SELFTEST
    /* 台架专用：把 7 个表情逐个切一遍并各导一帧，串口日志里就是 7 张 face 图，
     * 用 tools/fb2png.py 可还原成 PNG 逐张核对。量产版该开关为 n，不参与编译逻辑。 */
    for (int i = 0; i < 7; i++) {
        if (bsp_display_lock(0)) {
            xz_ui_set_state(static_cast<xz_ui_state_t>(i));
            lv_refr_now(nullptr);
            bsp_display_unlock();
        }
        vTaskDelay(pdMS_TO_TICKS(400));
        char tag[8];
        snprintf(tag, sizeof(tag), "FS%d", i);
        fb_dump_once(tag);
    }
    /* 再验一次“返回键回桌面”：调的是界面返回键同一条 back() 路径，
     * 这一帧用来确认表情区没有残影、桌面完整回来。 */
    if (bsp_display_lock(0)) {
        xz::xz_app_request_back();
        lv_refr_now(nullptr);
        bsp_display_unlock();
    }
    vTaskDelay(pdMS_TO_TICKS(1500));
    fb_dump_once("FBD");
#endif
    /* 栈在 PSRAM（WithCaps），必须配对释放，否则那块栈漏掉 */
    vTaskDeleteWithCaps(nullptr);
}

static void provisioning_task(void *)
{
    for (int i = 0; i < 20; i++) {
        if (wifi_manager_has_credentials()) break;
        if (wifi_manager_start_provisioning()) break;
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    vTaskDelete(nullptr);
}

extern "C" void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ret = bsp_audio_volume_init();
    if (ret != ESP_OK) ESP_LOGW(TAG, "volume init failed: %s", esp_err_to_name(ret));
    ret = bsp_user_button_init();
    if (ret != ESP_OK) ESP_LOGW(TAG, "button init failed: %s", esp_err_to_name(ret));
    ret = bsp_battery_init();
    if (ret != ESP_OK) ESP_LOGW(TAG, "battery init failed: %s", esp_err_to_name(ret));

    // WiFi 使用官方 network_service：优先已保存凭据，未配置时由设置页进入 SoftAP 配网。
    if (!wifi_manager_init()) ESP_LOGE(TAG, "wifi_manager_init failed");
    xTaskCreate(provisioning_task, "wifi_prov", 4096, nullptr, 3, nullptr);

    lv_display_t *display = bsp_display_start();
    if (display == nullptr) {
        ESP_LOGE(TAG, "display start failed");
        return;
    }
    if (!settings_service_start()) ESP_LOGW(TAG, "settings service start failed");

    LvLock::registerCallbacks([](int timeout_ms) {
        return bsp_display_lock(timeout_ms > 0 ? static_cast<uint32_t>(timeout_ms) : 0);
    }, []() {
        bsp_display_unlock();
        return true;
    });
    LvLockGuard gui_guard;

    Phone *phone = new (std::nothrow) Phone(display);
    if (phone == nullptr) {
        ESP_LOGE(TAG, "create Phone failed");
        return;
    }
    static const Stylesheet stylesheet = make_rlcd_stylesheet();
    if (!phone->addStylesheet(stylesheet) || !phone->activateStylesheet(stylesheet) || !phone->begin()) {
        ESP_LOGE(TAG, "start Brookesia failed");
        delete phone;
        return;
    }

    // 模型 / NVS / 网络 / 语音任务在 UI 之前启动；UI 只读快照，不阻塞网络。
    gb_terminal_start();

    auto desktop = gb::DesktopApp::requestInstance();
    if (desktop == nullptr) {
        ESP_LOGE(TAG, "create desktop failed");
        delete phone;
        return;
    }
    const int desktopId = phone->installApp(desktop);
    if (desktopId < 0) {
        ESP_LOGE(TAG, "install desktop failed");
        delete phone;
        return;
    }

    auto settings = Settings::requestInstance();
    if (settings == nullptr) {
        ESP_LOGE(TAG, "create Settings failed");
        delete phone;
        return;
    }
    const int settingsId = phone->installApp(settings);
    if (settingsId < 0) {
        ESP_LOGE(TAG, "install Settings failed");
        delete phone;
        return;
    }

    // 小芽语音 App：启动器第一块磁贴（相册模块已移除），源码合并进同一镜像（路线 A 共存）。
    auto xiaoya = xz::XzApp::requestInstance();
    if (xiaoya == nullptr) {
        ESP_LOGE(TAG, "create XzApp failed");
        delete phone;
        return;
    }
    const int xiaoyaId = phone->installApp(xiaoya);
    if (xiaoyaId < 0) {
        ESP_LOGE(TAG, "install XzApp failed");
        delete phone;
        return;
    }
    gb::DesktopApp::setTargetAppIds(settingsId, xiaoyaId);

    const systems::base::Context::AppEventData event = {
        .id = desktopId,
        .type = systems::base::Context::AppEventType::START,
        .data = nullptr,
    };
    if (!phone->sendAppEvent(&event)) {
        ESP_LOGE(TAG, "start desktop failed");
    }

    ESP_LOGI(TAG, "GrowBuddy ready: desktop=%d settings=%d xiaoya=%d dev=%s fw=%s",
             desktopId, settingsId, xiaoyaId, gb_terminal_device_code(), GB_TERMINAL_FW);

    // 语音服务常驻：桌面阶段就在听唤醒，喊中之后才拉起小芽界面。
    // 必须放在所有 installApp 之后：AFE 起来后内部堆只剩几十 KB，
    // 抢在装 App 之前会把它挤出内存（BS:Core App install failed -> 整个桌面被删）。
    // 内部还会再延一秒，等首帧刷完。
    if (xz_app_bridge_start() != ESP_OK) ESP_LOGW(TAG, "voice service not started");

    // One-shot framebuffer dump after the GUI lock is released, for bench verification.
    // 12KB 栈放 PSRAM：内部堆在 AFE 常驻后只剩十几 KB，别为调试任务占着。
    if (xTaskCreateWithCaps(fb_dump_task, "fb_dump", 12288, nullptr, 2, nullptr, MALLOC_CAP_SPIRAM) !=
        pdPASS) {
        ESP_LOGW(TAG, "no PSRAM for fb_dump, skip dump");
    }

#if CONFIG_XIAOZHI_LOOPBACK_SELFTEST
    // 台架自测：不需要点屏幕，开机 6 秒后采 2 秒并本地回放，串口出 BOOT_SELFTEST 行
    gb_xz_audio_boot_selftest(6000, 2000);
    // 回环自测结束后（12 秒）自动进小芽，串口能看到 xz_proto/xz_ws 的建链与重试日志
    xTaskCreate([](void *) {
        vTaskDelay(pdMS_TO_TICKS(12000));
        gb_terminal_launch(2);
        vTaskDelete(nullptr);
    }, "xz_autolaunch", 4096, nullptr, 2, nullptr);
#endif
}