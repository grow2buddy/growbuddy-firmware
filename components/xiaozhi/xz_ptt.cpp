#include "xz_ptt.h"

#include <math.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "gb_xz_audio.h"
#include "xz_afe.h"

static const char *TAG = "xz_ptt";

/* 一次按住最多录 15 秒：一句话识别上限 60 秒，孩子一句话远到不了 15 秒；
 * 缓冲放 PSRAM（480KB），不占内部 RAM。 */
#define MAX_CAPTURE_SECONDS 15
#define MAX_CAPTURE_SAMPLES ((size_t)GB_XZ_SESSION_RATE * MAX_CAPTURE_SECONDS)
/* 播放缓冲 10 秒，够一段 TTS 回应。 */
#define MAX_PLAY_SECONDS 10
#define MAX_PLAY_SAMPLES ((size_t)GB_XZ_SESSION_RATE * MAX_PLAY_SECONDS)
/* 20ms 一块：够细，也不至于把任务切换压满 */
#define CHUNK_SAMPLES 320

static xz_ptt_handlers_t s_handlers = {};
static TaskHandle_t s_task = nullptr;
static SemaphoreHandle_t s_playLock = nullptr;

static int16_t *s_cap = nullptr;
static size_t s_capLen = 0;
static int16_t *s_play = nullptr;
static size_t s_playLen = 0;
static size_t s_playPos = 0;

static volatile bool s_stop = false;
static volatile bool s_pressReq = false;
static volatile xz_ptt_state_t s_state = XZ_PTT_IDLE;
static volatile bool s_started = false;
static int s_levelTick = 0;
/* 流式播放：电脑端 200ms 一帧陆续下发，最后一次追加后 0.8 秒没新数据就判定说完 */
#define PLAY_IDLE_MS 800
static volatile int64_t s_lastAppendMs = 0;

/* ---- M4：唤醒 / AEC / 抢话 -------------------------------------------------
 * AFE 跑在 PTT 任务里，每圈读「近讲 + 回声参考」两路再喂进去，三种状态共用：
 * - IDLE：只听唤醒词；
 * - LISTENING：把 AEC 后的单声道存进采集缓冲，VAD 判静音 800ms 自动收尾；
 * - PLAYING：播放时仍在听，连续 250ms 有人声就抢话（AEC 保证自己的喇叭声不算人声）。
 */
static bool s_afeOn = false;
static bool s_autoRun = false;      /* 唤醒/抢话进入的采集：说完自动收尾 */
static int16_t *s_rx2 = nullptr;    /* PSRAM，CHUNK_SAMPLES × 2 路 */
static int s_speechRun = 0;
static int s_silenceRun = 0;
static const int16_t *s_pMic = nullptr;
static int s_pMicSamples = 0;
static bool s_pWoke = false;
static bool s_pSpeaking = false;
/* 待机心跳：证明 AFE 真的在跑（每约 5 秒一条），也顺便看出屋里底噪 */
static int s_idlePumps = 0;
static unsigned s_idleFrames = 0;

/* 读一块两路音频并喂给 AFE；结果放进上面的 s_p* 静态变量 */
static void afe_pump(uint32_t timeout_ms)
{
    s_pMic = nullptr;
    s_pMicSamples = 0;
    s_pWoke = false;
    s_pSpeaking = false;
    if (!s_afeOn || !s_rx2) return;
    const int got = gb_xz_audio_read_2ch(s_rx2, CHUNK_SAMPLES, timeout_ms);
    if (got <= 0) return;
    xz_afe_result_t res = {};
    if (xz_afe_feed(s_rx2, (size_t)got, &res) == 1) {
        s_pWoke = res.woke;
        s_pSpeaking = res.speaking;
        s_pMic = res.mic;
        s_pMicSamples = (int)res.mic_samples;
    }
}

static int64_t now_ms(void)
{
    return (int64_t)esp_timer_get_time() / 1000;
}

static xz_ptt_capture_stats_t s_stats = {};

static void notify_state(xz_ptt_state_t state)
{
    s_state = state;
    if (s_handlers.on_state) s_handlers.on_state(state);
}

static void compute_stats(const int16_t *pcm, size_t samples)
{
    int64_t sum = 0;
    int peak = 0;
    for (size_t i = 0; i < samples; i++) {
        const int v = pcm[i];
        sum += (int64_t)v * v;
        const int a = v < 0 ? -v : v;
        if (a > peak) peak = a;
    }
    s_stats.samples = samples;
    s_stats.peak = peak;
    s_stats.rms = samples ? (int)(sqrt((double)(sum / (int64_t)samples)) + 0.5) : 0;
    /* int16 满量程 32767；连续贴顶就是削波，增益要降 */
    s_stats.clipped = peak >= 32700;
}

