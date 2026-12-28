#include "gb_voice.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gb_model.h"

static const char *TAG = "gb_voice";

typedef struct {
    const int16_t *pcm;
    uint8_t *owned;
    size_t bytes;
} voice_job_t;

#define VOICE_QUEUE 4
static voice_job_t s_queue[VOICE_QUEUE];
static int s_head = 0;
static int s_tail = 0;
static int s_count = 0;
static SemaphoreHandle_t s_lock = nullptr;
static TaskHandle_t s_task = nullptr;
static volatile bool s_stop = false;
/* 语音会话让位钩子（由 xiaozhi 的常驻服务注册，见 gb_voice_set_audio_yield） */
static bool (*s_yield)(bool yield) = nullptr;
/* 提醒语音走电脑端合成（P1）：链路在线时由 xiaozhi 注册 */
static bool (*s_remoteSpeak)(const char *text) = nullptr;

void gb_voice_set_audio_yield(bool (*fn)(bool yield))
{
    s_yield = fn;
}

void gb_voice_set_remote_speak(bool (*fn)(const char *text))
{
    s_remoteSpeak = fn;
}

bool gb_voice_remote_speak(const char *text)
{
    if (!s_remoteSpeak || !text || !text[0]) return false;
    return s_remoteSpeak(text);
}

static void job_free(voice_job_t *job)
{
    if (!job) return;
    if (job->owned) free(job->owned);
    memset(job, 0, sizeof(*job));
}

static bool enqueue(const int16_t *pcm, uint8_t *owned, size_t bytes)
{
    if (!pcm || bytes == 0) {
        if (owned) free(owned);
        return false;
    }
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_count >= VOICE_QUEUE) {
        job_free(&s_queue[s_tail]);
        s_tail = (s_tail + 1) % VOICE_QUEUE;
        s_count--;
    }
    s_queue[s_head].pcm = pcm;
    s_queue[s_head].owned = owned;
    s_queue[s_head].bytes = bytes;
    s_head = (s_head + 1) % VOICE_QUEUE;
    s_count++;
    xSemaphoreGive(s_lock);
    if (s_task) xTaskNotifyGive(s_task);
    return true;
}

static bool pop(voice_job_t *out)
{
    if (!s_lock) return false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool ok = s_count > 0;
    if (ok) {
        *out = s_queue[s_tail];
        memset(&s_queue[s_tail], 0, sizeof(voice_job_t));
        s_tail = (s_tail + 1) % VOICE_QUEUE;
        s_count--;
    }
    xSemaphoreGive(s_lock);
    return ok;
}

static void clear_queue(void)
{
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    while (s_count > 0) {
        job_free(&s_queue[s_tail]);
        s_tail = (s_tail + 1) % VOICE_QUEUE;
        s_count--;
    }
    s_head = s_tail = 0;
    xSemaphoreGive(s_lock);
}

static void play_pcm(const int16_t *pcm, size_t bytes)
{
    if (!pcm || bytes == 0) return;
    int volume = bsp_audio_volume_get();
    if (volume <= 0) return;

    bool borrowed = false;
    if (bsp_audio_playback_open() != ESP_OK) {
        /* 小芽语音常驻占着 XIAOZHI 会话：请它让出 I2S，播完立刻还回去。
         * P1 把提醒改成电脑端 notify 下发后，这条只剩离线兜底。 */
        if (!s_yield || !s_yield(true)) {
            ESP_LOGW(TAG, "playback_open failed (audio busy, no yield): %u bytes skipped",
                     (unsigned)bytes);
            return;
        }
        borrowed = true;
        if (bsp_audio_playback_open() != ESP_OK) {
            ESP_LOGW(TAG, "playback_open failed after yield");
            s_yield(false);
            return;
        }
    }
    bsp_audio_playback_mute(false);
    const uint8_t *ptr = (const uint8_t *)pcm;
    size_t left = bytes;
    esp_err_t ret = ESP_OK;
    while (left > 0 && !s_stop) {
        size_t chunk = left > 4096 ? 4096 : left;
        ret = bsp_audio_playback_write((void *)ptr, chunk);
        if (ret != ESP_OK) break;
        ptr += chunk;
        left -= chunk;
    }
    bsp_audio_playback_drain();
    bsp_audio_playback_mute(true);
    bsp_audio_playback_close();
    /* 先让 Music 侧彻底放下麦克风/I2S，再把会话还回去，否则 xz 重新 open 时会撞上 */
    vTaskDelay(pdMS_TO_TICKS(80));
    if (borrowed) s_yield(false);
}

