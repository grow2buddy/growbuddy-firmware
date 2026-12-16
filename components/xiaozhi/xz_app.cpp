#include "xz_app.hpp"

#include <cstdio>
#include <cstring>
#include <new>

#include "bsp/esp-bsp.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "gb_terminal.h"
#include "gb_xz_audio.h"
#include "xz_proto.h"
#include "xz_ptt.h"
#include "xz_ui.h"

namespace xz {
static const char *TAG = "XzApp";
XzApp *XzApp::s_instance = nullptr;

/* 语音端口与配对令牌都由 gb_terminal 统一保管（家庭桥发现后写入 NVS），
 * 小芽这边不直接碰 g_model，避免两个组件互相 include 私有头文件。 */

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

/* 说话/应答都算“有人用”，用来区分「睡着」和「在用」两种中性态 */
static volatile uint32_t s_lastActiveMs = 0;
static volatile uint32_t s_happyUntilMs = 0;

static inline uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void mark_active(void)
{
    s_lastActiveMs = now_ms();
}

#define XZ_SLEEP_AFTER_MS 180000u /* 3 分钟没人理，表情转睡眠 */
#define XZ_HAPPY_MS 1200u         /* 说完话笑一下的时长 */

static uint16_t voice_port()
{
    char host[40];
    char token[96];
    uint16_t port = 0;
    if (gb_terminal_voice_endpoint(host, sizeof(host), &port, token, sizeof(token))) return port;
    return 8789;
}

/* ---- 电脑端事件：都在 WS 接收任务里跑，改 LVGL 前先拿显示锁 ---- */

static void on_link(bool connected)
{
    if (!bsp_display_lock(200)) return;
    if (connected) {
        xz_ui_set_state(XZ_UI_NEUTRAL);
        xz_ui_set_detail("连上了，按住下面说话");
        xz_ui_set_ptt_enabled(true);
    } else {
        xz_ui_set_state(XZ_UI_OFFLINE);
        xz_ui_set_detail("没连上电脑端，正在重试…");
    }
    bsp_display_unlock();
}

static void on_ready()
{
    ui_detail("我听着呢");
}

static void on_state(const char *state)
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
        xz_ui_set_detail("按住下面说话");
        xz_ui_set_level(0);
    }
    bsp_display_unlock();
}

static void on_stt(const char *text)
{
    if (!bsp_display_lock(200)) return;
    xz_ui_set_text(text);
    bsp_display_unlock();
}

static void on_reply(const char *text, const char *emotion)
{
    (void)emotion;
    mark_active();
    if (!bsp_display_lock(200)) return;
    xz_ui_set_text(text);
    bsp_display_unlock();
}

static void on_tts_start()
{
    mark_active();
    if (!bsp_display_lock(200)) return;
    xz_ui_set_state(XZ_UI_SPEAKING);
    bsp_display_unlock();
}

static int s_rxFrames = 0;

static void on_audio(const int16_t *pcm, size_t samples)
{
    s_rxFrames++;
    if (xz_ptt_play_append(pcm, samples) != ESP_OK) {
        ESP_LOGW(TAG, "play append failed (%u samples)", (unsigned)samples);
    }
}

static void on_tts_end()
{
    ESP_LOGI(TAG, "tts done: %d downlink frames", s_rxFrames);
    s_rxFrames = 0;
    /* 听完一小段先笑一下，再回到中性；有这段“笑”界面才不像死板的状态机 */
    s_happyUntilMs = now_ms() + XZ_HAPPY_MS;
    if (bsp_display_lock(200)) {
        xz_ui_set_state(XZ_UI_HAPPY);
        bsp_display_unlock();
    }
}

static void on_error(const char *code, const char *message)
{
    ESP_LOGW(TAG, "server error: %s %s", code ? code : "", message ? message : "");
    if (!bsp_display_lock(200)) return;
    xz_ui_set_state(XZ_UI_NEUTRAL);
    xz_ui_set_detail(message && message[0] ? message : "刚才没听清，再说一次试试");
    bsp_display_unlock();
}

/* ---- PTT 回调：都在 xz_ptt 任务里跑 ---- */

/* M4：离线唤醒（或播放中抢话）命中后，和按一下按钮等价——先告诉电脑端「我开始听了」，
 * 后面的采集与上行完全复用 PTT 那条路，服务端不需要知道这次是人按的还是喊出来的。 */
