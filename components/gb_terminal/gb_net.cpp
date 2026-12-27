#include "gb_net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gb_model.h"
#include "gb_voice.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "wifi_manager.h"

static const char *TAG = "gb_net";

#define DISCOVERY_PORT 8788
#define LOCAL_PORT 8789
#define HELLO_EVERY_MS 2500
#define STATE_EVERY_MS 45000
#define CHILDREN_EVERY_MS 60000
#define OFFLINE_AFTER_MS 90000
#define HTTP_BUF 16384
#define VOICE_MAX 720 * 1024

static TaskHandle_t s_task = nullptr;
static volatile bool s_refresh = false;
static SemaphoreHandle_t s_ttsLock = nullptr;
static char s_ttsText[3][121];
static int s_ttsHead = 0;
static int s_ttsTail = 0;
static int s_ttsCount = 0;
static int s_sock = -1;
static int64_t s_lastHello = 0;
static int64_t s_lastState = 0;
static int64_t s_lastChildren = -1;
static int64_t s_lastReminders = -1;
static int64_t s_lastSave = 0;

static void copy_str(char *dst, size_t len, const char *src)
{
    if (!dst || len == 0) return;
    if (!src) src = "";
    if (src == dst) return;
    size_t n = strlen(src);
    if (n >= len) n = len - 1;
    memmove(dst, src, n);
    dst[n] = 0;
}

static int64_t now_ms(void)
{
    return (int64_t)esp_timer_get_time() / 1000;
}

static bool http_request(const char *method, const char *path, const char *body,
                         uint8_t *out, size_t cap, size_t *outLen, int *status)
{
    *outLen = 0;
    *status = 0;
    if (!g_model.bridgeIp[0]) return false;

    char url[192];
    snprintf(url, sizeof(url), "http://%s:%u%s", g_model.bridgeIp, g_model.bridgePort, path);
    esp_http_client_config_t config = {
        .url = url,
        .method = !strcmp(method, "POST") ? HTTP_METHOD_POST : HTTP_METHOD_GET,
        .timeout_ms = 6000,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return false;
    esp_http_client_set_header(client, "X-Device-Token", g_model.token);
    esp_http_client_set_header(client, "Accept", "application/json");
    if (body) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
    }

    esp_err_t err = esp_http_client_open(client, body ? strlen(body) : 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        return false;
    }
    if (body) {
        int written = esp_http_client_write(client, body, strlen(body));
        if (written != (int)strlen(body)) {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return false;
        }
    }
    esp_http_client_fetch_headers(client);
    *status = esp_http_client_get_status_code(client);
    bool ok = *status >= 200 && *status < 300;
    if (ok) {
        while (*outLen < cap) {
            int read = esp_http_client_read(client, (char *)out + *outLen, cap - *outLen);
            if (read <= 0) break;
            *outLen += (size_t)read;
        }
    }
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    return ok;
}

