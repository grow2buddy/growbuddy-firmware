#include "xz_ws.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"

/* 自带 SHA1 与 base64：只为了 WebSocket 握手里的 Sec-WebSocket-Accept。
 * 不引 mbedtls 的原因：ESP-IDF v6 的 mbedtls 4 已经把 sha1.h 移除（走 PSA），
 * 为了 20 字节摘要拉整套 PSA 不划算；这份实现只有 60 行，也方便核对。 */

static const char *TAG = "xz_ws";

#define WS_MAGIC "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
#define WS_RECV_TIMEOUT_MS 1000
#define WS_RETRY_MS 2000
#define WS_MAX_MESSAGE (256 * 1024)
#define WS_MAX_HEADER 1024

static xz_ws_handlers_t s_handlers = {};
static volatile bool s_running = false;
static volatile bool s_connected = false;
static int s_sock = -1;
static SemaphoreHandle_t s_sendLock = nullptr;
static TaskHandle_t s_task = nullptr;
static bool s_taskInPsram = false;

static char s_host[64] = {};
static uint16_t s_port = 0;
static char s_path[256] = {};
static int s_failCount = 0;

static void notify_link(bool connected)
{
    s_connected = connected;
    if (s_handlers.on_link) s_handlers.on_link(connected);
}

/* ---------- SHA1 / base64（只为握手） ---------- */

typedef struct {
    uint32_t h[5];
    uint64_t bits;
    uint8_t block[64];
    size_t used;
} sha1_ctx;

static uint32_t rol32(uint32_t v, int n)
{
    return (v << n) | (v >> (32 - n));
}

static void sha1_block(sha1_ctx *ctx, const uint8_t *p)
{
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | p[i * 4 + 3];
    }
    for (int i = 16; i < 80; i++) w[i] = rol32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = ctx->h[0], b = ctx->h[1], c = ctx->h[2], d = ctx->h[3], e = ctx->h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDC;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6;
        }
        const uint32_t tmp = rol32(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = rol32(b, 30);
        b = a;
        a = tmp;
    }
    ctx->h[0] += a;
    ctx->h[1] += b;
    ctx->h[2] += c;
    ctx->h[3] += d;
    ctx->h[4] += e;
}

static void sha1_init(sha1_ctx *ctx)
{
    ctx->h[0] = 0x67452301;
    ctx->h[1] = 0xEFCDAB89;
    ctx->h[2] = 0x98BADCFE;
    ctx->h[3] = 0x10325476;
    ctx->h[4] = 0xC3D2E1F0;
    ctx->bits = 0;
    ctx->used = 0;
}

static void sha1_update(sha1_ctx *ctx, const uint8_t *data, size_t len)
{
    ctx->bits += (uint64_t)len * 8;
    while (len) {
        const size_t take = (len < 64 - ctx->used) ? len : (64 - ctx->used);
        memcpy(ctx->block + ctx->used, data, take);
        ctx->used += take;
        data += take;
        len -= take;
        if (ctx->used == 64) {
            sha1_block(ctx, ctx->block);
            ctx->used = 0;
        }
    }
}

static void sha1_final(sha1_ctx *ctx, uint8_t out[20])
{
    const uint64_t bits = ctx->bits;
    uint8_t pad = 0x80;
    sha1_update(ctx, &pad, 1);
    pad = 0;
    while (ctx->used != 56) sha1_update(ctx, &pad, 1);
    uint8_t len[8];
    for (int i = 0; i < 8; i++) len[i] = (uint8_t)(bits >> (56 - i * 8));
    sha1_update(ctx, len, 8);
    for (int i = 0; i < 5; i++) {
        out[i * 4] = (uint8_t)(ctx->h[i] >> 24);
        out[i * 4 + 1] = (uint8_t)(ctx->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(ctx->h[i] >> 8);
        out[i * 4 + 3] = (uint8_t)ctx->h[i];
    }
}

static size_t b64_encode(const uint8_t *src, size_t len, char *out, size_t cap)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < len; i += 3) {
        const uint32_t b0 = src[i];
        const uint32_t b1 = (i + 1 < len) ? src[i + 1] : 0;
        const uint32_t b2 = (i + 2 < len) ? src[i + 2] : 0;
        const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        if (o + 4 >= cap) break;
        out[o++] = tbl[(v >> 18) & 0x3F];
        out[o++] = tbl[(v >> 12) & 0x3F];
        out[o++] = (i + 1 < len) ? tbl[(v >> 6) & 0x3F] : '=';
        out[o++] = (i + 2 < len) ? tbl[v & 0x3F] : '=';
    }
    out[o] = 0;
    return o;
}

