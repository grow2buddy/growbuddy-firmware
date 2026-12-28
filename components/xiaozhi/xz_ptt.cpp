#include "xz_ptt.h"

#include <math.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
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

/* 唤醒确认音（P0-4）：120ms 两声「叮—叮」，本地合成一次复用。
 * 为什么不用 gb_voice：提示音要立刻响，走提醒队列会排队、还要抢 Music 会话。 */
#define CUE_MS 120
static int16_t *s_cue = nullptr;
static size_t s_cueLen = 0;

static xz_ptt_handlers_t s_handlers = {};
static TaskHandle_t s_task = nullptr;
static bool s_taskInPsram = false;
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
static int64_t s_lastIdleLog = 0;

/* 音频让位（提醒播报要开 Music 会话）：
 * 请求写 s_yieldReq，真正 open/close 在 PTT 任务里做——I2S 句柄不能跨任务并发使用。 */
static volatile int s_yieldReq = 0; /* 1=让出 2=收回 */
static volatile bool s_yielded = false;

/* ---- 连续对话 -------------------------------------------------------------
 * TTS 播完后自动开一个聆听窗口，孩子直接接着说，不用再喊唤醒词。
 * - s_ttsDone：电脑端发了 tts stop，用它区分「放完了」和「暂时没数据」，
 *   短回答不用白等 800ms，长回答末帧也不会被切；
 * - s_windowAt：0 表示没有排队的窗口，非 0 是计划开窗的时刻（播完 +400ms，
 *   给 AEC 一点尾巴时间，否则会把自己的回声录进去）；
 * - s_capWindowMs：这一次采集「多久没人说话就放弃」，唤醒 3 秒、窗口 6 秒；
 * - s_windowRounds：连续轮数上限 3，防止电视声把一轮轮空上行打满。
 */
static volatile bool s_ttsDone = false;
static volatile int64_t s_windowAt = 0;
static int s_capWindowMs = 3000;
static int s_windowRounds = 0;
/* 连续对话要有链路才有意义：离线时点击说话只做本地回放，别开麦干等 6 秒 */
static volatile bool s_continuousOn = false;
/* 电脑端 notify（提醒）播报中：播完不排连续对话窗口 */
static volatile bool s_notify = false;

/* 夜间关麦（P0-5）：1=请求关麦 2=请求开麦，真正的 open/close 与 AFE 重载在 PTT 任务里做 */
static volatile int s_suspendReq = 0;
static volatile bool s_suspended = false;

#define XZ_WINDOW_MS 6000
#define XZ_WINDOW_MAX_ROUNDS 3
#define XZ_WINDOW_DELAY_MS 400

/* 唤醒提示音：880Hz 40ms + 1320Hz 80ms，峰值压到 1/6 量程。
 * 孩子听到「叮叮」就知道可以说话了，不用猜到底喊醒没有。 */
static void build_cue(void)
{
    if (s_cue) return;
    const size_t n = (size_t)GB_XZ_SESSION_RATE * CUE_MS / 1000;
    s_cue = (int16_t *)heap_caps_malloc(n * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_cue) {
        ESP_LOGW(TAG, "no PSRAM for wake cue");
        return;
    }
    const size_t fade = (size_t)GB_XZ_SESSION_RATE / 200;  /* 5ms 淡入淡出，防爆音 */
    for (size_t i = 0; i < n; i++) {
        const float t = (float)i / (float)GB_XZ_SESSION_RATE;
        const float f = (i < n / 3) ? 880.0f : 1320.0f;
        float env = 1.0f;
        if (i < fade) env = (float)i / (float)fade;
        if (i + fade > n) env = (float)(n - i) / (float)fade;
        s_cue[i] = (int16_t)(sinf(2.0f * 3.14159265f * f * t) * 5200.0f * env);
    }
    s_cueLen = n;
}

/* 在 PTT 任务里直接写 I2S：这时候没有别的播放者，也不需要改状态机。
 * 120ms 写完立刻上静音，否则采集会把扬声器底噪一起录进去。 */
