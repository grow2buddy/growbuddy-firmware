#include "xz_app_bridge.h"

#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "gb_terminal.h"
#include "gb_xz_audio.h"
#include "xz_app.hpp"
#include "xz_proto.h"

static const char *TAG = "xz_bridge";

namespace {

/* 开机 3 秒内不响应唤醒：上电时环境音（插拔、开关电源）容易蹭到唤醒词 */
constexpr uint32_t kBootGraceMs = 3000;
/* AFE 起来后内部堆只剩几十 KB，必须等桌面 Apps 全部装完再初始化，否则会把后面的 App 挤掉。
 * 这里再额外等一秒，让首帧刷完、桌面稳定。 */
constexpr uint32_t kBootDelayMs = 1000;
/* 最后一次有效对话之后多久回桌面（P0-3）。只在界面挂载且空闲时计时。 */
constexpr uint32_t kIdleBackMs = 60000;
/* 链路/心跳/界面 tick 的周期 */
constexpr uint32_t kTickMs = 2000;
/* 夜间关麦窗口（P0-5）：21:30 之后到次日 07:00 不监听唤醒 */
constexpr int kNightStartMin = 21 * 60 + 30;
constexpr int kNightEndMin = 7 * 60;
/* 时间每 30 秒看一次就够：跨过边界最多晚半分钟关/开麦 */
constexpr uint32_t kNightCheckMs = 30000;

const xz_app_ui_t *s_ui = nullptr;      /* 界面回调；App 进出时挂拆 */
volatile bool s_foreground = false;
volatile bool s_linkRun = true;
TaskHandle_t s_linkTask = nullptr;
int64_t s_startedMs = 0;
volatile int64_t s_lastActiveMs = 0;
bool s_linkStarted = false;
bool s_linkReported = false;
/* 链路当前实际用的端点。家长在电脑端点一次「添加设备」后，端口或令牌都会变；
 * ws 自己只会重连旧地址，所以必须留一份当前值来比对。 */
char s_endHost[40] = {};
uint16_t s_endPort = 0;
char s_endToken[96] = {};

int64_t now_ms()
{
    return esp_timer_get_time() / 1000;
}

/* 夜间关麦：21:30–07:00 不监听唤醒。界面开着（家长点了小芽）就临时开麦，
 * 退出页面后由下一次检查关回去。时间没对上时按白天处理，别把孩子锁在门外。 */
void apply_night_window(bool force)
{
    static int64_t lastCheck = 0;
    if (!force && now_ms() - lastCheck < (int64_t)kNightCheckMs) return;
    lastCheck = now_ms();
    struct tm tm = {};
    if (!gb_terminal_now(&tm)) return;
    const int minute = tm.tm_hour * 60 + tm.tm_min;
    const bool night = minute >= kNightStartMin || minute < kNightEndMin;
    const bool wantSuspend = night && !s_foreground;
    if (wantSuspend == xz_ptt_suspended()) return;
    ESP_LOGI(TAG, "night window %02d:%02d -> microphone %s", tm.tm_hour, tm.tm_min,
             wantSuspend ? "off" : "on");
    xz_ptt_suspend(wantSuspend);
}

void ui_ptt_state(xz_ptt_state_t state)
{
    if (s_ui && s_ui->on_ptt_state) s_ui->on_ptt_state(state);
}

void ui_server_state(const char *state)
{
    if (s_ui && s_ui->on_server_state) s_ui->on_server_state(state);
}

/* ---- 电脑端事件：都在 WS 接收任务里跑 ---- */

void proto_link(bool connected)
{
    if (connected) s_linkStarted = true;
    /* 连续对话只在有电脑端时开：离线点一下说话只做本地回放，别白开 6 秒麦 */
    xz_ptt_set_continuous(connected);
    /* 每 2 秒重试时不要反复刷界面；只在状态翻转时通知 */
    if (s_linkReported == connected) return;
    s_linkReported = connected;
    ESP_LOGI(TAG, "link %s", connected ? "up" : "down");
    if (s_ui && s_ui->on_link) s_ui->on_link(connected);
}

void proto_ready()
{
    if (s_ui && s_ui->on_link) s_ui->on_link(true);
}

void proto_state(const char *state)
{
    if (state && !strcmp(state, "listening")) xz_app_bridge_mark_active();
    ui_server_state(state);
}

void proto_stt(const char *text)
{
    if (s_ui && s_ui->on_stt) s_ui->on_stt(text);
}

void proto_reply(const char *text, const char *emotion)
{
    xz_app_bridge_mark_active();
    if (s_ui && s_ui->on_reply) s_ui->on_reply(text, emotion);
}

void proto_tts_start()
{
    xz_app_bridge_mark_active();
    if (s_ui && s_ui->on_tts_start) s_ui->on_tts_start();
}

void proto_tts_end()
{
    /* 先告诉播放端「不会再来了」，它据此把统计切到「放空即结束」，
     * 然后排一个 6 秒的连续对话窗口（孩子直接接着说，不用再喊唤醒词）。 */
    xz_ptt_tts_done();
    if (s_ui && s_ui->on_tts_end) s_ui->on_tts_end();
}

void proto_error(const char *code, const char *message)
{
    ESP_LOGW(TAG, "server error: %s %s", code ? code : "", message ? message : "");
    if (s_ui && s_ui->on_error) s_ui->on_error(message);
}

/* 电脑端主动播报（提醒到点）：文本先上屏，音频随后从同一条 WS 下来。
 * 提醒优先于对话，xz_ptt 会掐掉正在进行的这一轮。 */
void proto_notify_start(const char *text)
{
    xz_app_bridge_mark_active();
    if (s_ui && s_ui->on_reply) s_ui->on_reply(text ? text : "", "notify");
    xz_ptt_notify_start();
}

void proto_notify_end(void)
{
    xz_ptt_notify_end();
}

/* gb_ui 到点提醒时问一句：能不能交给电脑端合成？
 * 能就返回 true（音频从 notify 回来），不能就让 gb_ui 走老的 HTTP /voice。 */
bool remote_speak(const char *text)
{
    if (!xz_ptt_ready() || !xz_proto_connected() || !text || !text[0]) return false;
    if (xz_proto_send_speak(text) < 0) {
        ESP_LOGW(TAG, "speak request send failed");
        return false;
    }
    ESP_LOGI(TAG, "reminder speech handed to PC: %.40s", text);
    return true;
}

void proto_audio(const int16_t *pcm, size_t samples)
{
    /* 让位给提醒播报时下行音频直接丢，别攒到播报结束再一起放 */
    if (xz_ptt_play_append(pcm, samples) != ESP_OK) {
        ESP_LOGD(TAG, "downlink dropped (%u samples)", (unsigned)samples);
    }
}

/* ---- PTT 回调：都在 xz_ptt 任务里跑 ---- */

void ptt_state_changed(xz_ptt_state_t state)
{
    ui_ptt_state(state);
}

void ptt_level(int level)
{
    if (s_ui && s_ui->on_level) s_ui->on_level(level);
}

/* 唤醒（或播放中抢话）命中：采集由 xz_ptt 自己起，这里只负责「让界面出现」
 * 和「告诉电脑端我开始听了」。 */
void ptt_woke()
{
    if (now_ms() - s_startedMs < (int64_t)kBootGraceMs) {
        ESP_LOGI(TAG, "wake ignored during boot grace");
        xz_ptt_abort();
        return;
    }
    xz_app_bridge_mark_active();
    if (xz_proto_connected()) {
        const int rc = xz_proto_send_listen(true);
        if (rc < 0) ESP_LOGW(TAG, "listen start send failed (%d)", rc);
    }
    if (!s_foreground) {
        ESP_LOGI(TAG, "wake on desktop -> open xiaoya");
        gb_terminal_launch(2);
    }
}

void ptt_capture_done(const int16_t *pcm, size_t samples)
{
    if (!pcm || samples == 0) return;
    xz_app_bridge_mark_active();
    xz_ptt_capture_stats_t stats = {};
    xz_ptt_get_stats(&stats);
    const unsigned ms = (unsigned)(samples * 1000 / GB_XZ_SESSION_RATE);
    if (s_ui && s_ui->on_capture_info) s_ui->on_capture_info(ms, stats.rms);

    if (xz_proto_connected()) {
        const int frames = xz_proto_send_pcm(pcm, samples);
        xz_proto_send_listen(false);
        ESP_LOGI(TAG, "uplink %u ms in %d frames (rms=%d peak=%d)", ms, frames, stats.rms,
                 stats.peak);
        if (frames < 0 && s_ui && s_ui->on_error) s_ui->on_error("上行失败，检查电脑端");
        return;
    }

    /* 离线兜底：本地回放，至少让孩子知道录到了 */
    if (xz_ptt_play(pcm, samples) != ESP_OK) ESP_LOGW(TAG, "local playback failed");
}

/* ---- 常驻链路 + 心跳 + 空闲计时 ---- */

void link_task(void *)
{
    char host[40] = {};
    char token[96] = {};
    uint16_t port = 0;

    while (s_linkRun) {
        const bool haveEndpoint = gb_terminal_voice_endpoint(host, sizeof(host), &port, token, sizeof(token));

        /* 电脑端换了端口或重新发了令牌（家长点了「添加设备」）：ws 自己只会重连旧地址，
         * 这里把链路停掉重建，不然孩子喊了没反应，非要拔电重启才好。 */
        if (s_linkStarted &&
            (!haveEndpoint || port != s_endPort || strcmp(host, s_endHost) != 0 ||
             strcmp(token, s_endToken) != 0)) {
            ESP_LOGW(TAG, "voice endpoint changed %s:%u -> %s:%u, restart link", s_endHost,
                     (unsigned)s_endPort, host, (unsigned)port);
            xz_proto_stop();
            s_linkStarted = false;
            s_linkReported = false;
            if (s_ui && s_ui->on_link) s_ui->on_link(false);
        }

        if (!s_linkStarted && haveEndpoint) {
            const xz_proto_handlers_t handlers = {
                .on_link = proto_link,
                .on_ready = proto_ready,
                .on_state = proto_state,
                .on_stt = proto_stt,
                .on_reply = proto_reply,
                .on_tts_start = proto_tts_start,
                .on_tts_end = proto_tts_end,
                .on_error = proto_error,
                .on_notify_start = proto_notify_start,
                .on_notify_end = proto_notify_end,
                .on_audio = proto_audio,
            };
            char devId[16] = {};
            snprintf(devId, sizeof(devId), "gb-%s", gb_terminal_device_code());
            const esp_err_t linkRet =
                xz_proto_start(host, port, token, devId, GB_TERMINAL_FW, &handlers);
            /* INVALID_STATE = 链路已在跑（ws 自己会一直重连），别再重启一遍 */
            if (linkRet == ESP_OK || linkRet == ESP_ERR_INVALID_STATE) {
                s_linkStarted = true;
                snprintf(s_endHost, sizeof(s_endHost), "%s", host);
                s_endPort = port;
                snprintf(s_endToken, sizeof(s_endToken), "%s", token);
            } else {
                ESP_LOGW(TAG, "voice link start failed (%s), retry in %us",
                         esp_err_to_name(linkRet), (unsigned)(kTickMs / 1000));
            }
        } else if (!s_linkStarted && !haveEndpoint && s_linkReported) {
            s_linkReported = false;
            if (s_ui && s_ui->on_link) s_ui->on_link(false);
        }

        xz_proto_tick();
        apply_night_window(false);

        /* 60 秒没有任何有效对话：回桌面。只在界面挂载且真正空闲时计时，
         * 正在听/正在说/正在想都不算“没人理”。 */
        if (s_foreground && xz_ptt_state() == XZ_PTT_IDLE &&
            (now_ms() - s_lastActiveMs) > (int64_t)kIdleBackMs) {
            ESP_LOGI(TAG, "idle %us, back to desktop", (unsigned)(kIdleBackMs / 1000));
            s_lastActiveMs = now_ms(); /* 防抖：等 close 真正跑完 */
            xz::xz_app_request_back();
        }

        if (s_foreground && s_ui && s_ui->on_tick) s_ui->on_tick();

        vTaskDelay(pdMS_TO_TICKS(kTickMs));
    }

    /* 栈是 WithCaps 申请的，必须配 WithCaps 删，否则 PSRAM 那块会漏 */
    vTaskDeleteWithCaps(nullptr);
}

/* 语音服务延迟起：桌面首帧之后再吃 AFE 那份内部 RAM。 */
void boot_task(void *)
{
    vTaskDelay(pdMS_TO_TICKS(kBootDelayMs));

    const xz_ptt_handlers_t handlers = {
        .on_state = ptt_state_changed,
        .on_capture_done = ptt_capture_done,
        .on_level = ptt_level,
        .on_wake = ptt_woke,
    };
    const esp_err_t ret = xz_ptt_start(&handlers);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "voice service not started: %s", esp_err_to_name(ret));
        vTaskDelete(nullptr);
        return;
    }

    /* 让提醒播报能在需要时借走音频（gb_voice 打不开 Music 会话时调） */
    gb_terminal_set_audio_yield(xz_app_bridge_audio_yield);
    /* 提醒语音优先走电脑端合成 + notify 下发，不抢音频会话（P1） */
    gb_terminal_set_remote_speak(remote_speak);

    s_linkRun = true;
    if (xTaskCreateWithCaps(link_task, "xz_link", 12288, nullptr, 4, &s_linkTask,
                            MALLOC_CAP_SPIRAM) != pdPASS) {
        ESP_LOGW(TAG, "no PSRAM for link task, voice stays local");
    }
    ESP_LOGI(TAG, "voice service up: wake=%s", xz_ptt_ready() ? "on" : "off");
    vTaskDelete(nullptr);
}

} // namespace