/* 读满 len 字节。三种结果：
 *   len  —— 读到了完整数据
 *   0    —— 一个字节都没读到（空闲超时，帧还没开始）
 *   -1   —— 断链，或半帧卡住（连续 3 次超时）
 * 这和 read_full 的区别是：空闲超时不再当成断链——M2 联调时服务端一句话说完
 * 会安静好几秒，之前正是把这个 1s 空闲超时当成了断线，链路每秒重连一次。 */
static int read_exact(int sock, uint8_t *buf, size_t len)
{
    size_t got = 0;
    int timeouts = 0;
    while (got < len) {
        const int n = recv(sock, buf + got, len - got, 0);
        if (n > 0) {
            got += (size_t)n;
            timeouts = 0;
            continue;
        }
        if (n == 0) return -1;
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            if (got == 0) return 0;              /* 空闲：整帧还没开始 */
            if (++timeouts >= 3) return -1;      /* 半帧卡住：判定断链 */
            continue;
        }
        return -1;
    }
    return (int)got;
}

static int write_full(int sock, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        const int n = send(sock, buf + sent, len - sent, 0);
        if (n <= 0) return -1;
        sent += (size_t)n;
    }
    return (int)sent;
}

/* 生成 Sec-WebSocket-Key（16 字节随机数的 base64）。 */
static void make_key(char *out, size_t cap)
{
    uint8_t raw[16];
    esp_fill_random(raw, sizeof(raw));
    if (b64_encode(raw, sizeof(raw), out, cap) != 24) {
        snprintf(out, cap, "dGhlIHNhbXBsZSBub25jZQ==");
    }
}

/* 校验 101 响应里的 Sec-WebSocket-Accept。返回 1 通过、0 不通过、-1 头里没有该字段。 */
static int check_accept(const char *header, const char *key)
{
    const char *line = header;
    bool found = false;
    char expect[64] = {};
    uint8_t digest[20];
    char joined[128];
    snprintf(joined, sizeof(joined), "%s%s", key, WS_MAGIC);
    sha1_ctx ctx;
    sha1_init(&ctx);
    sha1_update(&ctx, (const uint8_t *)joined, strlen(joined));
    sha1_final(&ctx, digest);
    b64_encode(digest, sizeof(digest), expect, sizeof(expect));

    while (line && *line) {
        const char *eol = strstr(line, "\r\n");
        if (!eol) break;
        const size_t len = (size_t)(eol - line);
        if (len > 21 && strncasecmp(line, "Sec-WebSocket-Accept:", 21) == 0) {
            const char *value = line + 21;
            while (*value == ' ') value++;
            found = true;
            if (strlen(expect) == (size_t)((eol - value)) && strncmp(value, expect, strlen(expect)) == 0) return 1;
        }
        line = eol + 2;
    }
    return found ? 0 : -1;
}

