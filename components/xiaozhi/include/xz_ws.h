#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 极简 WebSocket 客户端（RFC 6455，只做本方案要用的部分）。
 *
 * 为什么不引 esp_websocket_client：IDF v6 里它不是内置组件，要走组件仓库下载；
 * 而小芽只需要「文本帧 + 二进制帧 + ping/pong + close」四件事，
 * 自写一份 300 行以内、可控、可断点打日志，比多一个外部依赖更适合台架调试。
 *
 * 线程模型：open() 起一个接收任务，内部循环「连上 → 收帧 → 断开 → 2 秒后重连」。
 * 发送可以被任意任务调用（内部互斥），接收回调在接收任务里执行，禁止在回调里阻塞太久。 */

typedef struct {
    /** 收到对端关闭或本端断开（重连前也会回调一次 false）。 */
    void (*on_link)(bool connected);
    /** 文本帧（已补 '\0'，缓冲区随帧长度分配，回调后失效）。 */
    void (*on_text)(const char *text, size_t len);
    /** 二进制帧（PCM 等），回调后失效。 */
    void (*on_binary)(const uint8_t *data, size_t len);
} xz_ws_handlers_t;

/** 连接 ws://host:port/path；path 里可以自带 query（如 "/?token=abc"）。 */
esp_err_t xz_ws_open(const char *host, uint16_t port, const char *path, const xz_ws_handlers_t *handlers);
/** 停止接收任务并断开，最多等 1 秒。 */
void xz_ws_close(void);
bool xz_ws_connected(void);

/** 发送文本帧，返回写入字节数（<0 失败）。 */
int xz_ws_send_text(const char *text);
/** 发送二进制帧，返回写入字节数（<0 失败）。 */
int xz_ws_send_binary(const void *data, size_t len);

#ifdef __cplusplus
}
#endif