static void play_cue(void)
{
    if (!s_cue || s_cueLen == 0) return;
    gb_xz_audio_mute(false);
    if (gb_xz_audio_write(s_cue, s_cueLen, 300) > 0) {
        /* 等 I2S 把最后一块推完，紧接着静音会切掉尾音 */
        vTaskDelay(pdMS_TO_TICKS(CUE_MS + 20));
    }
    gb_xz_audio_mute(true);
}

static void service_yield(void)
{
    if (s_yieldReq == 1 && !s_yielded) {
        s_yieldReq = 0;
        xSemaphoreTake(s_playLock, portMAX_DELAY);
        s_playLen = 0;
        s_playPos = 0;
        s_capLen = 0;
        xSemaphoreGive(s_playLock);
        s_pressReq = false;
        s_autoRun = false;
        gb_xz_audio_mute(true);
        gb_xz_audio_close();
        s_state = XZ_PTT_IDLE;
        s_yielded = true;
        ESP_LOGI(TAG, "audio released for prompt");
    } else if (s_yieldReq == 2 && s_yielded) {
        s_yieldReq = 0;
        if (gb_xz_audio_open(true, true) == ESP_OK) {
            gb_xz_audio_mute(true);
            s_yielded = false;
            ESP_LOGI(TAG, "audio reacquired");
        } else {
            ESP_LOGW(TAG, "audio reacquire failed, retry next round");
        }
    }
}

/* AFE 的加载/释放要动 flash（model 分区 mmap），必须在内部 RAM 栈上做：
 * 任务栈在 PSRAM 时，关 cache 会直接 assert
 * （实测在 xz_ptt 里直接 xz_afe_stop() → esp_cache_freeze assert → 重启）。
 * 所以单开一个 4KB 内部栈的小任务，PTT 任务发请求等它做完。 */
static TaskHandle_t s_afeCtlTask = nullptr;
static volatile int s_afeCtlReq = 0;   /* 1=stop 2=start */
static volatile bool s_afeCtlDone = false;
static volatile bool s_afeCtlOk = false;

static void afe_ctl_task(void *arg)
{
    (void)arg;
    while (!s_stop) {
        if (ulTaskNotifyTake(pdTRUE, portMAX_DELAY) == 0) continue;
        const int req = s_afeCtlReq;
        bool ok = false;
        if (req == 1) {
            xz_afe_stop();
            ok = true;
        } else if (req == 2) {
            ok = (xz_afe_start() == ESP_OK);
        }
        s_afeCtlOk = ok;
        s_afeCtlDone = true;
    }
    s_afeCtlTask = nullptr;
    vTaskDelete(nullptr); /* 内部栈：普通 delete */
}

