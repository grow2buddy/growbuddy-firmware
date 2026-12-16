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

#ifdef __cplusplus
}
#endif