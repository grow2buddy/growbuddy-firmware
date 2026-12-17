#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "xz_ptt.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 小芽语音服务（常驻）：把音频会话、AFE、WebSocket 链路从 App 里搬出来，
 * 让桌面阶段也能听唤醒；App 退化成它的界面，进出只挂拆回调。
 *
 * 生命周期：
 *   main -> xz_app_bridge_start()        音频 + 唤醒 + 链路常驻，状态 DORMANT（只听唤醒）
 *   XzApp::run()  -> attach_ui()         挂界面回调，同步一次当前状态
 *   XzApp::close()-> detach_ui()         拆界面回调，音频与链路继续跑
 *
 * 见 docs/首页唤醒与连续对话.md 第二节。 */

typedef struct {
    /* PTT 状态变化（聆听 / 播放 / 空闲），用来切表情与副标题。 */
    void (*on_ptt_state)(xz_ptt_state_t state);
    /* 采集电平 0..32767，画音量条。 */
    void (*on_level)(int level);
    /* 一段采集结束的摘要（毫秒 + rms），界面顶一行「1.2 秒 · 音量 320」。 */
    void (*on_capture_info)(unsigned ms, int rms);
    /* 电脑端会话状态：idle / listening / thinking / speaking。 */
    void (*on_server_state)(const char *state);
    void (*on_stt)(const char *text);
    void (*on_reply)(const char *text, const char *emotion);
    void (*on_tts_start)(void);
    void (*on_tts_end)(void);
    void (*on_error)(const char *message);
    /* 链路通/断。UI 没挂载时也会回调，实现要能容忍无界面。 */
    void (*on_link)(bool connected);
    /* 每 2 秒一次，且只在界面挂载时调用：表情计时在这里推进。 */
    void (*on_tick)(void);
} xz_app_ui_t;

/* 起常驻语音服务。音频被占用时返回错误，调用方继续走桌面，只是没有唤醒。 */
esp_err_t xz_app_bridge_start(void);

void xz_app_bridge_attach_ui(const xz_app_ui_t *ui);
void xz_app_bridge_detach_ui(void);
bool xz_app_bridge_foreground(void);

/* 界面刚挂载完：按 xz_ptt 当前状态与链路状态把界面同步一次
 * （唤醒先起采集、界面后起来时，界面必须知道自己已经在听了）。 */
void xz_app_bridge_sync_ui(void);

/* 按住说话：pressed=true 发 listen start 并开录，false 收尾上行。
 * 界面只管按钮事件，协议细节留在服务层。 */
void xz_app_bridge_ptt(bool pressed);

/* 有人用过语音（唤醒 / 说话 / 回应）就刷新一次，60 秒空闲从最后一次算。 */
void xz_app_bridge_mark_active(void);
uint32_t xz_app_bridge_idle_ms(void);

/* 让出音频会话给提醒播报（gb_voice 打不开 Music 会话时调），播完再收回。
 * 让位期间唤醒暂停、下行音频丢弃，最长 2 秒内生效。 */
bool xz_app_bridge_audio_yield(bool yield);

#ifdef __cplusplus
}
#endif