static bool afe_ctl(int req, uint32_t timeout_ms)
{
    if (!s_afeCtlTask) return false;
    s_afeCtlDone = false;
    s_afeCtlReq = req;
    xTaskNotifyGive(s_afeCtlTask);
    for (uint32_t waited = 0; waited < timeout_ms; waited += 10) {
        if (s_afeCtlDone) return s_afeCtlOk;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGW(TAG, "afe ctl timeout (req=%d)", req);
    return false;
}

/* 夜间关麦：真正关掉 I2S 会话并把 AFE 模型还给系统（PSRAM + 内部 RAM 一起省）。
 * 只发请求、不在这里做，是因为 AFE 重载要几百毫秒，不能卡住按它的线程。 */
static void service_suspend(void)
{
    if (s_suspendReq == 1 && !s_suspended) {
        s_suspendReq = 0;
        xSemaphoreTake(s_playLock, portMAX_DELAY);
        s_playLen = 0;
        s_playPos = 0;
        s_capLen = 0;
        xSemaphoreGive(s_playLock);
        s_pressReq = false;
        s_autoRun = false;
        s_windowAt = 0;
        s_windowRounds = 0;
        s_notify = false;
        s_state = XZ_PTT_IDLE;
        gb_xz_audio_mute(true);
        gb_xz_audio_close();
        if (s_afeOn) {
            if (!afe_ctl(1, 3000)) {
                /* 停不掉就别装成停了（否则唤醒悄悄失效）：把音频开回来，下次再关 */
                ESP_LOGW(TAG, "suspend aborted: afe stop failed");
                if (gb_xz_audio_open(true, true) == ESP_OK) gb_xz_audio_mute(true);
                return;
            }
            s_afeOn = false;
        }
        s_suspended = true;
        ESP_LOGI(TAG, "microphone suspended (night window), wake off");
    } else if (s_suspendReq == 2 && s_suspended) {
        s_suspendReq = 0;
        if (gb_xz_audio_open(true, true) != ESP_OK) {
            ESP_LOGW(TAG, "resume failed: audio busy, retry next round");
            return;
        }
        gb_xz_audio_mute(true);
        if (!s_rx2) {
            s_rx2 = (int16_t *)heap_caps_malloc(CHUNK_SAMPLES * 2 * sizeof(int16_t),
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
        s_afeOn = s_rx2 && afe_ctl(2, 5000);
        if (!s_afeOn && xz_afe_ready()) afe_ctl(1, 3000);
        s_suspended = false;
        ESP_LOGI(TAG, "microphone resumed, wake=%s", s_afeOn ? "on" : "off");
    }
}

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
        /* 聆听中又喊了一次名字：孩子是想重说一遍。别把这声当普通人声录进去，
         * 清空重来、再「叮」一下，电脑端那边也重开这一轮识别。 */
        if (s_pWoke) {
            ESP_LOGI(TAG, "wake hit while listening -> restart capture");
            s_capLen = 0;
            s_speechRun = 0;
            s_silenceRun = 0;
            s_capWindowMs = 3000;
            s_windowRounds = 0;
            play_cue();
            if (s_handlers.on_wake) s_handlers.on_wake();
            return;
        }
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
        const uint32_t capturedMs = (uint32_t)(s_capLen * 1000 / GB_XZ_SESSION_RATE);
        if (s_speechRun >= 400 && s_silenceRun >= 800) {
            ESP_LOGI(TAG, "vad end: speech=%dms silence=%dms", s_speechRun, s_silenceRun);
            /* 有效一句（≥800ms）才算一轮对话；唤醒词尾音切出的碎片不计，
             * 否则电视声能靠碎片把 3 轮上限刷满。 */
            if (capturedMs >= 800) s_windowRounds++;
            s_autoRun = false;
            s_pressReq = false;
            finish_capture();
            return;
        }
        if (s_speechRun < 400 &&
            (s_silenceRun >= 2500 || (s_speechRun == 0 && capturedMs > (uint32_t)s_capWindowMs))) {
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
        service_yield();
        service_suspend();
        if (s_yielded || s_suspended) {
            /* 音频已让给提醒播报 / 夜间关麦：不读麦、不放音，等收回 */
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (s_state == XZ_PTT_IDLE) {
            /* 连续对话窗口：上一轮说完且缓冲放完，300~400ms 后自动开麦 */
            if (s_windowAt && now_ms() >= s_windowAt) {
                s_windowAt = 0;
                s_autoRun = true;
                s_pressReq = true;
                s_capWindowMs = XZ_WINDOW_MS;
                s_speechRun = 0;
                s_silenceRun = 0;
                ESP_LOGI(TAG, "continuous window open (%dms, round %d)", s_capWindowMs,
                         s_windowRounds + 1);
                begin_capture();
                continue;
            }
            if (s_pressReq) {
                begin_capture();
            } else if (s_afeOn) {
                /* 待机只听唤醒词：这一圈顺便读掉麦克风，避免 I2S 缓冲堆着旧数据 */
                afe_pump(100);
                s_idleFrames++;
                if (now_ms() - s_lastIdleLog >= 5000) {
                    s_lastIdleLog = now_ms();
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
                    s_capWindowMs = 3000;
                    s_windowRounds = 0;
                    s_windowAt = 0;
                    s_speechRun = 0;
                    s_silenceRun = 0;
                    /* 先「叮」一声再开麦：孩子知道喊醒了，也顺便给电脑端留出建链时间 */
                    play_cue();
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
                /* 真正的结束条件：服务端已经发了 tts stop，且本地缓冲放空。
                 * 只有「暂时没有新数据」时才用 800ms 兜底（stt 丢了 stop 消息也不会卡住）。 */
                if (!s_ttsDone && (now_ms() - s_lastAppendMs < PLAY_IDLE_MS)) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                    continue;
                }
                gb_xz_audio_mute(true);
                s_ttsDone = false;
                const bool wasNotify = s_notify;
                s_notify = false;
                notify_state(XZ_PTT_IDLE);
                if (wasNotify) {
                    /* 提醒播报：播完就结束，不排连续对话窗口（孩子没在跟它说话） */
                    ESP_LOGI(TAG, "notify drained");
                    continue;
                }
                /* 播完排空 → 排队开一个聆听窗口，孩子可以接着说 */
                if (s_continuousOn && s_windowRounds < XZ_WINDOW_MAX_ROUNDS) {
                    s_windowAt = now_ms() + XZ_WINDOW_DELAY_MS;
                    ESP_LOGI(TAG, "tts drained, window queued in %dms (round %d/%d)",
                             XZ_WINDOW_DELAY_MS, s_windowRounds + 1, XZ_WINDOW_MAX_ROUNDS);
                } else {
                    ESP_LOGI(TAG, "continuous rounds exhausted (%d), wait for wake word",
                             s_windowRounds);
                }
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    ESP_LOGI(TAG, "task exit");
    s_task = nullptr;
    if (s_taskInPsram) {
        vTaskDeleteWithCaps(nullptr);
    } else {
        vTaskDelete(nullptr);
    }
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

    build_cue();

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
    /* AFE 停/启专用任务：栈必须在内部 RAM（要动 flash），4KB 够用 */
    if (!s_afeCtlTask) {
        if (xTaskCreate(afe_ctl_task, "xz_afe_ctl", 4096, nullptr, 4, &s_afeCtlTask) != pdPASS) {
            ESP_LOGW(TAG, "no stack for afe ctl task, night window disabled");
            s_afeCtlTask = nullptr;
        }
    }
    /* 常驻 AFE 之后内部堆只剩 ~14KB、最大连续块 7~8KB，6KB 栈放里面既挤又常常建不出来，
     * 直接把 PTT 任务放 PSRAM；真拿不到再退回内部 RAM。 */
    if (xTaskCreateWithCaps(ptt_task, "xz_ptt", 8192, nullptr, 6, &s_task, MALLOC_CAP_SPIRAM) ==
        pdPASS) {
        s_taskInPsram = true;
    } else if (xTaskCreate(ptt_task, "xz_ptt", 6144, nullptr, 6, &s_task) == pdPASS) {
        s_taskInPsram = false;
    } else {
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
    s_suspendReq = 0;
    s_suspended = false;
    s_notify = false;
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
    /* 夜间关麦时家长主动点了小芽：先开麦，任务起来后自动接着录 */
    if (s_suspended) xz_ptt_suspend(false);
    s_windowAt = 0; /* 手动按了，别再自动开窗 */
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
    s_autoRun = false; /* 不清的话下一轮按下会被当成免按采集，走 VAD 自动收尾 */
    s_windowAt = 0;
    s_ttsDone = false;
    s_windowRounds = 0;
    s_notify = false;
    xSemaphoreTake(s_playLock, portMAX_DELAY);
    s_playLen = 0;
    s_playPos = 0;
    xSemaphoreGive(s_playLock);
    s_state = XZ_PTT_IDLE;
    gb_xz_audio_mute(true);
}

void xz_ptt_tts_done(void)
{
    if (s_state == XZ_PTT_PLAYING) {
        /* 播放中：标记「之后放完就真的结束」，排空判定不再靠 800ms 猜 */
        s_ttsDone = true;
        return;
    }
    /* 空回复（只回了一段文字/一句提示，没有音频）：也开窗让孩子接着说 */
    s_ttsDone = false;
    if (s_notify) return; /* 提醒播报没有音频就直接结束，别开对话窗口 */
    if (s_continuousOn && s_windowRounds < XZ_WINDOW_MAX_ROUNDS) {
        s_windowAt = now_ms() + XZ_WINDOW_DELAY_MS;
    }
}

void xz_ptt_set_continuous(bool on)
{
    s_continuousOn = on;
    if (!on) {
        s_windowAt = 0;
        s_windowRounds = 0;
    }
}

void xz_ptt_suspend(bool on)
{
    if (!s_started) return;
    if (s_suspended == on) {
        s_suspendReq = 0;
        return;
    }
    s_suspendReq = on ? 1 : 2;
}

bool xz_ptt_suspended(void)
{
    return s_suspended;
}

void xz_ptt_notify_start(void)
{
    if (!s_started) return;
    if (s_suspended) {
        /* 夜里关着麦：提醒要响，就得先把音频会话要回来（AFE 顺带恢复，
         * 下一次夜间检查会再关）。最多等 1.5 秒，等不到宁可放弃这次播报。 */
        xz_ptt_suspend(false);
        for (int i = 0; i < 150 && s_suspended; i++) vTaskDelay(pdMS_TO_TICKS(10));
        if (s_suspended) {
            ESP_LOGW(TAG, "notify dropped: audio still suspended");
            return;
        }
    }
    /* 提醒压过对话：正在听就掐掉这一句（不然会把自己的播报录进上行），
     * 正在播回应就丢掉剩余下行；然后清干净状态等下行音频进来。 */
    xz_ptt_abort();
    s_notify = true;
    s_windowAt = 0;
    s_windowRounds = 0;
    ESP_LOGI(TAG, "notify start: take over playback");
}

void xz_ptt_notify_end(void)
{
    if (!s_notify) return;
    ESP_LOGI(TAG, "notify stop from server");
    xz_ptt_tts_done();
}

bool xz_ptt_yield(bool on)
{
    if (!s_started) return false;
    if (s_yielded == on) return true;
    s_yieldReq = on ? 1 : 2;
    /* 任务最坏在 afe_pump/read（200ms）或 write（500ms）里阻塞，给 2 秒足够 */
    for (int i = 0; i < 200; i++) {
        if (s_yielded == on) return true;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

esp_err_t xz_ptt_play(const int16_t *pcm, size_t samples)
{
    if (!s_started || !pcm || samples == 0) return ESP_ERR_INVALID_ARG;
    if (s_yielded || s_suspended) return ESP_ERR_INVALID_STATE; /* 让位/夜间关麦期间不接下行 */
    if (samples > MAX_PLAY_SAMPLES) samples = MAX_PLAY_SAMPLES;
    xSemaphoreTake(s_playLock, portMAX_DELAY);
    memcpy(s_play, pcm, samples * sizeof(int16_t));
    s_playLen = samples;
    s_playPos = 0;
    s_lastAppendMs = now_ms();
    xSemaphoreGive(s_playLock);
    s_windowAt = 0; /* 开始新一轮回应，排队的窗口作废 */
    gb_xz_audio_mute(false);
    notify_state(XZ_PTT_PLAYING);
    return ESP_OK;
}

esp_err_t xz_ptt_play_append(const int16_t *pcm, size_t samples)
{
    if (!s_started || !pcm || samples == 0) return ESP_ERR_INVALID_ARG;
    if (s_yielded) return ESP_ERR_INVALID_STATE; /* 播报让位期间不接下行 */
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
        s_windowAt = 0; /* 开始新一轮回应，排队的窗口作废 */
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
