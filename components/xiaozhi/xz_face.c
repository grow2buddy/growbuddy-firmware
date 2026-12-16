#include "xz_face.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"

static const char *TAG = "xz_face";

#define FACE_W 120
#define FACE_H 120
/* 120 像素宽按 1bpp 是 15 字节/行；留出对齐余量，实际 stride 由 LVGL 给 */
#define FACE_BUF_BYTES (64 * (FACE_H + 4))
/* LVGL 的索引色（I1/I2/I4/I8）把调色板放在 draw_buf->data 的开头，
 * 像素数据从 data + paletteSize*4 开始；I1 是 2 项 → 8 字节。
 * 踩过一次坑：不带这 8 字节前缀时，我们的像素会把调色板覆盖成乱码，屏幕一片白。 */
#define FACE_PALETTE_BYTES (2 * 4)

static lv_obj_t *s_canvas = nullptr;
static lv_timer_t *s_blinkTimer = nullptr;
static lv_timer_t *s_blinkEnd = nullptr;
static uint8_t s_bits[FACE_PALETTE_BYTES + FACE_BUF_BYTES] __attribute__((aligned(4)));
static uint8_t *s_pix = s_bits + FACE_PALETTE_BYTES; /* 像素区起点 */
static uint32_t s_stride = 0;
static xz_ui_state_t s_state = XZ_UI_OFFLINE;
static bool s_painted = false;
static bool s_blink = false;
static bool s_logged = false;

/* ---------- 位图原语：1 = 白（背景），0 = 黑（笔画） ---------- */

static inline void clear_all(void)
{
    memset(s_pix, 0xFF, FACE_BUF_BYTES);
}

static inline void ink(int x, int y)
{
    if (x < 0 || y < 0 || x >= FACE_W || y >= FACE_H) return;
    uint8_t *p = s_pix + (uint32_t)y * s_stride + (uint32_t)(x >> 3);
    *p &= (uint8_t)~(0x80u >> (x & 7));
}

static void fill_rect(int x0, int y0, int x1, int y1)
{
    for (int y = y0; y <= y1; y++) {
        for (int x = x0; x <= x1; x++) ink(x, y);
    }
}

static void line(int x0, int y0, int x1, int y1, int t)
{
    /* Bresenham + 以点为中心的方块笔刷，t=1 是 1px、t=3 是常见笔画 */
    const int dx = abs(x1 - x0);
    const int dy = -abs(y1 - y0);
    const int sx = x0 < x1 ? 1 : -1;
    const int sy = y0 < y1 ? 1 : -1;
    int err = dx + dy;
    const int r = t / 2;
    for (;;) {
        if (t <= 1) {
            ink(x0, y0);
        } else {
            fill_rect(x0 - r, y0 - r, x0 + r, y0 + r);
        }
        if (x0 == x1 && y0 == y1) break;
        const int e2 = 2 * err;
        if (e2 >= dy) {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx) {
            err += dx;
            y0 += sy;
        }
    }
}

static void disc(int cx, int cy, int r)
{
    for (int y = -r; y <= r; y++) {
        for (int x = -r; x <= r; x++) {
            if (x * x + y * y <= r * r) ink(cx + x, cy + y);
        }
    }
}

static void ring(int cx, int cy, int r, int t)
{
    /* 内外半径之间的环；t 是笔画厚度 */
    const int ri = r - t;
    const int ro = r;
    for (int y = -ro; y <= ro; y++) {
        for (int x = -ro; x <= ro; x++) {
            const int d = x * x + y * y;
            if (d <= ro * ro && d >= ri * ri) ink(cx + x, cy + y);
        }
    }
}

