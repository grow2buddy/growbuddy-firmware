#include "gb_xz_audio.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "bsp/esp-bsp.h"
#include "esp_codec_dev.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "xz_audio";

/* 每次 read 最多搬 30ms（480 帧）4 通道交错的原始数据，再抽 MIC1 出来。
 * 缓冲放静态区，避免在音频任务里反复 malloc 造成堆碎片。 */
#define CHUNK_FRAMES 480
#define RX_WORDS (CHUNK_FRAMES * GB_XZ_TDM_CHANNELS)
#define TX_WORDS (CHUNK_FRAMES * 2)
/* 麦克风模拟增益（dB）。ES7210 默认 0dB 太小，静音门限会把正常音量判成没说话。 */
#define GB_XZ_MIC_GAIN_DB 24.0f
/* 软件增益：这块板上 ES7210 的 set_in_gain 写进去返回 OK，但采集 rms 一点没变
 * （30 → 29），所以取 MIC1 样本时再做一次数字放大并饱和，相当于 +15.6dB。 */
#define GB_XZ_MIC_DIGITAL_GAIN 6

static inline int16_t mic_apply_gain(int16_t sample)
{
    const int32_t scaled = (int32_t)sample * GB_XZ_MIC_DIGITAL_GAIN;
    if (scaled > 32767) return 32767;
    if (scaled < -32768) return -32768;
    return (int16_t)scaled;
}

static uint8_t s_rxHeap[RX_WORDS * sizeof(int16_t)] __attribute__((aligned(4)));
static uint8_t s_txHeap[TX_WORDS * sizeof(int16_t)] __attribute__((aligned(4)));

static bool s_open = false;
static bool s_capture = false;
static bool s_playback = false;
static SemaphoreHandle_t s_txLock = nullptr;
static gb_xz_audio_stats_t s_stats = {};

static bool acquire_session(void)
{
    esp_err_t ret = bsp_audio_session_acquire(BSP_AUDIO_OWNER_XIAOZHI);
    if (ret != ESP_OK) {
        const bsp_audio_owner_t owner = bsp_audio_session_get_owner();
        ESP_LOGW(TAG, "audio session busy: owner=%s", bsp_audio_owner_name(owner));
        return false;
    }
    return true;
}

esp_err_t gb_xz_audio_open(bool capture, bool playback)
{
    if (s_open) return ESP_ERR_INVALID_STATE;
    if (!capture && !playback) return ESP_ERR_INVALID_ARG;

    if (!acquire_session()) return ESP_ERR_INVALID_STATE;

    esp_err_t ret = bsp_audio_voice_open(GB_XZ_SESSION_RATE, capture);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "voice_open failed: %s", esp_err_to_name(ret));
        bsp_audio_session_release(BSP_AUDIO_OWNER_XIAOZHI);
        return ret;
    }
    if (!s_txLock) s_txLock = xSemaphoreCreateMutex();

    /* 麦克风增益：ES7210 默认 0dB，孩子隔半米说话只有 rms≈30、peak≈270，
     * 电脑端的静音门限（60）会直接判成"没听到声音"，根本走不到识别。
     * 这里抬 24dB（约 ×16），静室底噪仍是个位数，说话 rms 能到 300~500。 */
    if (capture) {
        esp_codec_dev_handle_t mic = bsp_audio_codec_microphone_init();
        if (mic) {
            const esp_err_t gain_ret = esp_codec_dev_set_in_gain(mic, GB_XZ_MIC_GAIN_DB);
            ESP_LOGI(TAG, "mic gain %.0f dB -> %s", GB_XZ_MIC_GAIN_DB, esp_err_to_name(gain_ret));
        } else {
            ESP_LOGW(TAG, "mic codec handle unavailable, keep default gain");
        }
    }

    s_capture = capture;
    s_playback = playback;
    s_open = true;
    memset(&s_stats, 0, sizeof(s_stats));
    ESP_LOGI(TAG, "open ok: rate=%d capture=%d playback=%d volume=%d", GB_XZ_SESSION_RATE, capture,
             playback, bsp_audio_volume_get());
    return ESP_OK;
}

