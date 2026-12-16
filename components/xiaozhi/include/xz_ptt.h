#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* PTT（按住说话）状态机：把「按下→采集→松开→上行/回放」做成一个小任务，
 * 采集与播放都只碰 gb_xz_audio_*，不直接接触 I2S。
 *
 * M1 阶段：松开后直接本地回放同一段录音（麦克风回环自测），用来验证
 * ES7210/ES8311 枚举、TDM 通道对齐、增益与有无削波；
 * M2 起：on_capture_done 改成把缓冲交给 WebSocket 上行，回放改播 TTS 下行。 */

typedef enum {
    XZ_PTT_IDLE = 0,
    XZ_PTT_LISTENING,
    XZ_PTT_PLAYING,
} xz_ptt_state_t;

typedef struct {
    /* 状态变化（在 PTT 任务里回调，禁止在里面做阻塞操作）。 */
    void (*on_state)(xz_ptt_state_t state);
    /* 一段采集结束；pcm 指向内部缓冲，只在回调期间有效。 */
    void (*on_capture_done)(const int16_t *pcm, size_t samples);
    /* 采集过程中每约 100ms 回调一次当前电平（0..32767），用于界面音量条。 */
    void (*on_level)(int level);
    /* 离线唤醒词命中（M4）：回调后 PTT 会自动开始采集，说完由 VAD 收尾，
     * 不用再按。回调里要发 listen start，和按下说话走同一条上行路径。 */
    void (*on_wake)(void);
} xz_ptt_handlers_t;

/* 打开音频会话并起 PTT 任务；失败时返回错误（音频被 Music/Mic Test 占用时是 INVALID_STATE）。 */
esp_err_t xz_ptt_start(const xz_ptt_handlers_t *handlers);
void xz_ptt_stop(void);
bool xz_ptt_ready(void);
xz_ptt_state_t xz_ptt_state(void);

/* 按下/松开。按下时若当前在放音，先打断（M4 全双工抢话的基础）。 */
void xz_ptt_press(void);
void xz_ptt_release(void);
/* 立即打断采集与播放。 */
void xz_ptt_abort(void);

/* 把一段 16k 单声道 PCM 交出去播放（内部拷贝，调用后即可释放入参）。 */
esp_err_t xz_ptt_play(const int16_t *pcm, size_t samples);
/* 流式追加播放：电脑端 200ms 一帧陆续下发时用，内部按「最后一次追加后 0.8 秒无新数据」收尾。
 * 第一次追加（不在播放态）会自动从缓冲头开始。 */
esp_err_t xz_ptt_play_append(const int16_t *pcm, size_t samples);
/* 等待播放结束（最多 timeout_ms），供台架自测串行化用。 */
bool xz_ptt_wait_idle(uint32_t timeout_ms);

/* 最近一段采集的电平统计，串口/界面调试用。 */
typedef struct {
    int rms;
    int peak;
    bool clipped;
    size_t samples;
} xz_ptt_capture_stats_t;
void xz_ptt_get_stats(xz_ptt_capture_stats_t *out);

#ifdef __cplusplus
}
#endif