static void send_hello(void)
{
    if (s_sock < 0 || !wifi_manager_is_connected()) return;
    char hello[320];
    /* 设备号统一带 gb- 前缀，和电脑端 / 云端的设备标识对齐（裸 MAC 会被当成另一台设备）。 */
    char devId[16] = {};
    snprintf(devId, sizeof(devId), "gb-%s", g_model.deviceCode);
    if (g_model.token[0]) {
        snprintf(hello, sizeof(hello),
                 "{\"gb\":\"hello\",\"dev\":\"%s\",\"fw\":\"%s\",\"voice\":1,\"reminder\":1,\"token\":\"%s\"}",
                 devId, GB_TERMINAL_FW, g_model.token);
    } else if (g_model.pairCode[0]) {
        snprintf(hello, sizeof(hello),
                 "{\"gb\":\"hello\",\"dev\":\"%s\",\"fw\":\"%s\",\"voice\":1,\"reminder\":1,\"code\":\"%s\"}",
                 devId, GB_TERMINAL_FW, g_model.pairCode);
    } else {
        snprintf(hello, sizeof(hello),
                 "{\"gb\":\"hello\",\"dev\":\"%s\",\"fw\":\"%s\",\"voice\":1,\"reminder\":1}",
                 devId, GB_TERMINAL_FW);
    }
    struct sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(DISCOVERY_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    sendto(s_sock, hello, strlen(hello), 0, (struct sockaddr *)&addr, sizeof(addr));
}

/**
 * 家庭桥正常只配在 8787 / 18787 这类固定端口上；49152 起是系统动态端口，
 * 那种端口只对回包那个进程有意义。2026-12-25 真机把一个随机端口连同令牌写进
 * NVS，之后一直去连那个空端口，连 401 都收不到，只能人工重新配对。
 */
static bool bridge_port_usable(int port)
{
    return port >= 1024 && port < 49152;
}

static void read_replies(void)
{
    if (s_sock < 0) return;
    for (int i = 0; i < 4; i++) {
        char buffer[512];
        struct sockaddr_in from = {};
        socklen_t fromLen = sizeof(from);
        int len = recvfrom(s_sock, buffer, sizeof(buffer) - 1, MSG_DONTWAIT,
                           (struct sockaddr *)&from, &fromLen);
        if (len <= 0) break;
        buffer[len] = 0;
        cJSON *root = cJSON_Parse(buffer);
        if (!root) continue;
        cJSON *gb = cJSON_GetObjectItemCaseSensitive(root, "gb");
        cJSON *token = cJSON_GetObjectItemCaseSensitive(root, "token");
        cJSON *port = cJSON_GetObjectItemCaseSensitive(root, "port");
        if (!cJSON_IsString(gb) || strcmp(gb->valuestring, "bridge")) {
            cJSON_Delete(root);
            continue;
        }

        /* 地址和端口先落，令牌后落：电脑端在令牌对不上时只回这两样，
         * 以前整包丢弃，设备就永远发现不了自己记的端口是错的。 */
        char ip[INET_ADDRSTRLEN] = {};
        inet_ntoa_r(from.sin_addr, ip, sizeof(ip));
        bool changed = false;
        bool adopted = false;
        char endpoint[56] = {};
        gb_model_lock();
        /* 回包每 2.5 秒来一次，令牌没变就别再刷 "paired" 日志（串口会被刷满） */
        const bool pairedBefore = g_model.paired;
        if (strcmp(g_model.bridgeIp, ip) != 0) {
            copy_str(g_model.bridgeIp, sizeof(g_model.bridgeIp), ip);
            changed = true;
        }
        if (cJSON_IsNumber(port) && bridge_port_usable(port->valueint) &&
            (uint16_t)port->valueint != g_model.bridgePort) {
            g_model.bridgePort = (uint16_t)port->valueint;
            changed = true;
        }
        if (cJSON_IsString(token) && token->valuestring[0]) {
            const size_t tokenLen = strlen(token->valuestring);
            /* 令牌乱填也别写：长度对不上（16~95）就当这一项没有 */
            if (tokenLen >= 16 && tokenLen < sizeof(g_model.token)) {
                if (strcmp(g_model.token, token->valuestring) != 0) {
                    copy_str(g_model.token, sizeof(g_model.token), token->valuestring);
                    changed = true;
                }
                g_model.paired = true;
                g_model.snapshot.bridgePaired = true;
                g_model.remindersDirty = true;
                adopted = true;
            }
        }
        if (changed) gb_store_save_pairing();
        snprintf(endpoint, sizeof(endpoint), "%s:%u", g_model.bridgeIp, g_model.bridgePort);
        gb_model_unlock();
        if (adopted) {
            s_refresh = true;
            if (changed || !pairedBefore) ESP_LOGI(TAG, "paired bridge=%s", endpoint);
        } else if (changed) {
            ESP_LOGI(TAG, "bridge endpoint updated %s", endpoint);
        }
        cJSON_Delete(root);
    }
}

static void parse_state(const char *json)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) return;
    gb_model_lock();
    cJSON *item = nullptr;
    if (cJSON_IsString(item = cJSON_GetObjectItemCaseSensitive(root, "child")))
        copy_str(g_model.snapshot.child, sizeof(g_model.snapshot.child), item->valuestring);
    if (cJSON_IsString(item = cJSON_GetObjectItemCaseSensitive(root, "childId")))
        copy_str(g_model.snapshot.childId, sizeof(g_model.snapshot.childId), item->valuestring);
    if (g_model.snapshot.childId[0]) {
        for (int i = 0; i < g_model.childCount; i++) {
            if (!strcmp(g_model.children[i].id, g_model.snapshot.childId)) {
                g_model.childIndex = i;
                g_model.snapshot.childIndex = i;
                break;
            }
        }
    }
    if (cJSON_IsString(item = cJSON_GetObjectItemCaseSensitive(root, "date")))
        copy_str(g_model.snapshot.date, sizeof(g_model.snapshot.date), item->valuestring);

    cJSON *money = cJSON_GetObjectItemCaseSensitive(root, "money");
    cJSON *balance = money ? cJSON_GetObjectItemCaseSensitive(money, "balanceFen") : nullptr;
    if (cJSON_IsNumber(balance)) g_model.snapshot.balanceFen = balance->valueint;
    cJSON *medals = cJSON_GetObjectItemCaseSensitive(root, "medals");
    if (cJSON_IsNumber(medals)) g_model.snapshot.medals = medals->valueint;

    cJSON *quote = cJSON_GetObjectItemCaseSensitive(root, "quote");
    if (quote) {
        cJSON *text = cJSON_GetObjectItemCaseSensitive(quote, "text");
        cJSON *source = cJSON_GetObjectItemCaseSensitive(quote, "source");
        if (cJSON_IsString(text)) copy_str(g_model.snapshot.quote, sizeof(g_model.snapshot.quote), text->valuestring);
        if (cJSON_IsString(source)) copy_str(g_model.snapshot.quoteSource, sizeof(g_model.snapshot.quoteSource), source->valuestring);
    }

    cJSON *weather = cJSON_GetObjectItemCaseSensitive(root, "weather");
    if (weather) {
        cJSON *ok = cJSON_GetObjectItemCaseSensitive(weather, "ok");
        g_model.snapshot.weatherOk = cJSON_IsTrue(ok);
        cJSON *temp = cJSON_GetObjectItemCaseSensitive(weather, "tempC");
        cJSON *text = cJSON_GetObjectItemCaseSensitive(weather, "text");
        cJSON *city = cJSON_GetObjectItemCaseSensitive(weather, "city");
        cJSON *at = cJSON_GetObjectItemCaseSensitive(weather, "at");
        if (cJSON_IsNumber(temp)) g_model.snapshot.weatherTemp = temp->valueint;
        if (cJSON_IsString(text)) copy_str(g_model.snapshot.weatherText, sizeof(g_model.snapshot.weatherText), text->valuestring);
        if (cJSON_IsString(city)) copy_str(g_model.snapshot.weatherCity, sizeof(g_model.snapshot.weatherCity), city->valuestring);
        if (cJSON_IsNumber(at) && at->valuedouble > 1700000000) {
            g_model.snapshot.weatherAt = (int64_t)at->valuedouble;
        } else if (!g_model.snapshot.weatherOk) {
            g_model.snapshot.weatherAt = 0;
        }
    }

    cJSON *version = cJSON_GetObjectItemCaseSensitive(root, "remindersVersion");
    if (cJSON_IsString(version)) {
        if (strcmp(g_model.snapshot.remindersVersion, version->valuestring)) {
            g_model.remindersDirty = true;
        }
        copy_str(g_model.snapshot.remindersVersion, sizeof(g_model.snapshot.remindersVersion), version->valuestring);
    }
    cJSON *serverTime = cJSON_GetObjectItemCaseSensitive(root, "serverTime");
    if (cJSON_IsNumber(serverTime) && serverTime->valuedouble > 1700000000) {
        gb_model_set_time_from_epoch((int64_t)serverTime->valuedouble);
    }
    g_model.snapshot.bridgeOnline = true;
    g_model.snapshot.bridgePaired = true;
    g_model.bridgeLastOkMs = now_ms();
    g_model.stateLastOkMs = g_model.bridgeLastOkMs;
    bool save = g_model.bridgeLastOkMs - s_lastSave > 300000;
    if (save) s_lastSave = g_model.bridgeLastOkMs;
    gb_model_unlock();
    cJSON_Delete(root);
    if (save) {
        gb_model_lock();
        gb_store_save_snapshot();
        gb_model_unlock();
    }
}