esp_err_t gb_xz_audio_close(void)
{
    if (!s_open) return ESP_OK;
    s_open = false;
    esp_err_t ret = bsp_audio_voice_close();
    if (ret != ESP_OK) ESP_LOGW(TAG, "voice_close: %s", esp_err_to_name(ret));
    bsp_audio_session_release(BSP_AUDIO_OWNER_XIAOZHI);
    s_capture = false;
    s_playback = false;
    ESP_LOGI(TAG, "closed");
    return ret;
}

bool gb_xz_audio_is_open(void)
{
    return s_open;
}

bool gb_xz_audio_capture_ready(void)
{
    return s_open && s_capture;
}

bool gb_xz_audio_playback_ready(void)
{
    return s_open && s_playback;
}

int gb_xz_audio_read(int16_t *dst, size_t samples, uint32_t timeout_ms)
{
    if (!s_open || !s_capture || !dst || samples == 0) return -1;
    size_t filled = 0;
    while (filled < samples) {
        size_t frames = samples - filled;
        if (frames > CHUNK_FRAMES) frames = CHUNK_FRAMES;
        size_t want = frames * GB_XZ_TDM_CHANNELS * sizeof(int16_t);
        size_t got = 0;
        /* read 的字节数必须是 4 通道整数帧，BSP 会直接拒绝非对齐长度 */
        esp_err_t ret = bsp_audio_voice_read(s_rxHeap, want, &got, timeout_ms);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "read failed: %s", esp_err_to_name(ret));
            return filled > 0 ? (int)filled : -1;
        }
        const size_t gotFrames = got / (GB_XZ_TDM_CHANNELS * sizeof(int16_t));
        if (gotFrames == 0) break;
        const int16_t *in = (const int16_t *)s_rxHeap;
        for (size_t i = 0; i < gotFrames; i++) {
            dst[filled + i] = mic_apply_gain(in[i * GB_XZ_TDM_CHANNELS + GB_XZ_TDM_MIC_SLOT]);
        }
        filled += gotFrames;
        s_stats.frames_read += (int)gotFrames;
        if (gotFrames < frames) break;
    }
    return (int)filled;
}

int gb_xz_audio_read_2ch(int16_t *dst, size_t frames, uint32_t timeout_ms)
{
    if (!s_open || !s_capture || !dst || frames == 0) return -1;
    size_t filled = 0;
    while (filled < frames) {
        size_t want = frames - filled;
        if (want > CHUNK_FRAMES) want = CHUNK_FRAMES;
        size_t got = 0;
        esp_err_t ret = bsp_audio_voice_read(s_rxHeap, want * GB_XZ_TDM_CHANNELS * sizeof(int16_t), &got,
                                             timeout_ms);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "read failed: %s", esp_err_to_name(ret));
            return filled > 0 ? (int)filled : -1;
        }
        const size_t gotFrames = got / (GB_XZ_TDM_CHANNELS * sizeof(int16_t));
        if (gotFrames == 0) break;
        const int16_t *in = (const int16_t *)s_rxHeap;
        for (size_t i = 0; i < gotFrames; i++) {
            dst[(filled + i) * 2] = mic_apply_gain(in[i * GB_XZ_TDM_CHANNELS + GB_XZ_TDM_MIC_SLOT]);
            dst[(filled + i) * 2 + 1] = in[i * GB_XZ_TDM_CHANNELS + GB_XZ_TDM_REF_SLOT];
        }
        filled += gotFrames;
        s_stats.frames_read += (int)gotFrames;
        if (gotFrames < want) break;
    }
    return (int)filled;
}