static int ws_connect(void)
{
    struct addrinfo hints = {};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = nullptr;
    char port[8];
    snprintf(port, sizeof(port), "%u", (unsigned)s_port);
    if (getaddrinfo(s_host, port, &hints, &res) != 0 || !res) {
        ESP_LOGW(TAG, "resolve %s failed", s_host);
        return -1;
    }
    const int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (sock < 0) {
        freeaddrinfo(res);
        return -1;
    }
    struct timeval tv = {.tv_sec = 0, .tv_usec = WS_RECV_TIMEOUT_MS * 1000};
    setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    const int ok = connect(sock, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    if (ok != 0) {
        close(sock);
        return -1;
    }

    char key[32] = {};
    make_key(key, sizeof(key));
    char request[512];
    snprintf(request, sizeof(request),
             "GET %s HTTP/1.1\r\n"
             "Host: %s:%u\r\n"
             "Upgrade: websocket\r\n"
             "Connection: Upgrade\r\n"
             "Sec-WebSocket-Key: %s\r\n"
             "Sec-WebSocket-Version: 13\r\n"
             "\r\n",
             s_path[0] ? s_path : "/", s_host, (unsigned)s_port, key);
    if (write_full(sock, (const uint8_t *)request, strlen(request)) < 0) {
        close(sock);
        return -1;
    }

    /* 逐字节读到空行：响应头不会长，循环上限防对端不发数据 */
    char header[WS_MAX_HEADER] = {};
    size_t used = 0;
    while (used < sizeof(header) - 1) {
        uint8_t ch = 0;
        const int n = recv(sock, &ch, 1, 0);
        if (n <= 0) {
            close(sock);
            return -1;
        }
        header[used++] = (char)ch;
        if (used >= 4 && memcmp(header + used - 4, "\r\n\r\n", 4) == 0) break;
    }
    header[used] = 0;
    if (strncmp(header, "HTTP/1.1 101", 12) != 0) {
        ESP_LOGW(TAG, "upgrade rejected: %.48s", header);
        close(sock);
        return -1;
    }
    const int accept = check_accept(header, key);
    if (accept == 0) {
        ESP_LOGW(TAG, "accept mismatch");
        close(sock);
        return -1;
    }
    return sock;
}

static int send_frame(uint8_t opcode, const uint8_t *data, size_t len)
{
    if (s_sock < 0) return -1;
    if (len > WS_MAX_MESSAGE) return -1;
    uint8_t head[14];
    size_t headLen = 2;
    head[0] = (uint8_t)(0x80 | opcode);
    if (len < 126) {
        head[1] = (uint8_t)(0x80 | len);
    } else if (len <= 0xFFFF) {
        head[1] = 0x80 | 126;
        head[2] = (uint8_t)(len >> 8);
        head[3] = (uint8_t)(len & 0xFF);
        headLen = 4;
    } else {
        head[1] = 0x80 | 127;
        for (int i = 0; i < 8; i++) head[2 + i] = (uint8_t)((uint64_t)len >> (56 - i * 8));
        headLen = 10;
    }
    uint8_t mask[4];
    esp_fill_random(mask, sizeof(mask));
    memcpy(head + headLen, mask, 4);
    headLen += 4;

    uint8_t *frame = (uint8_t *)malloc(headLen + len);
    if (!frame) return -1;
    memcpy(frame, head, headLen);
    for (size_t i = 0; i < len; i++) frame[headLen + i] = (uint8_t)(data[i] ^ mask[i & 3]);

    int sent = -1;
    if (xSemaphoreTake(s_sendLock, pdMS_TO_TICKS(2000)) == pdTRUE) {
        sent = write_full(s_sock, frame, headLen + len);
        xSemaphoreGive(s_sendLock);
    }
    free(frame);
    return sent < 0 ? -1 : (int)len;
}

/* 收一帧；返回 opcode，-1 断开，0 表示超时没数据。
 * 分片消息用 *frag 累积，FIN 到达时通过 on_text/on_binary 一次交出。 */
static int recv_frame(int sock, uint8_t **frag, size_t *fragLen, uint8_t *fragOp)
{
    uint8_t head[2];
    const int got = read_exact(sock, head, 2);
    if (got == 0) return 0; /* 空闲超时：连接还在，等下一帧 */
    if (got != 2) return -1;

    const uint8_t opcode = head[0] & 0x0F;
    const bool fin = (head[0] & 0x80) != 0;
    const bool masked = (head[1] & 0x80) != 0;
    uint64_t len = head[1] & 0x7F;
    if (len == 126) {
        uint8_t ext[2];
        if (read_exact(sock, ext, 2) != 2) return -1;
        len = ((uint64_t)ext[0] << 8) | ext[1];
    } else if (len == 127) {
        uint8_t ext[8];
        if (read_exact(sock, ext, 8) != 8) return -1;
        len = 0;
        for (int i = 0; i < 8; i++) len = (len << 8) | ext[i];
    }
    /* 对端帧一般不带掩码；带了也照解，免得某些代理出问题查半天 */
    uint8_t mask[4] = {};
    if (masked && read_exact(sock, mask, 4) != 4) return -1;

    if (len == 0) {
        if (opcode == 0x1 || opcode == 0x2) {
            /* 空帧：直接回调空内容，交给上层忽略 */
            if (s_handlers.on_text && opcode == 0x1) s_handlers.on_text("", 0);
        }
        return opcode == 0x8 ? -1 : (int)opcode;
    }
    if (len > WS_MAX_MESSAGE) {
        ESP_LOGW(TAG, "frame too large: %u", (unsigned)len);
        return -1;
    }

    uint8_t *payload = (uint8_t *)malloc((size_t)len + 1);
    if (!payload) return -1;
    if (read_exact(sock, payload, (size_t)len) != (int)len) {
        free(payload);
        return -1;
    }
    for (size_t i = 0; i < len; i++) {
        if (masked) payload[i] ^= mask[i & 3];
    }
    payload[len] = 0;

    switch (opcode) {
    case 0x8: /* close */
        send_frame(0x8, nullptr, 0);
        free(payload);
        return -1;
    case 0x9: /* ping */
        send_frame(0xA, payload, (size_t)len);
        free(payload);
        return 0x9;
    case 0xA: /* pong */
        free(payload);
        return 0xA;
    case 0x1:
    case 0x2:
    case 0x0: {
        if (opcode != 0x0) {
            free(*frag);
            *frag = nullptr;
            *fragLen = 0;
            *fragOp = opcode;
        }
        uint8_t *grown = (uint8_t *)realloc(*frag, *fragLen + (size_t)len + 1);
        if (!grown) {
            free(payload);
            free(*frag);
            *frag = nullptr;
            *fragLen = 0;
            return -1;
        }
        *frag = grown;
        memcpy(grown + *fragLen, payload, (size_t)len);
        *fragLen += (size_t)len;
        grown[*fragLen] = 0;
        free(payload);
        if (!fin) return 0; /* 还没收完，继续等后续分片 */

        if (*fragOp == 0x1) {
            if (s_handlers.on_text) s_handlers.on_text((const char *)grown, *fragLen);
        } else if (s_handlers.on_binary) {
            s_handlers.on_binary(grown, *fragLen);
        }
        free(*frag);
        *frag = nullptr;
        *fragLen = 0;
        return *fragOp;
    }
    default:
        free(payload);
        return 0;
    }
}

static void ws_task(void *arg)
{
    (void)arg;
    uint8_t *frag = nullptr;
    size_t fragLen = 0;
    uint8_t fragOp = 0;

    while (s_running) {
        const int sock = ws_connect();
        if (sock < 0) {
            /* M4 补：以前连不上是完全静默的，现场只能看到「link down 之后什么都没有」，
             * 分不清是在重试还是已经停了。这里把重试打出来，并把间隔从 2s 退到 5s。 */
            s_failCount++;
            if (s_failCount == 1 || s_failCount % 30 == 0) {
                ESP_LOGW(TAG, "connect %s:%u failed x%d, retry every %ds", s_host, (unsigned)s_port,
                         s_failCount, s_failCount < 5 ? 2 : 5);
            }
            vTaskDelay(pdMS_TO_TICKS(s_failCount < 5 ? WS_RETRY_MS : 5000));
            continue;
        }
        s_failCount = 0;
        s_sock = sock;
        ESP_LOGI(TAG, "connected ws://%s:%u%s", s_host, (unsigned)s_port, s_path);
        notify_link(true);
        while (s_running) {
            const int opcode = recv_frame(sock, &frag, &fragLen, &fragOp);
            if (opcode < 0) break;
        }
        free(frag);
        frag = nullptr;
        fragLen = 0;
        if (s_sock >= 0) {
            close(s_sock);
            s_sock = -1;
        }
        notify_link(false);
        if (s_running) vTaskDelay(pdMS_TO_TICKS(WS_RETRY_MS));
    }
    s_task = nullptr;
    if (s_taskInPsram) {
        vTaskDeleteWithCaps(nullptr);
    } else {
        vTaskDelete(nullptr);
    }
}

esp_err_t xz_ws_open(const char *host, uint16_t port, const char *path, const xz_ws_handlers_t *handlers)
{
    if (s_running) return ESP_ERR_INVALID_STATE;
    if (!host || !host[0] || port == 0) return ESP_ERR_INVALID_ARG;
    if (handlers) s_handlers = *handlers;
    snprintf(s_host, sizeof(s_host), "%s", host);
    snprintf(s_path, sizeof(s_path), "%s", path ? path : "/");
    s_port = port;
    if (!s_sendLock) s_sendLock = xSemaphoreCreateMutex();
    if (!s_sendLock) return ESP_ERR_NO_MEM;
    s_running = true;
    s_failCount = 0;
    /* AFE 常驻后内部堆最大连续块只剩 7~8KB，6KB 栈在这里会失败（报 voice link start failed）。
     * 优先放 PSRAM；真拿不到再退回内部 RAM。 */
    if (xTaskCreateWithCaps(ws_task, "xz_ws", 6144, nullptr, 5, &s_task, MALLOC_CAP_SPIRAM) == pdPASS) {
        s_taskInPsram = true;
    } else if (xTaskCreate(ws_task, "xz_ws", 6144, nullptr, 5, &s_task) == pdPASS) {
        s_taskInPsram = false;
    } else {
        s_running = false;
        ESP_LOGE(TAG, "no stack for ws task (internal+psram)");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void xz_ws_close(void)
{
    if (!s_running) return;
    s_running = false;
    /* 收帧有 1 秒超时，等它自己看到 s_running=false 退出 */
    for (int i = 0; i < 150 && s_task; i++) vTaskDelay(pdMS_TO_TICKS(10));
    if (s_sock >= 0) {
        close(s_sock);
        s_sock = -1;
    }
    s_connected = false;
}

bool xz_ws_connected(void)
{
    return s_connected && s_sock >= 0;
}

int xz_ws_send_text(const char *text)
{
    if (!text) return -1;
    return send_frame(0x1, (const uint8_t *)text, strlen(text));
}

int xz_ws_send_binary(const void *data, size_t len)
{
    if (!data || !len) return -1;
    return send_frame(0x2, (const uint8_t *)data, len);
}
