#include "xz_proto.h"

#include <stdio.h>
#include <string.h>

#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "xz_ws.h"

static const char *TAG = "xz_proto";

/* 与电脑端 protocol.ts 保持一致：16k、16bit、单声道，单帧 200ms 上限 */
#define XZ_RATE 16000
#define XZ_FRAME_SAMPLES 3200
#define XZ_PROTO_VERSION 1
#define XZ_PING_EVERY_MS 20000

static xz_proto_handlers_t s_handlers = {};
static volatile bool s_connected = false;
static volatile bool s_ready = false;
static char s_deviceId[32] = {};
static char s_fw[16] = {};
static int64_t s_lastPing = 0;

static const char *strOf(const cJSON *item)
{
    return cJSON_IsString(item) && item->valuestring ? item->valuestring : "";
}

static void handle_server_text(const char *text, size_t len)
{
    (void)len;
    cJSON *root = cJSON_Parse(text);
    if (!root) {
        ESP_LOGW(TAG, "bad json: %.48s", text);
        return;
    }
    const char *type = strOf(cJSON_GetObjectItemCaseSensitive(root, "type"));
    if (!strcmp(type, "ready")) {
        s_ready = true;
        ESP_LOGI(TAG, "session ready");
        if (s_handlers.on_ready) s_handlers.on_ready();
    } else if (!strcmp(type, "state")) {
        const char *state = strOf(cJSON_GetObjectItemCaseSensitive(root, "state"));
        if (s_handlers.on_state) s_handlers.on_state(state);
    } else if (!strcmp(type, "stt")) {
        const char *value = strOf(cJSON_GetObjectItemCaseSensitive(root, "text"));
        ESP_LOGI(TAG, "stt: %s", value);
        if (s_handlers.on_stt) s_handlers.on_stt(value);
    } else if (!strcmp(type, "reply")) {
        const char *value = strOf(cJSON_GetObjectItemCaseSensitive(root, "text"));
        const char *emotion = strOf(cJSON_GetObjectItemCaseSensitive(root, "emotion"));
        ESP_LOGI(TAG, "reply: %s", value);
        if (s_handlers.on_reply) s_handlers.on_reply(value, emotion);
    } else if (!strcmp(type, "tts")) {
        const char *state = strOf(cJSON_GetObjectItemCaseSensitive(root, "state"));
        if (!strcmp(state, "start")) {
            if (s_handlers.on_tts_start) s_handlers.on_tts_start();
        } else if (s_handlers.on_tts_end) {
            s_handlers.on_tts_end();
        }
    } else if (!strcmp(type, "notify")) {
        /* 电脑端主动播报：提醒到点由电脑端合成，音频跟在后面的二进制帧里 */
        const char *state = strOf(cJSON_GetObjectItemCaseSensitive(root, "state"));
        if (!strcmp(state, "start")) {
            const char *value = strOf(cJSON_GetObjectItemCaseSensitive(root, "text"));
            ESP_LOGI(TAG, "notify: %s", value);
            if (s_handlers.on_notify_start) s_handlers.on_notify_start(value);
        } else if (s_handlers.on_notify_end) {
            s_handlers.on_notify_end();
        }
    } else if (!strcmp(type, "error")) {
        const char *code = strOf(cJSON_GetObjectItemCaseSensitive(root, "code"));
        const char *message = strOf(cJSON_GetObjectItemCaseSensitive(root, "message"));
        ESP_LOGW(TAG, "server error %s: %s", code, message);
        if (s_handlers.on_error) s_handlers.on_error(code, message);
    }
    /* pong 不用处理：发 ping 只是为了让 NAT/AP 不把空闲连接掐掉 */
    cJSON_Delete(root);
}

static void handle_server_binary(const uint8_t *data, size_t len)
{
    if (!s_handlers.on_audio || len < 2) return;
    /* PCM16：奇数尾字节丢掉，宁可少一个样本也别让播放线程读到错位数据 */
    s_handlers.on_audio((const int16_t *)data, len / 2);
}

