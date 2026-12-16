#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GB_CLIP_NONE = 0,
    GB_CLIP_HOMEWORK,
    GB_CLIP_READ,
    GB_CLIP_OUT,
    GB_CLIP_BREAK,
    GB_CLIP_WATER,
    GB_CLIP_SLEEP,
    GB_CLIP_TIMEUP,
} gb_clip_id_t;

typedef struct {
    const int16_t *pcm;
    unsigned samples;
} gb_clip_t;

const gb_clip_t *gb_voice_clip(gb_clip_id_t id);
unsigned gb_voice_pack_bytes_total(void);

extern const int16_t gb_clip_homework[];
extern const unsigned gb_clip_homework_samples;
extern const int16_t gb_clip_read[];
extern const unsigned gb_clip_read_samples;
extern const int16_t gb_clip_out[];
extern const unsigned gb_clip_out_samples;
extern const int16_t gb_clip_break[];
extern const unsigned gb_clip_break_samples;
extern const int16_t gb_clip_water[];
extern const unsigned gb_clip_water_samples;
extern const int16_t gb_clip_sleep[];
extern const unsigned gb_clip_sleep_samples;
extern const int16_t gb_clip_timeup[];
extern const unsigned gb_clip_timeup_samples;

#ifdef __cplusplus
}
#endif