/* 角度按「0°=右、90°=下、180°=左、270°=上」，和屏幕坐标一致 */
static void arc(int cx, int cy, int r, int t, int a0, int a1)
{
    for (int a = a0; a <= a1; a++) {
        const float rad = (float)a * 3.14159265f / 180.0f;
        const int x = cx + (int)lroundf((float)r * cosf(rad));
        const int y = cy + (int)lroundf((float)r * sinf(rad));
        if (t <= 1) {
            ink(x, y);
        } else {
            const int rr = t / 2;
            fill_rect(x - rr, y - rr, x + rr, y + rr);
        }
    }
}

static void ellipse(int cx, int cy, int rx, int ry)
{
    for (int y = -ry; y <= ry; y++) {
        for (int x = -rx; x <= rx; x++) {
            if ((x * x) * ry * ry + (y * y) * rx * rx <= rx * rx * ry * ry) ink(cx + x, cy + y);
        }
    }
}

/* ---------- 各组件的画法 ---------- */

#define CX 60
#define CY 58
#define R_FACE 48

static void draw_head(void)
{
    ring(CX, CY, R_FACE, 3);
}

static void draw_waves(void)
{
    /* 头两侧的声波弧：放在脸环左右的“耳朵”位置，而不是头顶——
     * 头顶会看成多长了一缕头发。角度 180° 是正左、0° 是正右。 */
    arc(CX, CY, R_FACE + 5, 2, 155, 205);
    arc(CX, CY, R_FACE + 10, 2, 162, 198);
    arc(CX, CY, R_FACE + 5, 2, -25, 25);
    arc(CX, CY, R_FACE + 10, 2, -18, 18);
}

static void draw_eyes_dots(bool blink)
{
    if (blink) {
        line(38, 48, 50, 48, 3);
        line(70, 48, 82, 48, 3);
        return;
    }
    disc(44, 48, 4);
    disc(76, 48, 4);
}

static void draw_face(xz_ui_state_t state, bool blink)
{
    clear_all();
    draw_head();

    switch (state) {
    case XZ_UI_HAPPY: {
        /* 弯眼：∩ 形（上半圈） */
        arc(44, 52, 7, 3, 200, 340);
        arc(76, 52, 7, 3, 200, 340);
        /* 笑嘴：下半圈 */
        arc(CX, 74, 22, 3, 25, 155);
        break;
    }
    case XZ_UI_LISTENING: {
        draw_eyes_dots(blink);
        ring(CX, 80, 7, 3); /* 小圆嘴，像在认真听 */
        draw_waves();
        break;
    }
    case XZ_UI_SPEAKING: {
        draw_eyes_dots(blink);
        ellipse(CX, 80, 11, 7); /* 张嘴 */
        draw_waves();
        break;
    }
    case XZ_UI_THINKING: {
        /* 一只眼闭着、一只睁着；嘴歪向一边；右上角三个点 */
        if (blink) {
            line(38, 48, 50, 48, 3);
        } else {
            disc(44, 48, 4);
        }
        line(70, 50, 82, 50, 3);
        line(52, 82, 68, 78, 3);
        disc(96, 26, 2);
        disc(102, 18, 2);
        disc(108, 10, 2);
        break;
    }
    case XZ_UI_SLEEP: {
        /* 闭眼 + 小嘴 + 右上角一个 z */
        line(38, 50, 50, 50, 3);
        line(70, 50, 82, 50, 3);
        line(56, 80, 66, 80, 2);
        line(92, 14, 104, 14, 2);
        line(104, 14, 92, 28, 2);
        line(92, 28, 104, 28, 2);
        break;
    }
    case XZ_UI_OFFLINE: {
        /* 叉眼 + 撇嘴 */
        line(38, 42, 50, 54, 3);
        line(50, 42, 38, 54, 3);
        line(70, 42, 82, 54, 3);
        line(82, 42, 70, 54, 3);
        arc(CX, 92, 18, 3, 200, 340);
        break;
    }
    case XZ_UI_NEUTRAL:
    default: {
        draw_eyes_dots(blink);
        line(50, 80, 70, 80, 3);
        break;
    }
    }

    if (s_canvas) lv_obj_invalidate(s_canvas);
    s_painted = true;
    if (!s_logged) {
        /* 只打一次：确认位图里真的有黑像素（不是整片白） */
        s_logged = true;
        int black = 0;
        for (uint32_t i = 0; i < s_stride * FACE_H; i++) {
            black += 8 - __builtin_popcount((unsigned)s_pix[i]);
        }
        ESP_LOGI(TAG, "state=%d ink=%d px", (int)state, black);
    }
}