static void on_wake()
{
    mark_active();
    ESP_LOGI(TAG, "wake: hands-free capture start");
    if (xz_proto_connected()) {
        const int rc = xz_proto_send_listen(true);
        if (rc < 0) ESP_LOGW(TAG, "listen start send failed (%d)", rc);
    }
    if (!bsp_display_lock(200)) return;
    xz_ui_set_state(XZ_UI_LISTENING);
    xz_ui_set_detail("我在听，说完就好");
    bsp_display_unlock();
}

static void on_ptt_state(xz_ptt_state_t state)
{
    if (!bsp_display_lock(200)) return;
    switch (state) {
    case XZ_PTT_LISTENING:
        xz_ui_set_state(XZ_UI_LISTENING);
        xz_ui_set_detail("松开发送");
        break;
    case XZ_PTT_PLAYING:
        xz_ui_set_state(XZ_UI_SPEAKING);
        xz_ui_set_detail("我在说");
        break;
    case XZ_PTT_IDLE:
    default:
        xz_ui_set_state(XZ_UI_NEUTRAL);
        xz_ui_set_detail(xz_proto_connected() ? "按住下面说话" : "没连上电脑端，正在重试…");
        xz_ui_set_level(0);
        break;
    }
    bsp_display_unlock();
}

static void on_ptt_level(int level)
{
    if (!bsp_display_lock(100)) return;
    xz_ui_set_level(level);
    bsp_display_unlock();
}

/* 松开后：有链路就上行给电脑端；没链路退回本地回放，至少让孩子知道录到了。 */
static void on_capture_done(const int16_t *pcm, size_t samples)
{
    if (!pcm || samples == 0) return;
    mark_active();
    xz_ptt_capture_stats_t stats = {};
    xz_ptt_get_stats(&stats);
    if (bsp_display_lock(200)) {
        char line[96];
        snprintf(line, sizeof(line), "%u.%u 秒 · 音量 %d", (unsigned)(samples / GB_XZ_SESSION_RATE),
                 (unsigned)((samples * 10 / GB_XZ_SESSION_RATE) % 10), stats.rms);
        xz_ui_set_text(line);
        bsp_display_unlock();
    }

    if (xz_proto_connected()) {
        const int frames = xz_proto_send_pcm(pcm, samples);
        xz_proto_send_listen(false);
        ESP_LOGI(TAG, "uplink %u samples in %d frames (rms=%d peak=%d)", (unsigned)samples, frames,
                 stats.rms, stats.peak);
        if (frames < 0) {
            ui_detail("上行失败，检查电脑端");
            return;
        }
        if (bsp_display_lock(200)) {
            xz_ui_set_state(XZ_UI_THINKING);
            xz_ui_set_detail("让我想想…");
            bsp_display_unlock();
        }
        return;
    }

    /* 离线兜底：本地回放，证明采集链路是通的 */
    if (xz_ptt_play(pcm, samples) != ESP_OK) ESP_LOGW(TAG, "local playback failed");
}

static void on_ptt_pressed(bool pressed)
{
    mark_active();
    if (pressed) {
        if (xz_proto_connected()) {
            const int rc = xz_proto_send_listen(true);
            if (rc < 0) ESP_LOGW(TAG, "listen start send failed (%d)", rc);
        }
        xz_ptt_press();
    } else {
        xz_ptt_release();
    }
}

/* 心跳 + 迟到的链路：进 App 时 WiFi 可能还没拿到 IP，或者用户刚开电脑端，
 * 这里每 2 秒检查一次，条件满足就建链（xz_proto_start 失败会由 WS 任务自己重试）。 */
static volatile bool s_linkRun = true;

