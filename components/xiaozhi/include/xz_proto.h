#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 小芽语音会话协议层（终端 ↔ 电脑端 voicebridge，默认 TCP 8789）。
 *
 * 报文与电脑端 src/main/voicebridge/protocol.ts 一一对应：
 *   文本帧 = JSON 控制报文；二进制帧 = PCM16LE 单声道 16k，每帧 ≤ 200ms（6400 字节）。
 * 本层只做「收发 + 解析 + 分派」，不懂业务：识别结果、回应文本、下行音频都通过回调交出去，
 * 由 xz_app 决定怎么画界面、怎么喂给播放缓冲。 */

typedef struct {
    /** 链路状态；true = WS 握手完成（此时才允许发 listen）。 */
    void (*on_link)(bool connected);
    /** ready 报文：会话已建立，可以开始说话。 */
    void (*on_ready)(void);
    /** state：idle / listening / thinking / speaking。 */
    void (*on_state)(const char *state);
    /** stt：这句话被识别成什么。 */
    void (*on_stt)(const char *text);
    /** reply：电脑端准备回应的文字（TTS 音频随后到达）。 */
    void (*on_reply)(const char *text, const char *emotion);
    /** tts start/stop：下行音频开始/结束。 */
    void (*on_tts_start)(void);
    void (*on_tts_end)(void);
    /** error：中文提示语已经在 message 里，界面直接显示。 */
    void (*on_error)(const char *code, const char *message);
    /** notify start：电脑端主动播报（提醒到点），text 是要显示的文本，后面跟二进制音频。 */
    void (*on_notify_start)(const char *text);
    /** notify stop：这段播报的音频发完了。 */
    void (*on_notify_end)(void);
    /** 下行音频（16k 单声道，一帧 200ms 左右）。 */
    void (*on_audio)(const int16_t *pcm, size_t samples);
} xz_proto_handlers_t;

/* 建链：host/port 来自 gb_model.bridgeIp / bridgePort+1，token 是 8788 配对拿到的令牌。 */
esp_err_t xz_proto_start(const char *host, uint16_t port, const char *token, const char *device_id,
                         const char *fw_version, const xz_proto_handlers_t *handlers);
void xz_proto_stop(void);
bool xz_proto_connected(void);

/* 按下/松开的语义与电脑端一致：start 表示开始一句、stop 表示这句说完了。 */
int xz_proto_send_listen(bool start);
/* 打断当前回应（播放中抢话或返回键）。 */
int xz_proto_send_abort(void);
/* 上行一段 16k 单声道 PCM：内部按 200ms 切片，返回实际送出的帧数（<0 失败）。 */
int xz_proto_send_pcm(const int16_t *pcm, size_t samples);
/* 请电脑端合成并下发一段播报（提醒到点）：音频从下行 notify 回来。
 * 走同一条 WS，不抢音频会话；返回 <0 表示没连上，调用方回落到 HTTP /voice。 */
int xz_proto_send_speak(const char *text);
/* 周期心跳（20 秒一次 ping）；由界面任务按需调用，不调用也不影响收音频。 */
void xz_proto_tick(void);

#ifdef __cplusplus
}
#endif
