#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* esp-sr 的 AFE 薄封装：唤醒词 + 回声消除 + VAD 三件事收在这一层。
 *
 * 输入是 BSP 的 TDM 两路（MIC1 近讲 + MIC3 回声参考），AFE 输入格式串用 "MR"；
 * 输出是「这一帧是否唤醒 / 是否有人声 / 处理后的单声道 PCM」。
 *
 * 为什么把 AFE 塞进 PTT 任务而不是单起一个任务：
 * I2S 采集只有一条通道，两个任务抢读必然错位；PTT 任务本来就独占采集，
 * 让它每 20ms 读一次同时喂 AFE，播放、抢话、唤醒就共用同一份时间轴。 */

typedef struct {
    bool woke;              /* 这一帧检出唤醒词 */
    int wake_index;         /* 唤醒词编号（多唤醒词时用） */
    bool speaking;          /* VAD 判定当前帧有人声 */
    const int16_t *mic;     /* AEC/降噪后的单声道 16k；只在下次 xz_afe_feed 前有效 */
    size_t mic_samples;     /* mic 的样本数 */
} xz_afe_result_t;

/* 加载 model 分区里的模型并创建 AFE。没有模型分区或模型不匹配时返回错误，
 * 调用方应退回「只有 PTT、没有唤醒」的模式，不能让对话整个不可用。 */
esp_err_t xz_afe_start(void);
void xz_afe_stop(void);
bool xz_afe_ready(void);

/* 每次喂多少帧（每声道）。读 I2S 时按这个粒度切块最省事。 */
int xz_afe_chunk_samples(void);
/* 当前生效的唤醒词模型名（日志/界面提示用），未启动时返回空串。 */
const char *xz_afe_wake_word(void);

/* 喂 interleaved [mic, ref] 帧：1 = 产出一个结果并填好 out，0 = 还在攒帧，<0 = 出错。 */
int xz_afe_feed(const int16_t *interleaved, size_t frames, xz_afe_result_t *out);

#ifdef __cplusplus
}
#endif