esp_err_t xz_app_bridge_start(void)
{
    if (s_startedMs) return ESP_OK;
    s_startedMs = now_ms();
    s_lastActiveMs = s_startedMs;

    /* 只建一个小任务就返回，AFE 初始化放到桌面稳定之后，别卡住 app_main */
    if (xTaskCreate(boot_task, "xz_boot", 4096, nullptr, 3, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "no stack for voice boot task");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void xz_app_bridge_attach_ui(const xz_app_ui_t *ui)
{
    s_ui = ui;
    s_foreground = true;
    xz_app_bridge_mark_active();
    ESP_LOGI(TAG, "ui attached");
    xz_app_bridge_sync_ui();
    /* 夜里家长主动点了小芽：临时开麦，退出页面再关 */
    apply_night_window(true);
}

void xz_app_bridge_detach_ui(void)
{
    s_foreground = false;
    s_ui = nullptr;
    ESP_LOGI(TAG, "ui detached");
    apply_night_window(true);
}

bool xz_app_bridge_foreground(void)
{
    return s_foreground;
}

void xz_app_bridge_sync_ui(void)
{
    if (!s_ui) return;

    if (!xz_proto_connected()) {
        if (s_ui->on_link) s_ui->on_link(false);
        return;
    }
    if (s_ui->on_link) s_ui->on_link(true);
    /* 唤醒先起采集、界面后到：必须让界面知道「我已经在听了」 */
    if (s_ui->on_ptt_state) s_ui->on_ptt_state(xz_ptt_state());
}

void xz_app_bridge_ptt(bool pressed)
{
    if (!xz_ptt_ready()) return;
    xz_app_bridge_mark_active();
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

void xz_app_bridge_mark_active(void)
{
    s_lastActiveMs = now_ms();
}

uint32_t xz_app_bridge_idle_ms(void)
{
    const int64_t idle = now_ms() - s_lastActiveMs;
    return idle > 0 ? (uint32_t)idle : 0;
}

bool xz_app_bridge_audio_yield(bool yield)
{
    if (!xz_ptt_ready()) return false;
    if (yield) {
        /* 先掐掉正在进行的采集/播放，再让出 I2S，否则 gb_voice 的 open 还是抢不到 */
        xz_ptt_abort();
        ui_ptt_state(XZ_PTT_IDLE);
    }
    const bool ok = xz_ptt_yield(yield);
    ESP_LOGI(TAG, "audio %s: %s", yield ? "yield" : "resume", ok ? "ok" : "timeout");
    return ok;
}