static void finish_capture(void)
{
    s_state = XZ_PTT_IDLE;
    compute_stats(s_cap, s_capLen);
    ESP_LOGI(TAG, "capture done: %u ms rms=%d peak=%d clipped=%d",
             (unsigned)(s_capLen * 1000 / GB_XZ_SESSION_RATE), s_stats.rms, s_stats.peak,
             (int)s_stats.clipped);
    if (s_handlers.on_capture_done) {
        s_handlers.on_capture_done(s_cap, s_capLen);
    }
    if (s_state == XZ_PTT_IDLE) notify_state(XZ_PTT_IDLE);
}

static void begin_capture(void)
{
    s_capLen = 0;
    s_levelTick = 0;
    s_speechRun = 0;
    s_silenceRun = 0;
    gb_xz_audio_mute(false);
    notify_state(XZ_PTT_LISTENING);
}

/* 播放中有人说话（或又叫了一次唤醒词）：立刻停播、转采集 */
static void barge_in(void)
{
    xSemaphoreTake(s_playLock, portMAX_DELAY);
    s_playLen = 0;
    s_playPos = 0;
    xSemaphoreGive(s_playLock);
    s_state = XZ_PTT_IDLE;
    s_autoRun = true;
    s_pressReq = true;
    s_speechRun = 0;
    s_silenceRun = 0;
    if (s_handlers.on_wake) s_handlers.on_wake();
}

static void capture_chunk(void)
{
    if (s_capLen + CHUNK_SAMPLES > MAX_CAPTURE_SAMPLES) {
        ESP_LOGW(TAG, "capture buffer full");
        s_pressReq = false;
        s_autoRun = false;
        finish_capture();
        return;
    }

    size_t got = 0;
    if (s_afeOn) {
        /* AEC 之后的单声道：播放声被参考通道消掉，上行里只剩孩子的声音 */
        afe_pump(200);
        if (!s_pMic || s_pMicSamples <= 0) return;
        got = (size_t)s_pMicSamples;
        if (s_capLen + got > MAX_CAPTURE_SAMPLES) got = MAX_CAPTURE_SAMPLES - s_capLen;
        memcpy(s_cap + s_capLen, s_pMic, got * sizeof(int16_t));
    } else {
        const int n = gb_xz_audio_read(s_cap + s_capLen, CHUNK_SAMPLES, 200);
        if (n <= 0) return;
        got = (size_t)n;
    }

    /* 每 5 块报一次电平，界面画音量条用 */
    if (++s_levelTick >= 5) {
        s_levelTick = 0;
        int peak = 0;
        for (size_t i = 0; i < got; i++) {
            const int v = s_cap[s_capLen + i];
            const int a = v < 0 ? -v : v;
            if (a > peak) peak = a;
        }
        if (s_handlers.on_level) s_handlers.on_level(peak);
    }
    s_capLen += got;

    /* 免按说话：说起来了就等静音收尾；唤醒后一直没人说话就放弃 */
    if (s_autoRun && s_afeOn) {
        const int frameMs = (int)(got * 1000 / GB_XZ_SESSION_RATE);
        const int stepMs = frameMs > 0 ? frameMs : 32;
        if (s_pSpeaking) {
            s_speechRun += stepMs;
            s_silenceRun = 0;
        } else if (s_speechRun > 0) {
            s_silenceRun += stepMs;
        }
        /* s_speechRun 是「本次采集累计人声」，不是连续人声段——唤醒词尾音也会算进去。
         * 实测只喊「你好小智」时尾音有 288ms，若一见静音就收尾，会切出 1 秒的碎片。
         * 所以：累计人声不到 400ms 就不许收尾，先接着等；等到 2.5 秒还没补上才放弃。 */
        if (s_speechRun >= 400 && s_silenceRun >= 800) {
            ESP_LOGI(TAG, "vad end: speech=%dms silence=%dms", s_speechRun, s_silenceRun);
            s_autoRun = false;
            s_pressReq = false;
            finish_capture();
            return;
        }
        const uint32_t capturedMs = (uint32_t)(s_capLen * 1000 / GB_XZ_SESSION_RATE);
        if (s_speechRun < 400 && (s_silenceRun >= 2500 || (s_speechRun == 0 && capturedMs > 3000))) {
            ESP_LOGI(TAG, "wake without speech (speech=%dms silence=%dms), give up", s_speechRun,
                     s_silenceRun);
            s_autoRun = false;
            s_pressReq = false;
            s_capLen = 0;
            notify_state(XZ_PTT_IDLE);
        }
    }
}