static void parse_children(const char *json)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) return;
    // 兼容两种返回：裸数组，或 { children: [...], serverTime }
    cJSON *items = root;
    if (!cJSON_IsArray(items)) items = cJSON_GetObjectItemCaseSensitive(root, "children");
    if (!cJSON_IsArray(items)) {
        cJSON_Delete(root);
        return;
    }
    gb_model_lock();
    int count = cJSON_GetArraySize(items);
    if (count > GB_MAX_CHILDREN) count = GB_MAX_CHILDREN;
    char selected[64];
    copy_str(selected, sizeof(selected), g_model.snapshot.childId);
    if (!selected[0]) copy_str(selected, sizeof(selected), g_model.children[g_model.childIndex].id);
    for (int i = 0; i < count; i++) {
        cJSON *item = cJSON_GetArrayItem(items, i);
        cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
        cJSON *name = cJSON_GetObjectItemCaseSensitive(item, "name");
        copy_str(g_model.children[i].id, sizeof(g_model.children[i].id),
                 cJSON_IsString(id) ? id->valuestring : "");
        copy_str(g_model.children[i].name, sizeof(g_model.children[i].name),
                 cJSON_IsString(name) ? name->valuestring : "孩子");
        copy_str(g_model.snapshot.childNames[i], sizeof(g_model.snapshot.childNames[i]),
                 g_model.children[i].name);
    }
    if (count > 0) {
        int before = g_model.childCount;
        g_model.childCount = count;
        g_model.childIndex = 0;
        for (int i = 0; i < count; i++) {
            if (!strcmp(g_model.children[i].id, selected)) g_model.childIndex = i;
        }
        copy_str(g_model.snapshot.child, sizeof(g_model.snapshot.child),
                 g_model.children[g_model.childIndex].name);
        copy_str(g_model.snapshot.childId, sizeof(g_model.snapshot.childId),
                 g_model.children[g_model.childIndex].id);
        g_model.snapshot.childCount = count;
        g_model.snapshot.childIndex = g_model.childIndex;
        gb_store_save_children();
        if (before != count) {
            ESP_LOGI(TAG, "children %d -> %d, selected=%s", before, count,
                     g_model.children[g_model.childIndex].name);
        }
    }
    gb_model_unlock();
    cJSON_Delete(root);
}