static void beep_now(void)
{
    const int RATE = 24000;
    const int MS = 180;
    const float AMP = 4200.0f;
    const int samples = RATE * MS / 1000;
    int16_t *pcm = (int16_t *)malloc(samples * sizeof(int16_t));
    if (!pcm) return;
    for (int i = 0; i < samples; i++) {
        float fade = 1.0f;
        if (i < 240) fade = i / 240.0f;
        if (i > samples - 480) fade = (samples - i) / 480.0f;
        pcm[i] = (int16_t)(sinf(2.0f * 3.1415926f * 880.0f * i / RATE) * AMP * fade);
    }
    play_pcm(pcm, samples * sizeof(int16_t));
    free(pcm);
}

static void voice_task(void *arg)
{
    (void)arg;
    voice_job_t job;
    while (true) {
        if (!pop(&job)) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (s_stop) {
            job_free(&job);
            s_stop = false;
            continue;
        }
        play_pcm(job.pcm, job.bytes);
        job_free(&job);
    }
}

void gb_voice_start(void)
{
    if (s_lock) return;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return;
    xTaskCreate(voice_task, "gb_voice", 4096, nullptr, 5, &s_task);
}

void gb_voice_play_clip(gb_clip_id_t clip)
{
    const gb_clip_t *item = gb_voice_clip(clip);
    if (!item || !item->pcm || item->samples == 0) return;
    enqueue(item->pcm, nullptr, (size_t)item->samples * sizeof(int16_t));
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint16_t le16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

bool gb_voice_play_wav(uint8_t *wav, size_t length)
{
    if (!wav || length < 44 || memcmp(wav, "RIFF", 4) || memcmp(wav + 8, "WAVE", 4)) {
        free(wav);
        gb_voice_beep();
        return false;
    }
    uint16_t channels = 0;
    uint32_t rate = 0;
    uint16_t bits = 0;
    size_t offset = 12;
    const uint8_t *pcm = nullptr;
    uint32_t pcmBytes = 0;
    while (offset + 8 <= length) {
        uint32_t size = le32(wav + offset + 4);
        const uint8_t *body = wav + offset + 8;
        if (offset + 8 + size > length) break;
        if (!memcmp(wav + offset, "fmt ", 4) && size >= 16) {
            channels = le16(body + 2);
            rate = le32(body + 4);
            bits = le16(body + 14);
        } else if (!memcmp(wav + offset, "data", 4)) {
            pcm = body;
            pcmBytes = size;
            break;
        }
        offset += 8 + size + (size & 1);
    }
    if (!pcm || pcmBytes == 0 || channels != 1 || rate != 24000 || bits != 16) {
        ESP_LOGW(TAG, "unsupported wav ch=%u rate=%lu bits=%u bytes=%lu", channels,
                 (unsigned long)rate, bits, (unsigned long)pcmBytes);
        free(wav);
        gb_voice_beep();
        return false;
    }
    // 让 data 指针和 wav 基址保持在同一个 free 块里
    enqueue((const int16_t *)pcm, wav, pcmBytes);
    return true;
}

void gb_voice_beep(void)
{
    beep_now();
}

void gb_voice_stop(void)
{
    s_stop = true;
    clear_queue();
    bsp_audio_playback_mute(true);
}