static void link_task(void *arg)
{
    (void)arg;
    bool started = false;
    char host[40] = {};
    char token[96] = {};
    uint16_t port = 0;
    while (s_linkRun) {
        if (!started) {
            if (gb_terminal_voice_endpoint(host, sizeof(host), &port, token, sizeof(token))) {
                const xz_proto_handlers_t handlers = {
                    .on_link = on_link,
                    .on_ready = on_ready,
                    .on_state = on_state,
                    .on_stt = on_stt,
                    .on_reply = on_reply,
                    .on_tts_start = on_tts_start,
                    .on_tts_end = on_tts_end,
                    .on_error = on_error,
                    .on_audio = on_audio,
                };
                char devId[16] = {};
                snprintf(devId, sizeof(devId), "gb-%s", gb_terminal_device_code());
                if (xz_proto_start(host, port, token, devId, GB_TERMINAL_FW, &handlers) == ESP_OK) {
                    started = true;
                } else {
                    ESP_LOGW(TAG, "voice link start failed, retry in 2s");
                }
            } else {
                ui_detail("还在找电脑端，确认终端已配对、和电脑在同一 WiFi");
            }
        }
        xz_proto_tick();

        /* 表情的两个“时间感”：说完笑一下 → 回到中性；太久没人理 → 睡着。
         * 只有中性态才允许转睡眠，避免把正在播报/听音的状态顶掉。 */
        const uint32_t t = now_ms();
        if (s_happyUntilMs && (int32_t)(t - s_happyUntilMs) > 0) {
            s_happyUntilMs = 0;
            if (bsp_display_lock(200)) {
                xz_ui_set_state(XZ_UI_NEUTRAL);
                xz_ui_set_detail("按住下面说话");
                bsp_display_unlock();
            }
        } else if (!s_happyUntilMs && (t - s_lastActiveMs) > XZ_SLEEP_AFTER_MS) {
            if (bsp_display_lock(200)) {
                xz_ui_set_state(XZ_UI_SLEEP);
                xz_ui_set_detail("睡着啦，按一下叫我");
                bsp_display_unlock();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    /* 栈是 WithCaps 申请的，必须配 WithCaps 删，否则 PSRAM 那块会漏 */
    vTaskDeleteWithCaps(nullptr);
}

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
    mark_active();

    xz_ui_set_back_cb(XzApp::on_back_request);
    xz_ui_set_ptt_cb(on_ptt_pressed);
    /* 建界面必须在 LVGL 锁内：canvans 建好后 LVGL 任务会立刻跑 layout/重绘，
     * 半成品对象树被并发遍历会直接 LoadProhibited（M3 首刷实测）。锁是递归的，
     * 框架若已持锁也不会死等。 */
    if (!bsp_display_lock(500)) {
        ESP_LOGE(TAG, "display lock timeout on mount");
        return false;
    }
    xz_ui_mount(lv_screen_active(), area.x1, area.y1);
    xz_ui_set_state(XZ_UI_NEUTRAL);
    xz_ui_set_detail("正在找电脑端…");
    bsp_display_unlock();

    const xz_ptt_handlers_t handlers = {
        .on_state = on_ptt_state,
        .on_capture_done = on_capture_done,
        .on_level = on_ptt_level,
        .on_wake = on_wake,
    };
    /* 链路任务栈放 PSRAM：进 App 时 Brookesia + LVGL 已经把内部 RAM 啃到最大可用块
     * 只剩 7.6KB（M4 首刷实测），8KB 栈根本开不出来，整台机器就只剩按住说话。
     * 用 WithCaps 申请 PSRAM 栈，栈还能给大一点（12KB）。 */
    s_linkRun = true;
    if (xTaskCreateWithCaps(link_task, "xz_link", 12288, nullptr, 4, nullptr,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGE(TAG, "no task for link (internal largest=%u psram largest=%u)",
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    }

    const esp_err_t ret = xz_ptt_start(&handlers);
    if (ret != ESP_OK) {
        /* 音频被 Music / Mic Test 占用：界面降级，不假装能用 */
        ESP_LOGW(TAG, "audio busy: %s", esp_err_to_name(ret));
        xz_ui_set_state(XZ_UI_OFFLINE);
        xz_ui_set_detail("喇叭正被占用，先退出音乐再回来");
        xz_ui_set_ptt_enabled(false);
        return true;
    }
    xz_ui_set_ptt_enabled(true);

#if CONFIG_XIAOZHI_LOOPBACK_SELFTEST
    /* 台架自测：进 App 等链路建好后自动按 2 秒。
     * 必须走 on_ptt_pressed：listen start 是在那里发给电脑端的，
     * 直接调 xz_ptt_press() 只会录到音、服务端却不知道已经开始听，
     * 整段音频会被当作「没在听」丢掉。 */
    xTaskCreate([](void *) {
        vTaskDelay(pdMS_TO_TICKS(4000));
        ESP_LOGI(TAG, "BENCH auto press");
        on_ptt_pressed(true);
        vTaskDelay(pdMS_TO_TICKS(2000));
        on_ptt_pressed(false);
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
    /* 先停链路再停 PTT：避免下行音频还在往已释放的播放缓冲里写 */
    s_linkRun = false;
    xz_proto_stop();
    xz_ptt_stop();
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

