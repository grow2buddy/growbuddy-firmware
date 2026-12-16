#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 小芽语音音频适配层：把 BSP 的 voice 会话（ES7210 TDM 4 通道输入 +
 * ES8311 stereo 输出）收敛成「16k 单声道」这一条窄接口。
 *
 * 采样率为什么固定 16k：
 * - 腾讯云一句话识别 / 实时识别的输入就是 16k/16bit/单声道，上行零重采样；
 * - BSP 的 voice 会话是单 I2S，采集与播放共用同一个采样率，
 *   所以下行也走 16k；TTS 的 24k 音频由电脑端重采样后再发（Node 侧几乎零成本）。
 *
 * 调用约定：
 * - 本层内部负责 BSP_AUDIO_OWNER_XIAOZHI 会话的 acquire/release，与 Music / Mic Test 三选一互斥。
 * - 采集线程只调 read，播放线程只调 write；两者都阻塞到 I2S 完成。
 * - close 前必须先停掉采集/播放线程，避免 I2S 句柄被并发使用。 */

#define GB_XZ_SESSION_RATE 16000
/* ES7210 TDM 槽位顺序：MIC1 / MIC3(回声参考) / MIC2 / MIC4(未用)。 */
#define GB_XZ_TDM_CHANNELS 4
/* 采集目标通道在 TDM 帧里的下标（MIC1）。AEC 在 M4 用 MIC3 做参考。 */
#define GB_XZ_TDM_MIC_SLOT 0
/* 回声参考通道下标（MIC3），AEC 用 */
#define GB_XZ_TDM_REF_SLOT 1

/* 打开音频会话；capture/playback 至少一个为 true。 */
esp_err_t gb_xz_audio_open(bool capture, bool playback);
esp_err_t gb_xz_audio_close(void);
bool gb_xz_audio_is_open(void);
bool gb_xz_audio_capture_ready(void);
bool gb_xz_audio_playback_ready(void);

/* 读单声道 16k PCM，返回实际样本数；<0 表示失败。 */
int gb_xz_audio_read(int16_t *dst, size_t samples, uint32_t timeout_ms);
/* 读「近讲 + 回声参考」两路 16k PCM（交错写入 dst[2i]=MIC1、dst[2i+1]=MIC3），
 * 返回实际帧数；<0 表示失败。AEC 需要参考通道，单靠 MIC1 消不掉自己的喇叭声。 */
int gb_xz_audio_read_2ch(int16_t *dst, size_t frames, uint32_t timeout_ms);
/* 写单声道 16k PCM（内部复制成 stereo 写入），返回实际样本数；<0 表示失败。 */
int gb_xz_audio_write(const int16_t *src, size_t samples, uint32_t timeout_ms);
/* 静音/取消静音下行（打断播放用，M4 全双工抢话）。 */
esp_err_t gb_xz_audio_mute(bool mute);

/* 麦克风回环自测：采集 duration_ms 后立刻本地回放，验证 ES7210/ES8311 通道、增益与
 * TDM 时序。返回实际回放的毫秒数；<0 表示失败。台架用，需要在未被占用时调用。 */
int gb_xz_audio_loopback(uint32_t duration_ms);

/* 最近一次回环的统计（台架看串口用）。 */
typedef struct {
    int capture_rms;   /* 采集段均方根，判断有没有声音 */
    int capture_peak;  /* 采集段峰值，判断是否削波 */
    int frames_read;   /* 实际采到的帧数 */
    int frames_written;/* 实际回放的帧数 */
} gb_xz_audio_stats_t;
void gb_xz_audio_get_stats(gb_xz_audio_stats_t *out);

/* 开机自测：起临时任务，delay_ms 后采 duration_ms 并立刻本地回放，
 * 串口打印 rms/peak/削波。只在 CONFIG_XIAOZHI_LOOPBACK_SELFTEST 打开时由 main 调用，
 * 不需要进 App、不需要触摸，专门给没人守着的台架用。 */
void gb_xz_audio_boot_selftest(uint32_t delay_ms, uint32_t duration_ms);

#ifdef __cplusplus
}
#endif