/* 返回 true 表示还有后续数据 */
static bool play_chunk(void)
{
    size_t len = 0;
    size_t pos = 0;
    xSemaphoreTake(s_playLock, portMAX_DELAY);
    len = s_playLen;
    pos = s_playPos;
    xSemaphoreGive(s_playLock);

    if (pos >= len) return false;
    size_t frames = len - pos;
    if (frames > CHUNK_SAMPLES) frames = CHUNK_SAMPLES;
    const int wrote = gb_xz_audio_write(s_play + pos, frames, 500);
    if (wrote <= 0) return false;

    xSemaphoreTake(s_playLock, portMAX_DELAY);
    s_playPos += (size_t)wrote;
    const bool done = s_playPos >= s_playLen;
    xSemaphoreGive(s_playLock);
    return !done;
}

static void ptt_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "task started");
    while (!s_stop) {
        if (s_state == XZ_PTT_IDLE) {
            if (s_pressReq) {
                begin_capture();
            } else if (s_afeOn) {
                /* 待机只听唤醒词：这一圈顺便读掉麦克风，避免 I2S 缓冲堆着旧数据 */
                afe_pump(100);
                s_idleFrames++;
                if (++s_idlePumps >= 50) {
                    s_idlePumps = 0;
                    int peak = 0;
                    for (int i = 0; i < s_pMicSamples; i++) {
                        const int v = s_pMic[i] < 0 ? -s_pMic[i] : s_pMic[i];
                        if (v > peak) peak = v;
                    }
                    ESP_LOGI(TAG, "idle listen: peak=%d frames=%u (说唤醒词试试)", peak, s_idleFrames);
                }
                if (s_pWoke) {
                    ESP_LOGI(TAG, "wake word: %s", xz_afe_wake_word());
                    s_autoRun = true;
                    s_pressReq = true;
                    s_speechRun = 0;
                    s_silenceRun = 0;
                    if (s_handlers.on_wake) s_handlers.on_wake();
                }
            } else {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        } else if (s_state == XZ_PTT_LISTENING) {
            if (!s_pressReq) {
                finish_capture();
                continue;
            }
            capture_chunk();
        } else if (s_state == XZ_PTT_PLAYING) {
            if (s_afeOn) {
                afe_pump(50);
                if (s_pWoke) {
                    ESP_LOGI(TAG, "wake during playback -> barge in");
                    barge_in();
                    continue;
                }
                if (s_pSpeaking) s_speechRun += 32; else s_speechRun = 0;
                if (s_speechRun >= 256) { /* ≈250ms 连续人声 */
                    ESP_LOGI(TAG, "barge in: speech %dms during playback", s_speechRun);
                    barge_in();
                    continue;
                }
            }
            if (!play_chunk()) {
                /* 流式播放：数据按播放速度陆续到达，等一会儿没有新数据才真正结束，
                 * 否则会在第一帧放完的瞬间就停掉，后面的 TTS 全丢 */
                if (now_ms() - s_lastAppendMs < PLAY_IDLE_MS) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                    continue;
                }
                gb_xz_audio_mute(true);
                notify_state(XZ_PTT_IDLE);
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    ESP_LOGI(TAG, "task exit");
    s_task = nullptr;
    vTaskDelete(nullptr);
}

esp_err_t xz_ptt_start(const xz_ptt_handlers_t *handlers)
{
    if (s_started) return ESP_OK;
    if (handlers) s_handlers = *handlers;
    if (!s_cap) {
        s_cap = (int16_t *)heap_caps_malloc(MAX_CAPTURE_SAMPLES * sizeof(int16_t),
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_play) {
        s_play = (int16_t *)heap_caps_malloc(MAX_PLAY_SAMPLES * sizeof(int16_t),
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (!s_cap || !s_play) {
        ESP_LOGE(TAG, "no PSRAM for ptt buffers");
        return ESP_ERR_NO_MEM;
    }
    if (!s_playLock) s_playLock = xSemaphoreCreateMutex();
    if (!s_playLock) return ESP_ERR_NO_MEM;

    esp_err_t ret = gb_xz_audio_open(true, true);
    if (ret != ESP_OK) return ret;
    gb_xz_audio_mute(true);

    /* 唤醒 + AEC：模型加载失败不影响按住说话，只是没有唤醒 */
    s_afeOn = (xz_afe_start() == ESP_OK);
    if (s_afeOn) {
        if (!s_rx2) {
            s_rx2 = (int16_t *)heap_caps_malloc(CHUNK_SAMPLES * 2 * sizeof(int16_t),
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
        if (!s_rx2) {
            ESP_LOGW(TAG, "no PSRAM for 2ch buffer, wake disabled");
            xz_afe_stop();
            s_afeOn = false;
        }
    }
    if (!s_afeOn) ESP_LOGW(TAG, "afe off: 只有按住说话，没有唤醒/抢话");
    else ESP_LOGI(TAG, "afe on: wake=%s", xz_afe_wake_word());

    s_stop = false;
    s_pressReq = false;
    s_state = XZ_PTT_IDLE;
    s_started = true;
    if (xTaskCreate(ptt_task, "xz_ptt", 6144, nullptr, 6, &s_task) != pdPASS) {
        s_started = false;
        gb_xz_audio_close();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void xz_ptt_stop(void)
{
    if (!s_started) return;
    s_started = false;
    s_pressReq = false;
    s_stop = true;
    /* 等任务自己退出再关音频，避免 I2S 句柄被并发使用 */
    for (int i = 0; i < 200 && s_task; i++) vTaskDelay(pdMS_TO_TICKS(10));
    gb_xz_audio_mute(true);
    gb_xz_audio_close();
    if (s_afeOn) {
        xz_afe_stop();
        s_afeOn = false;
    }
    s_state = XZ_PTT_IDLE;
    ESP_LOGI(TAG, "stopped");
}

bool xz_ptt_ready(void)
{
    return s_started;
}

xz_ptt_state_t xz_ptt_state(void)
{
    return s_state;
}

void xz_ptt_press(void)
{
    if (!s_started) return;
    if (s_state == XZ_PTT_PLAYING) {
        /* 播放中按下 = 抢话：先丢掉剩余下行，再开始录 */
        xSemaphoreTake(s_playLock, portMAX_DELAY);
        s_playLen = 0;
        s_playPos = 0;
        xSemaphoreGive(s_playLock);
        s_state = XZ_PTT_IDLE;
    }
    s_pressReq = true;
}

void xz_ptt_release(void)
{
    s_pressReq = false;
}

void xz_ptt_abort(void)
{
    s_pressReq = false;
    xSemaphoreTake(s_playLock, portMAX_DELAY);
    s_playLen = 0;
    s_playPos = 0;
    xSemaphoreGive(s_playLock);
    s_state = XZ_PTT_IDLE;
    gb_xz_audio_mute(true);
}

esp_err_t xz_ptt_play(const int16_t *pcm, size_t samples)
{
    if (!s_started || !pcm || samples == 0) return ESP_ERR_INVALID_ARG;
    if (samples > MAX_PLAY_SAMPLES) samples = MAX_PLAY_SAMPLES;
    xSemaphoreTake(s_playLock, portMAX_DELAY);
    memcpy(s_play, pcm, samples * sizeof(int16_t));
    s_playLen = samples;
    s_playPos = 0;
    s_lastAppendMs = now_ms();
    xSemaphoreGive(s_playLock);
    gb_xz_audio_mute(false);
    notify_state(XZ_PTT_PLAYING);
    return ESP_OK;
}

esp_err_t xz_ptt_play_append(const int16_t *pcm, size_t samples)
{
    if (!s_started || !pcm || samples == 0) return ESP_ERR_INVALID_ARG;
    const bool starting = (s_state != XZ_PTT_PLAYING);
    xSemaphoreTake(s_playLock, portMAX_DELAY);
    if (starting) {
        /* 新一轮回应：从头写 */
        s_playLen = 0;
        s_playPos = 0;
    }
    if (s_playPos > 0 && s_playPos >= s_playLen) {
        /* 上一段已放完，回收缓冲，避免越写越靠后 */
        s_playLen = 0;
        s_playPos = 0;
    }
    if (s_playLen + samples > MAX_PLAY_SAMPLES) {
        /* 缓冲满：宁可丢掉最旧的半段，也别把新音频挤没（电脑端按实时速度发，正常不会满） */
        ESP_LOGW(TAG, "play buffer full, dropping %u samples", (unsigned)s_playLen);
        s_playLen = 0;
        s_playPos = 0;
    }
    memcpy(s_play + s_playLen, pcm, samples * sizeof(int16_t));
    s_playLen += samples;
    s_lastAppendMs = now_ms();
    xSemaphoreGive(s_playLock);
    if (starting) {
        gb_xz_audio_mute(false);
        notify_state(XZ_PTT_PLAYING);
    }
    return ESP_OK;
}

bool xz_ptt_wait_idle(uint32_t timeout_ms)
{
    const uint32_t step = 20;
    for (uint32_t waited = 0; waited < timeout_ms; waited += step) {
        if (s_state == XZ_PTT_IDLE) return true;
        vTaskDelay(pdMS_TO_TICKS(step));
    }
    return s_state == XZ_PTT_IDLE;
}

void xz_ptt_get_stats(xz_ptt_capture_stats_t *out)
{
    if (!out) return;
    *out = s_stats;
}
