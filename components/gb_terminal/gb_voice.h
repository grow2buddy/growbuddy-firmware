#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "gb_voice_clips.h"

#ifdef __cplusplus
extern "C" {
#endif

void gb_voice_start(void);
void gb_voice_play_clip(gb_clip_id_t clip);
/** 接管 wav 缓冲区；播放完或丢弃时 free。格式必须是 PCM16/24k/mono。 */
bool gb_voice_play_wav(uint8_t *wav, size_t length);
void gb_voice_beep(void);
void gb_voice_stop(void);
/**
 * 让出音频会话的回调：小芽语音常驻占着 XIAOZHI 时，播报开不了 Music 会话，
 * 这里先请它释放 I2S，播完再收回。fn(true)=让出，fn(false)=收回；
 * 返回 false 表示没让成，调用方放弃这次播报。
 */
void gb_voice_set_audio_yield(bool (*fn)(bool yield));

/**
 * 提醒语音改由电脑端合成（P1）：小芽语音链路在线时，提醒不再自己 POST /voice
 * 拿 WAV 回来抢 Music 会话，而是请电脑端合成后经 notify 下发，走同一条语音链路。
 * fn 返回 true = 已经交给电脑端，本次不必再走 HTTP。
 */
void gb_voice_set_remote_speak(bool (*fn)(const char *text));
bool gb_voice_remote_speak(const char *text);

#ifdef __cplusplus
}
#endif