static void parse_reminders(const char *json)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) return;
    cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "items");
    if (!cJSON_IsArray(items)) {
        cJSON_Delete(root);
        return;
    }
    gb_model_lock();
    gb_reminder_t old[GB_MAX_REMINDERS];
    int oldCount = g_model.reminderCount;
    memcpy(old, g_model.reminders, sizeof(old));
    int count = cJSON_GetArraySize(items);
    if (count > GB_MAX_REMINDERS) count = GB_MAX_REMINDERS;
    memset(g_model.reminders, 0, sizeof(g_model.reminders));
    int used = 0;
    for (int i = 0; i < count; i++) {
        cJSON *item = cJSON_GetArrayItem(items, i);
        cJSON *id = cJSON_GetObjectItemCaseSensitive(item, "id");
        cJSON *time = cJSON_GetObjectItemCaseSensitive(item, "time");
        cJSON *text = cJSON_GetObjectItemCaseSensitive(item, "text");
        cJSON *clip = cJSON_GetObjectItemCaseSensitive(item, "clip");
        if (!cJSON_IsString(id) || !cJSON_IsString(time) || !cJSON_IsString(text)) continue;
        if (!gb_time_valid(time->valuestring)) continue;
        gb_reminder_t *rem = &g_model.reminders[used];
        copy_str(rem->id, sizeof(rem->id), id->valuestring);
        copy_str(rem->time, sizeof(rem->time), time->valuestring);
        copy_str(rem->text, sizeof(rem->text), text->valuestring);
        copy_str(rem->clip, sizeof(rem->clip), cJSON_IsString(clip) ? clip->valuestring : "none");
        cJSON *weekdays = cJSON_GetObjectItemCaseSensitive(item, "weekdays");
        rem->weekdays = 0;
        if (cJSON_IsArray(weekdays)) {
            int days = cJSON_GetArraySize(weekdays);
            if (days > 0 && days < 7) {
                for (int d = 0; d < days; d++) {
                    cJSON *day = cJSON_GetArrayItem(weekdays, d);
                    if (cJSON_IsNumber(day) && day->valueint >= 0 && day->valueint <= 6) {
                        rem->weekdays |= (uint8_t)(1 << day->valueint);
                    }
                }
            }
        }
        cJSON *date = cJSON_GetObjectItemCaseSensitive(item, "date");
        if (cJSON_IsString(date) && gb_date_valid(date->valuestring)) {
            copy_str(rem->date, sizeof(rem->date), date->valuestring);
        }
        cJSON *voice = cJSON_GetObjectItemCaseSensitive(item, "voice");
        rem->voice = cJSON_IsTrue(voice);
        rem->enabled = true;
        for (int oldIdx = 0; oldIdx < oldCount; oldIdx++) {
            if (!strcmp(old[oldIdx].id, rem->id)) {
                copy_str(rem->lastFired, sizeof(rem->lastFired), old[oldIdx].lastFired);
                break;
            }
        }
        used++;
    }
    g_model.reminderCount = used;
    g_model.remindersDirty = false;
    gb_store_save_reminders();
    gb_model_unlock();
    s_lastReminders = now_ms();
    cJSON_Delete(root);
}