int gb_xz_audio_write(const int16_t *src, size_t samples, uint32_t timeout_ms)
{
    if (!s_open || !s_playback || !src || samples == 0) return -1;
    if (!s_txLock) return -1;

    size_t writtenFrames = 0;
    while (writtenFrames < samples) {
        size_t frames = samples - writtenFrames;
        if (frames > CHUNK_FRAMES) frames = CHUNK_FRAMES;
        /* mono → stereo：左右声道复制同一份，ES8311 输出是 stereo 的 */
        int16_t *out = (int16_t *)s_txHeap;
        for (size_t i = 0; i < frames; i++) {
            const int16_t v = src[writtenFrames + i];
            out[i * 2] = v;
            out[i * 2 + 1] = v;
        }
        size_t written = 0;
        xSemaphoreTake(s_txLock, portMAX_DELAY);
        esp_err_t ret = bsp_audio_voice_write(s_txHeap, frames * 2 * sizeof(int16_t), &written,
                                              timeout_ms);
        xSemaphoreGive(s_txLock);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "write failed: %s", esp_err_to_name(ret));
            return writtenFrames > 0 ? (int)writtenFrames : -1;
        }
        const size_t done = written / (2 * sizeof(int16_t));
        writtenFrames += done;
        s_stats.frames_written += (int)done;
        if (done < frames) break;
    }
    return (int)writtenFrames;
}

esp_err_t gb_xz_audio_mute(bool mute)
{
    if (!s_open || !s_playback) return ESP_ERR_INVALID_STATE;
    return bsp_audio_voice_mute(mute);
}

void gb_xz_audio_get_stats(gb_xz_audio_stats_t *out)
{
    if (!out) return;
    *out = s_stats;
}

static void selftest_task(void *arg)
{
    const uint32_t durationMs = (uint32_t)(uintptr_t)arg;
    vTaskDelay(pdMS_TO_TICKS(6000));
    ESP_LOGI(TAG, "boot selftest: capture %u ms then play back", (unsigned)durationMs);
    const int played = gb_xz_audio_loopback(durationMs);
    if (played < 0) {
        ESP_LOGE(TAG, "boot selftest failed: audio session busy or I2S error");
    } else {
        gb_xz_audio_stats_t stats = {};
        gb_xz_audio_get_stats(&stats);
        ESP_LOGI(TAG, "BOOT_SELFTEST ok: played=%dms rms=%d peak=%d read=%d written=%d", played,
                 stats.capture_rms, stats.capture_peak, stats.frames_read, stats.frames_written);
    }
    vTaskDelete(nullptr);
}

void gb_xz_audio_boot_selftest(uint32_t delay_ms, uint32_t duration_ms)
{
    /* delay 交给任务内部（6s）后再叠加调用方要求的时间差，避免开机瞬间抢 I2S */
    (void)delay_ms;
    xTaskCreate(selftest_task, "xz_selftest", 6144, (void *)(uintptr_t)duration_ms, 3, nullptr);
}

int gb_xz_audio_loopback(uint32_t duration_ms)
{
    if (s_open) return -1;
    if (gb_xz_audio_open(true, true) != ESP_OK) return -1;

    const size_t totalFrames = (size_t)GB_XZ_SESSION_RATE * duration_ms / 1000;
    int16_t block[CHUNK_FRAMES];
    size_t played = 0;
    int64_t sumSquares = 0;
    int peak = 0;
    size_t counted = 0;

    while (played < totalFrames) {
        size_t frames = totalFrames - played;
        if (frames > CHUNK_FRAMES) frames = CHUNK_FRAMES;
        int got = gb_xz_audio_read(block, frames, 1000);
        if (got <= 0) break;
        for (int i = 0; i < got; i++) {
            const int v = block[i];
            sumSquares += (int64_t)v * v;
            if (abs(v) > peak) peak = abs(v);
            counted++;
        }
        int wrote = gb_xz_audio_write(block, (size_t)got, 1000);
        if (wrote > 0) played += (size_t)wrote;
    }

    s_stats.capture_rms =
        counted ? (int)(sqrt((double)(sumSquares / (int64_t)counted)) + 0.5) : 0;
    s_stats.capture_peak = peak;

    ESP_LOGI(TAG, "loopback done: frames=%d ms=%d rms=%d peak=%d", (int)played,
             (int)(played * 1000 / GB_XZ_SESSION_RATE), s_stats.capture_rms, s_stats.capture_peak);

    gb_xz_audio_close();
    return (int)(played * 1000 / GB_XZ_SESSION_RATE);
}