/* ---------- 眨眼：只对“圆点眼”的状态生效 ---------- */

static void blink_end_cb(lv_timer_t *timer)
{
    (void)timer;
    s_blink = false;
    draw_face(s_state, false);
    if (s_blinkEnd) {
        lv_timer_delete(s_blinkEnd);
        s_blinkEnd = nullptr;
    }
}

static bool eyes_blinkable(xz_ui_state_t state)
{
    return state == XZ_UI_NEUTRAL || state == XZ_UI_LISTENING || state == XZ_UI_SPEAKING;
}

static void blink_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    if (s_blink || !eyes_blinkable(s_state)) return;
    s_blink = true;
    draw_face(s_state, true);
    if (!s_blinkEnd) s_blinkEnd = lv_timer_create(blink_end_cb, 110, nullptr);
}

void xz_face_mount(lv_obj_t *parent, int x, int y)
{
    if (!parent) return;
    if (s_canvas) xz_face_unmount();

    s_stride = lv_draw_buf_width_to_stride(FACE_W, LV_COLOR_FORMAT_I1);
    if (s_stride == 0 || s_stride * FACE_H > FACE_BUF_BYTES) {
        ESP_LOGE(TAG, "bad stride %u for %dx%d", (unsigned)s_stride, FACE_W, FACE_H);
        return;
    }

    s_canvas = lv_canvas_create(parent);
    lv_obj_set_pos(s_canvas, x, y);
    lv_obj_set_size(s_canvas, FACE_W, FACE_H);
    lv_obj_set_style_border_width(s_canvas, 0, 0);
    lv_obj_set_style_pad_all(s_canvas, 0, 0);
    lv_obj_clear_flag(s_canvas, LV_OBJ_FLAG_SCROLLABLE);
    lv_canvas_set_buffer(s_canvas, s_bits, FACE_W, FACE_H, LV_COLOR_FORMAT_I1);
    /* I1 只有两个索引：0 画成黑（笔画），1 画成白（底） */
    lv_canvas_set_palette(s_canvas, 0, lv_color_to_32(lv_color_black(), LV_OPA_COVER));
    lv_canvas_set_palette(s_canvas, 1, lv_color_to_32(lv_color_white(), LV_OPA_COVER));

    s_painted = false;
    s_blink = false;
    draw_face(s_state, false);
    s_blinkTimer = lv_timer_create(blink_timer_cb, 3200, nullptr);
    ESP_LOGI(TAG, "mounted %dx%d stride=%u", FACE_W, FACE_H, (unsigned)s_stride);
}

void xz_face_unmount(void)
{
    if (s_blinkTimer) {
        lv_timer_delete(s_blinkTimer);
        s_blinkTimer = nullptr;
    }
    if (s_blinkEnd) {
        lv_timer_delete(s_blinkEnd);
        s_blinkEnd = nullptr;
    }
    if (s_canvas) lv_obj_delete(s_canvas);
    s_canvas = nullptr;
    s_painted = false;
    ESP_LOGI(TAG, "unmounted");
}

void xz_face_set(xz_ui_state_t state)
{
    if (state == s_state && s_painted) return;
    s_state = state;
    s_blink = false;
    if (s_blinkEnd) {
        lv_timer_delete(s_blinkEnd);
        s_blinkEnd = nullptr;
    }
    if (!s_canvas) return;
    draw_face(state, false);
}