static void request_children(void)
{
    uint8_t *buffer = (uint8_t *)heap_caps_malloc(HTTP_BUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buffer) buffer = (uint8_t *)malloc(HTTP_BUF);
    if (!buffer) return;
    size_t len = 0;
    int status = 0;
    if (http_request("GET", "/children", nullptr, buffer, HTTP_BUF - 1, &len, &status)) {
        buffer[len] = 0;
        parse_children((char *)buffer);
    } else if (status == 401) {
        gb_model_lock();
        gb_store_clear_pairing();
        gb_model_unlock();
    }
    free(buffer);
}

static void request_state(void)
{
    uint8_t *buffer = (uint8_t *)heap_caps_malloc(HTTP_BUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buffer) buffer = (uint8_t *)malloc(HTTP_BUF);
    if (!buffer) return;
    char path[128];
    char child[64] = {};
    gb_model_lock();
    copy_str(child, sizeof(child), g_model.snapshot.childId);
    if (!child[0]) copy_str(child, sizeof(child), g_model.children[g_model.childIndex].id);
    gb_model_unlock();
    if (child[0]) snprintf(path, sizeof(path), "/state?child=%s", child);
    else snprintf(path, sizeof(path), "/state");
    size_t len = 0;
    int status = 0;
    if (http_request("GET", path, nullptr, buffer, HTTP_BUF - 1, &len, &status)) {
        buffer[len] = 0;
        parse_state((char *)buffer);
        gb_model_lock();
        ESP_LOGI(TAG, "state %s -> %s(%s) fen=%d medals=%d", path,
                 g_model.snapshot.child, g_model.snapshot.childId,
                 g_model.snapshot.balanceFen, g_model.snapshot.medals);
        gb_model_unlock();
    } else {
        gb_model_lock();
        g_model.snapshot.bridgeOnline =
            g_model.bridgeLastOkMs > 0 && now_ms() - g_model.bridgeLastOkMs < OFFLINE_AFTER_MS;
        if (status == 401) gb_store_clear_pairing();
        gb_model_unlock();
    }
    free(buffer);
}

static void request_reminders(void)
{
    uint8_t *buffer = (uint8_t *)heap_caps_malloc(HTTP_BUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buffer) buffer = (uint8_t *)malloc(HTTP_BUF);
    if (!buffer) return;
    size_t len = 0;
    int status = 0;
    if (http_request("GET", "/reminders", nullptr, buffer, HTTP_BUF - 1, &len, &status)) {
        buffer[len] = 0;
        parse_reminders((char *)buffer);
    } else if (status == 401) {
        gb_model_lock();
        gb_store_clear_pairing();
        gb_model_unlock();
    }
    free(buffer);
}

