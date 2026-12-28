#include "xz_app.hpp"

#include <cstdio>
#include <cstring>
#include <new>

#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gb_terminal.h"
#include "xz_app_bridge.h"
#include "xz_ui.h"

namespace xz {
static const char *TAG = "XzApp";
XzApp *XzApp::s_instance = nullptr;

/* 语音能力（音频会话 / AFE / 链路）常驻在 xz_app_bridge 里，桌面阶段就在听唤醒。
 * 这个 App 只是它的界面：进来挂回调、出去拆回调，不再自己开麦、自己建链。
 * 见 docs/首页唤醒与连续对话.md 第二节。 */

/* 不做状态栏/导航栏，并关掉上滑手势：小芽全屏接管，退出只走「返回」，
 * 否则上滑会跳去 Brookesia 自带图标桌面，看起来像“小芽自己退出了”。 */
esp_brookesia::systems::phone::App::Config XzApp::makeConfig()
{
    auto cfg = Config::SIMPLE_CONSTRUCTOR(nullptr, false, false);
    cfg.flags.enable_navigation_gesture = 0;
    return cfg;
}

XzApp::XzApp()
    : App(esp_brookesia::systems::base::App::Config::SIMPLE_CONSTRUCTOR("小芽", nullptr, true),
          makeConfig()) {}

XzApp::~XzApp()
{
    s_instance = nullptr;
}

XzApp *XzApp::requestInstance()
{
    if (!s_instance) s_instance = new (std::nothrow) XzApp();
    return s_instance;
}

static void ui_detail(const char *text)
{
    if (!bsp_display_lock(200)) return;
    xz_ui_set_detail(text);
    bsp_display_unlock();
}

static inline uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* 说完话笑一下；45 秒没人理转睡眠表情，60 秒由服务层退回桌面 */
#define XZ_HAPPY_MS 1200u
#define XZ_SLEEP_AFTER_MS 45000u
static volatile uint32_t s_happyUntilMs = 0;

static const char *kHintIdle()
{
    return xz_ptt_ready() ? "叫「小芽小芽」，或按住说话" : "喇叭被占用，先退出音乐";
}

/* ---- 界面回调：协议与状态都由服务层递过来，这里只画 ---- */

static void ui_link(bool connected)
{
    if (!bsp_display_lock(200)) return;
    if (connected) {
        xz_ui_set_ptt_enabled(xz_ptt_ready());
        /* 正在听的时候重连完成，别把「我在听」盖成「按住说话」 */
        if (xz_ptt_state() == XZ_PTT_IDLE) {
            xz_ui_set_state(XZ_UI_NEUTRAL);
            xz_ui_set_detail(kHintIdle());
        }
    } else {
        xz_ui_set_state(XZ_UI_OFFLINE);
        xz_ui_set_detail("没连上电脑端，正在重试…");
    }
    bsp_display_unlock();
}

static void ui_server_state(const char *state)
{
    if (!bsp_display_lock(200)) return;
    if (!state) state = "";
    if (!strcmp(state, "listening")) {
        xz_ui_set_state(XZ_UI_LISTENING);
        xz_ui_set_detail("我在听");
    } else if (!strcmp(state, "thinking")) {
        xz_ui_set_state(XZ_UI_THINKING);
        xz_ui_set_detail("让我想想…");
    } else if (!strcmp(state, "speaking")) {
        xz_ui_set_state(XZ_UI_SPEAKING);
        xz_ui_set_detail("我在说");
    } else {
        xz_ui_set_state(XZ_UI_NEUTRAL);
        xz_ui_set_detail(kHintIdle());
        xz_ui_set_level(0);
    }
    bsp_display_unlock();
}

static void ui_stt(const char *text)
{
    if (!bsp_display_lock(200)) return;
    xz_ui_set_text(text);
    bsp_display_unlock();
}

static void ui_reply(const char *text, const char *emotion)
{
    (void)emotion;
    if (!bsp_display_lock(200)) return;
    xz_ui_set_text(text);
    bsp_display_unlock();
}

static void ui_tts_start(void)
{
    if (!bsp_display_lock(200)) return;
    xz_ui_set_state(XZ_UI_SPEAKING);
    bsp_display_unlock();
}

static void ui_tts_end(void)
{
    /* 听完一小段先笑一下，再回到中性；有这段“笑”界面才不像死板的状态机 */
    s_happyUntilMs = now_ms() + XZ_HAPPY_MS;
    if (!bsp_display_lock(200)) return;
    xz_ui_set_state(XZ_UI_HAPPY);
    bsp_display_unlock();
}

static void ui_error(const char *message)
{
    if (!bsp_display_lock(200)) return;
    xz_ui_set_state(XZ_UI_NEUTRAL);
    xz_ui_set_detail(message && message[0] ? message : "刚才没听清，再说一次试试");
    bsp_display_unlock();
}

static void ui_capture_info(unsigned ms, int rms)
{
    if (!bsp_display_lock(200)) return;
    char line[64];
    snprintf(line, sizeof(line), "%u.%u 秒 · 音量 %d", ms / 1000, (ms % 1000) / 100, rms);
    xz_ui_set_text(line);
    bsp_display_unlock();
}

static void ui_ptt_state(xz_ptt_state_t state)
{
    if (!bsp_display_lock(200)) return;
    switch (state) {
    case XZ_PTT_LISTENING:
        xz_ui_set_state(XZ_UI_LISTENING);
        xz_ui_set_detail("我在听，说完就好");
        break;
    case XZ_PTT_PLAYING:
        xz_ui_set_state(XZ_UI_SPEAKING);
        xz_ui_set_detail("我在说");
        break;
    case XZ_PTT_IDLE:
    default:
        xz_ui_set_state(XZ_UI_NEUTRAL);
        xz_ui_set_detail(kHintIdle());
        xz_ui_set_level(0);
        break;
    }
    bsp_display_unlock();
}

static void ui_level(int level)
{
    if (!bsp_display_lock(100)) return;
    xz_ui_set_level(level);
    bsp_display_unlock();
}

/* 每 2 秒一次（仅界面挂载时）：笑完回中性，久没人理转睡眠。
 * 60 秒退出由服务层做（它不依赖界面，桌面阶段也在跑）。 */
static void ui_tick(void)
{
    const uint32_t t = now_ms();
    if (s_happyUntilMs && (int32_t)(t - s_happyUntilMs) > 0) {
        s_happyUntilMs = 0;
        if (xz_ptt_state() == XZ_PTT_IDLE && bsp_display_lock(200)) {
            xz_ui_set_state(XZ_UI_NEUTRAL);
            xz_ui_set_detail(kHintIdle());
            bsp_display_unlock();
        }
        return;
    }
    if (!s_happyUntilMs && xz_ptt_state() == XZ_PTT_IDLE &&
        xz_app_bridge_idle_ms() > XZ_SLEEP_AFTER_MS) {
        if (bsp_display_lock(200)) {
            xz_ui_set_state(XZ_UI_SLEEP);
            xz_ui_set_detail("睡着啦，叫我一声");
            bsp_display_unlock();
        }
    }
}

/* 按住说话只负责按钮事件；listen start 与采集起停都在服务层，和唤醒走同一条路 */
static void ui_ptt_pressed(bool pressed)
{
    xz_app_bridge_ptt(pressed);
}

static const xz_app_ui_t s_ui = {
    .on_ptt_state = ui_ptt_state,
    .on_level = ui_level,
    .on_capture_info = ui_capture_info,
    .on_server_state = ui_server_state,
    .on_stt = ui_stt,
    .on_reply = ui_reply,
    .on_tts_start = ui_tts_start,
    .on_tts_end = ui_tts_end,
    .on_error = ui_error,
    .on_link = ui_link,
    .on_tick = ui_tick,
};

void XzApp::on_back_request()
{
    if (s_instance) s_instance->back();
}

void XzApp::requestBack()
{
    if (s_instance) s_instance->back();
}

void xz_app_request_back(void)
{
    XzApp::requestBack();
}

bool XzApp::init()
{
    return true;
}

bool XzApp::run()
{
    const lv_area_t area = getVisualArea();
    if (lv_area_get_width(&area) != 400 || lv_area_get_height(&area) != 300) {
        ESP_LOGE(TAG, "unexpected visual area %dx%d", (int)lv_area_get_width(&area),
                 (int)lv_area_get_height(&area));
        return false;
    }
    ESP_LOGI(TAG, "run");
    s_happyUntilMs = 0;

    xz_ui_set_back_cb(XzApp::on_back_request);
    xz_ui_set_ptt_cb(ui_ptt_pressed);
    /* 建界面必须在 LVGL 锁内：canvans 建好后 LVGL 任务会立刻跑 layout/重绘，
     * 半成品对象树被并发遍历会直接 LoadProhibited（M3 首刷实测）。锁是递归的，
     * 框架若已持锁也不会死等。 */
    if (!bsp_display_lock(500)) {
        ESP_LOGE(TAG, "display lock timeout on mount");
        return false;
    }
    xz_ui_mount(lv_screen_active(), area.x1, area.y1);
    xz_ui_set_state(XZ_UI_NEUTRAL);
    xz_ui_set_detail(xz_ptt_ready() ? "正在找电脑端…" : kHintIdle());
    xz_ui_set_ptt_enabled(xz_ptt_ready());
    bsp_display_unlock();
    /* 挂上界面回调并同步一次：唤醒先起采集、界面后到时，这里会直接把
     * 当前状态（聆听/播放）画出来，不用等下一次状态变化。 */
    xz_app_bridge_attach_ui(&s_ui);

#if CONFIG_XIAOZHI_LOOPBACK_SELFTEST
    /* 台架自测：进 App 等链路建好后自动按 2 秒。
     * 必须走 ui_ptt_pressed：listen start 是在那层发给电脑端的，
     * 直接调 xz_ptt_press() 只会录到音、服务端却不知道已经开始听，
     * 整段音频会被当作「没在听」丢掉。 */
    xTaskCreate([](void *) {
        vTaskDelay(pdMS_TO_TICKS(4000));
        ESP_LOGI(TAG, "BENCH auto press");
        ui_ptt_pressed(true);
        vTaskDelay(pdMS_TO_TICKS(2000));
        ui_ptt_pressed(false);
        vTaskDelete(nullptr);
    }, "xz_selftest", 4096, nullptr, 3, nullptr);
#endif
    return true;
}

bool XzApp::back()
{
    ESP_LOGI(TAG, "back -> close");
    return notifyCoreClosed();
}

bool XzApp::close()
{
    ESP_LOGI(TAG, "close");
    /* 先拆界面回调：之后再没有 LVGL 对象可画；音频和链路留在服务层，
     * 桌面阶段继续听唤醒，所以这里不 stop，只把没播完的音频丢掉。 */
    xz_app_bridge_detach_ui();
    xz_ptt_abort();
    if (bsp_display_lock(500)) {
        xz_ui_unmount();
        bsp_display_unlock();
    }
    return true;
}

bool XzApp::deinit()
{
    return true;
}

bool XzApp::pause()
{
    ESP_LOGI(TAG, "pause");
    return true;
}

bool XzApp::resume()
{
    ESP_LOGI(TAG, "resume");
    return true;
}
} // namespace xz