static void on_ws_link(bool connected)
{
    s_connected = connected;
    if (!connected) s_ready = false;
    ESP_LOGI(TAG, "link %s", connected ? "up" : "down");
    if (s_handlers.on_link) s_handlers.on_link(connected);
    if (!connected) return;

    char hello[192];
    snprintf(hello, sizeof(hello),
             "{\"type\":\"hello\",\"version\":%d,\"deviceId\":\"%s\",\"fw\":\"%s\","
             "\"caps\":[\"ptt\",\"pcm16\"]}",
             XZ_PROTO_VERSION, s_deviceId, s_fw);
    if (xz_ws_send_text(hello) < 0) ESP_LOGW(TAG, "hello send failed");
}

esp_err_t xz_proto_start(const char *host, uint16_t port, const char *token, const char *device_id,
                         const char *fw_version, const xz_proto_handlers_t *handlers)
{
    if (!host || !host[0]) return ESP_ERR_INVALID_ARG;
    if (handlers) s_handlers = *handlers;
    snprintf(s_deviceId, sizeof(s_deviceId), "%s", device_id ? device_id : "unknown");
    snprintf(s_fw, sizeof(s_fw), "%s", fw_version ? fw_version : "");

    char path[192];
    if (token && token[0]) {
        snprintf(path, sizeof(path), "/?token=%s", token);
    } else {
        snprintf(path, sizeof(path), "/");
    }
    const xz_ws_handlers_t ws = {
        .on_link = on_ws_link,
        .on_text = handle_server_text,
        .on_binary = handle_server_binary,
    };
    ESP_LOGI(TAG, "start ws://%s:%u (device=%s fw=%s)", host, (unsigned)port, s_deviceId, s_fw);
    s_lastPing = (int64_t)esp_timer_get_time() / 1000;
    return xz_ws_open(host, port, path, &ws);
}

void xz_proto_stop(void)
{
    xz_ws_close();
    s_connected = false;
    s_ready = false;
}

bool xz_proto_connected(void)
{
    return s_connected && xz_ws_connected();
}

int xz_proto_send_listen(bool start)
{
    if (!xz_proto_connected()) return -1;
    char message[48];
    snprintf(message, sizeof(message), "{\"type\":\"listen\",\"state\":\"%s\"}", start ? "start" : "stop");
    return xz_ws_send_text(message);
}

int xz_proto_send_abort(void)
{
    if (!xz_proto_connected()) return -1;
    return xz_ws_send_text("{\"type\":\"abort\"}");
}

int xz_proto_send_pcm(const int16_t *pcm, size_t samples)
{
    if (!xz_proto_connected() || !pcm || !samples) return -1;
    int frames = 0;
    size_t offset = 0;
    while (offset < samples) {
        size_t chunk = samples - offset;
        if (chunk > XZ_FRAME_SAMPLES) chunk = XZ_FRAME_SAMPLES;
        if (xz_ws_send_binary(pcm + offset, chunk * sizeof(int16_t)) < 0) {
            ESP_LOGW(TAG, "audio send failed at %u/%u", (unsigned)offset, (unsigned)samples);
            return frames > 0 ? frames : -1;
        }
        frames++;
        offset += chunk;
        /* 让出 CPU：一整段 15 秒有 75 帧，连发会把接收任务和 LVGL 饿住 */
        if ((frames & 7) == 0) vTaskDelay(1);
    }
    return frames;
}

int xz_proto_send_speak(const char *text)
{
    if (!xz_proto_connected() || !text || !text[0]) return -1;
    /* 文本进 JSON 要转义：提醒原文里有引号会把报文打散 */
    cJSON *root = cJSON_CreateObject();
    if (!root) return -1;
    cJSON_AddStringToObject(root, "type", "speak");
    cJSON_AddStringToObject(root, "text", text);
    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!payload) return -1;
    const int rc = xz_ws_send_text(payload);
    cJSON_free(payload);
    return rc;
}

/* 需要 tick 级心跳时由 xz_app 的周期任务调用（可选，不调用也能跑）。 */
void xz_proto_tick(void)
{
    const int64_t now = (int64_t)esp_timer_get_time() / 1000;
    if (now - s_lastPing < XZ_PING_EVERY_MS) return;
    s_lastPing = now;
    if (!xz_proto_connected()) return;
    char ping[48];
    snprintf(ping, sizeof(ping), "{\"type\":\"ping\",\"ts\":%lld}", (long long)now);
    xz_ws_send_text(ping);
}