static void serve_tts(void)
{
    char text[121] = {};
    if (!s_ttsLock) return;
    xSemaphoreTake(s_ttsLock, portMAX_DELAY);
    if (s_ttsCount > 0) {
        copy_str(text, sizeof(text), s_ttsText[s_ttsTail]);
        s_ttsTail = (s_ttsTail + 1) % 3;
        s_ttsCount--;
    }
    xSemaphoreGive(s_ttsLock);
    if (!text[0]) return;

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "text", text);
    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body) return;

    uint8_t *buffer = (uint8_t *)heap_caps_malloc(VOICE_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!buffer) buffer = (uint8_t *)malloc(VOICE_MAX);
    if (!buffer) {
        free(body);
        return;
    }
    size_t len = 0;
    int status = 0;
    bool ok = http_request("POST", "/voice", body, buffer, VOICE_MAX, &len, &status);
    free(body);
    if (ok && len > 44) {
        if (!gb_voice_play_wav(buffer, len)) buffer = nullptr;
    } else {
        free(buffer);
        if (status == 204) {
            // 电脑路由为小爱/关闭，设备端只保留屏幕提醒
        } else {
            ESP_LOGW(TAG, "tts failed status=%d", status);
            gb_voice_beep();
        }
    }
}

static void net_task(void *arg)
{
    (void)arg;
    int64_t lastTick = 0;
    while (true) {
        int64_t now = now_ms();
        bool wifi = wifi_manager_is_connected();
        gb_model_lock();
        g_model.wifiConnected = wifi;
        g_model.snapshot.wifiConnected = wifi;
        if (!wifi) g_model.snapshot.bridgeOnline = false;
        bool paired = g_model.paired && g_model.token[0];
        gb_model_unlock();

        if (wifi && now - s_lastHello >= HELLO_EVERY_MS) {
            s_lastHello = now;
            send_hello();
            read_replies();
        }
        if (wifi && paired) {
            if (s_refresh || now - s_lastState >= STATE_EVERY_MS) {
                s_refresh = false;
                s_lastState = now;
                request_state();
            }
            if (s_lastChildren < 0 || now - s_lastChildren >= CHILDREN_EVERY_MS) {
                s_lastChildren = now;
                request_children();
            }
            gb_model_lock();
            bool dirty = g_model.remindersDirty;
            gb_model_unlock();
            if (dirty || s_lastReminders < 0 || now - s_lastReminders >= CHILDREN_EVERY_MS) {
                request_reminders();
            }
            serve_tts();
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

void gb_net_start(void)
{
    s_ttsLock = xSemaphoreCreateMutex();
    s_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s_sock >= 0) {
        int broadcast = 1;
        setsockopt(s_sock, SOL_SOCKET, SO_BROADCAST, &broadcast, sizeof(broadcast));
        struct sockaddr_in local = {};
        local.sin_family = AF_INET;
        local.sin_port = htons(LOCAL_PORT);
        local.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(s_sock, (struct sockaddr *)&local, sizeof(local)) != 0) {
            ESP_LOGW(TAG, "bind %d failed", LOCAL_PORT);
        }
    }
    xTaskCreate(net_task, "gb_net", 12288, nullptr, 4, &s_task);
}

void gb_net_select_child(int index)
{
    gb_model_lock();
    if (index >= 0 && index < g_model.childCount && index != g_model.childIndex) {
        g_model.childIndex = index;
        copy_str(g_model.snapshot.child, sizeof(g_model.snapshot.child), g_model.children[index].name);
        copy_str(g_model.snapshot.childId, sizeof(g_model.snapshot.childId), g_model.children[index].id);
        g_model.snapshot.childIndex = index;
        gb_store_save_children();
        s_refresh = true;
    }
    gb_model_unlock();
}

void gb_net_refresh_now(void)
{
    s_refresh = true;
}

void gb_net_request_voice(const char *text)
{
    if (!s_ttsLock || !text || !text[0]) return;
    xSemaphoreTake(s_ttsLock, portMAX_DELAY);
    if (s_ttsCount < 3) {
        copy_str(s_ttsText[s_ttsHead], sizeof(s_ttsText[s_ttsHead]), text);
        s_ttsHead = (s_ttsHead + 1) % 3;
        s_ttsCount++;
    }
    xSemaphoreGive(s_ttsLock);
}

int gb_net_bridge_age_sec(void)
{
    gb_model_lock();
    int64_t at = g_model.bridgeLastOkMs;
    gb_model_unlock();
    if (at <= 0) return 9999;
    return (int)((now_ms() - at) / 1000);
}

