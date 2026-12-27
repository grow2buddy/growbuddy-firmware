#include "gb_text.h"

#include <string.h>

#include "esp_log.h"

static const char *TAG = "gb_text";

/* 上一次丢字个数：同一个 emoji 常驻在屏上时不要每秒刷一条日志 */
static int s_lastDropped = 0;

const char *gb_text_safe(const char *utf8, const lv_font_t *font, char *out, size_t out_cap)
{
    if (!utf8) return "";
    if (!font || !out || out_cap < 2) return utf8;

    size_t used = 0;
    int dropped = 0;
    const unsigned char *p = reinterpret_cast<const unsigned char *>(utf8);
    while (*p) {
        unsigned cp = 0;
        int extra = 0;
        if (*p < 0x80) {
            cp = *p;
        } else if ((*p & 0xE0) == 0xC0) {
            cp = *p & 0x1F;
            extra = 1;
        } else if ((*p & 0xF0) == 0xE0) {
            cp = *p & 0x0F;
            extra = 2;
        } else if ((*p & 0xF8) == 0xF0) {
            cp = *p & 0x07;
            extra = 3;
        } else {
            p++;  /* 孤立续字节：丢一个字节重来 */
            continue;
        }
        bool complete = true;
        for (int i = 1; i <= extra; i++) {
            if ((p[i] & 0xC0) != 0x80) {
                complete = false;  /* 多字节序列被截断（缓冲区正好切在中间） */
                break;
            }
            cp = (cp << 6) | (p[i] & 0x3F);
        }
        if (!complete) {
            p++;
            continue;
        }
        const size_t adv = static_cast<size_t>(extra) + 1;
        bool drawable = (cp == '\n') || (cp == '\t');
        if (!drawable) {
            lv_font_glyph_dsc_t dsc;
            drawable = lv_font_get_glyph_dsc(font, &dsc, cp, 0);
        }
        if (drawable && used + adv + 1 <= out_cap) {
            memcpy(out + used, p, adv);
            used += adv;
        } else if (!drawable) {
            dropped++;
        }
        p += adv;
    }
    out[used] = '\0';
    if (dropped != s_lastDropped) {
        if (dropped > 0) {
            ESP_LOGI(TAG, "skip %d char(s) with no glyph in %.10s...", dropped, utf8);
        }
        s_lastDropped = dropped;
    }
    return out;
}
