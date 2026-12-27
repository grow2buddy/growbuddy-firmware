#include "gb_terminal.h"

#include <stdio.h>
#include <string.h>

#include "bsp/esp-bsp.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "gb_model.h"
#include "gb_net.h"
#include "gb_text.h"
#include "gb_voice.h"
#include "lvgl.h"

LV_FONT_DECLARE(gb_font_16)
LV_FONT_DECLARE(gb_font_20)

static const char *TAG = "gb_ui";

static lv_obj_t *s_root = nullptr;
static lv_obj_t *s_ampm = nullptr;
static lv_obj_t *s_clock = nullptr;
static lv_obj_t *s_date = nullptr;
static lv_obj_t *s_weatherIcon = nullptr;
static lv_obj_t *s_iconSun = nullptr;
static lv_obj_t *s_iconCloud = nullptr;
static lv_obj_t *s_iconRain = nullptr;
static lv_obj_t *s_iconSnow = nullptr;
static lv_obj_t *s_iconDash = nullptr;
static lv_obj_t *s_weatherTemp = nullptr;
static lv_obj_t *s_weatherText = nullptr;
static lv_obj_t *s_weatherCity = nullptr;
/* 孩子 Tab：每个孩子一个可点的标签页，当前孩子反白 */
static lv_obj_t *s_tabs[GB_MAX_CHILDREN] = {};
static lv_obj_t *s_tabText[GB_MAX_CHILDREN] = {};
static int s_tabShown = -1;
static char s_tabNames[GB_MAX_CHILDREN][32] = {};
static lv_obj_t *s_linkDot = nullptr;
static lv_obj_t *s_linkLabel = nullptr;
static lv_obj_t *s_battery = nullptr;
static lv_obj_t *s_money = nullptr;
static lv_obj_t *s_medals = nullptr;
static lv_obj_t *s_indoor = nullptr;
static lv_obj_t *s_quote = nullptr;
static lv_obj_t *s_quoteSource = nullptr;

static lv_obj_t *s_overlay = nullptr;
static lv_obj_t *s_overlayTime = nullptr;
static lv_obj_t *s_overlayTag = nullptr;
static lv_obj_t *s_overlayText = nullptr;
static lv_obj_t *s_overlaySnooze = nullptr;
static lv_obj_t *s_overlayOk = nullptr;

static void (*s_launch)(int) = nullptr;
static bool s_overlayActive = false;
static int s_overlayReminder = -1;
static char s_overlayReminderId[40] = {};
static int64_t s_overlayShownMs = 0;
static int64_t s_overlayAutoCloseMs = 0;
static char s_pendingIds[GB_MAX_REMINDERS][40];
static int s_pendingCount = 0;
static int64_t s_pendingAtMs = 0;

static int64_t s_lastSensorMs = -30000;
static int64_t s_lastBatteryMs = -60000;
static int s_lastTemp = -999;
static int s_lastHum = -1;
static int s_lastBattery = -2;
static uint32_t s_lastMinute = 0xffffffff;
static char s_lastDate[32] = {};
static char s_lastQuote[160] = {};
static char s_lastSource[96] = {};

static int64_t now_ms(void)
{
    return (int64_t)esp_timer_get_time() / 1000;
}

static void copy_str(char *dst, size_t len, const char *src)
{
    if (!dst || len == 0) return;
    snprintf(dst, len, "%s", src ? src : "");
}

static void plain(lv_obj_t *obj)
{
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_set_style_bg_color(obj, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
}

static lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *obj = lv_obj_create(parent);
    plain(obj);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    return obj;
}

static lv_obj_t *label(lv_obj_t *parent, const char *text, const lv_font_t *font,
                       int x, int y, int w, int h)
{
    lv_obj_t *obj = lv_label_create(parent);
    plain(obj);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_set_style_text_font(obj, font, 0);
    lv_obj_set_style_text_color(obj, lv_color_black(), 0);
    lv_label_set_text(obj, text);
    lv_obj_set_pos(obj, x, y);
    if (w > 0) lv_obj_set_width(obj, w);
    if (h > 0) lv_obj_set_height(obj, h);
    return obj;
}

static void style_border(lv_obj_t *obj, int width)
{
    lv_obj_set_style_border_width(obj, width, 0);
    lv_obj_set_style_border_color(obj, lv_color_black(), 0);
    lv_obj_set_style_border_opa(obj, LV_OPA_COVER, 0);
}

/* 1px 细线：只做视觉分区，不包围内容，避免“框线风”。 */
static void hline(lv_obj_t *parent, int x, int y, int w)
{
    lv_obj_t *l = box(parent, x, y, w, 1);
    lv_obj_set_style_bg_color(l, lv_color_black(), 0);
}

static void vline(lv_obj_t *parent, int x, int y, int h)
{
    lv_obj_t *l = box(parent, x, y, 1, h);
    lv_obj_set_style_bg_color(l, lv_color_black(), 0);
}

static void icon_photo(lv_obj_t *parent, int x, int y)
{
    lv_obj_t *frame = box(parent, x, y, 36, 26);
    style_border(frame, 2);
    lv_obj_t *sun = box(frame, 5, 4, 6, 6);
    lv_obj_set_style_radius(sun, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(sun, lv_color_black(), 0);
    static lv_point_precise_t points[] = {{4, 21}, {13, 10}, {21, 17}, {27, 12}, {33, 21}};
    lv_obj_t *line = lv_line_create(frame);
    lv_line_set_points(line, points, 5);
    lv_obj_set_style_line_color(line, lv_color_black(), 0);
    lv_obj_set_style_line_width(line, 2, 0);
    lv_obj_set_style_line_rounded(line, false, 0);
}

static void icon_settings(lv_obj_t *parent, int x, int y)
{
    for (int i = 0; i < 3; i++) {
        lv_obj_t *bar = box(parent, x + 2, y + 5 + i * 9, 32, 2);
        lv_obj_set_style_bg_color(bar, lv_color_black(), 0);
        lv_obj_t *knob = box(parent, x + 4 + i * 10, y + 1 + i * 9, 8, 8);
        style_border(knob, 2);
    }
}

/* 「小芽」磁贴图标：一根茎 + 两片叶，沿用同一套线/圆角方块拼法，
 * 与照片/设置图标的粗细、留白一致（单色屏不做渐变与抗锯齿）。 */
static void icon_sprout(lv_obj_t *parent, int x, int y)
{
    vline(parent, x + 18, y + 13, 13);
    lv_obj_t *left = box(parent, x + 4, y + 9, 13, 9);
    lv_obj_set_style_radius(left, 5, 0);
    lv_obj_set_style_bg_color(left, lv_color_black(), 0);
    lv_obj_t *right = box(parent, x + 19, y + 4, 13, 9);
    lv_obj_set_style_radius(right, 5, 0);
    lv_obj_set_style_bg_color(right, lv_color_black(), 0);
}

static lv_obj_t *transparent_box(lv_obj_t *parent, int x, int y, int w, int h)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_set_style_pad_all(obj, 0, 0);
    lv_obj_set_style_border_width(obj, 0, 0);
    lv_obj_set_style_radius(obj, 0, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    return obj;
}

static void shape_dot(lv_obj_t *parent, int x, int y, int size)
{
    lv_obj_t *dot = box(parent, x, y, size, size);
    lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dot, lv_color_black(), 0);
}

static void shape_line(lv_obj_t *parent, int x1, int y1, int x2, int y2)
{
    lv_point_precise_t *points =
        (lv_point_precise_t *)lv_malloc(sizeof(lv_point_precise_t) * 2);
    if (!points) return;
    points[0].x = x1;
    points[0].y = y1;
    points[1].x = x2;
    points[1].y = y2;
    lv_obj_t *line = lv_line_create(parent);
    lv_line_set_points(line, points, 2);
    lv_obj_set_style_line_color(line, lv_color_black(), 0);
    lv_obj_set_style_line_width(line, 2, 0);
    lv_obj_set_style_line_rounded(line, false, 0);
}

/* 24x24 单色天气图标；不用网络图片，断网也能画。 */
static lv_obj_t *make_icon_sun(lv_obj_t *parent)
{
    lv_obj_t *group = transparent_box(parent, 0, 0, 24, 24);
    shape_dot(group, 7, 7, 10);
    shape_line(group, 12, 1, 12, 4);
    shape_line(group, 12, 20, 12, 23);
    shape_line(group, 1, 12, 4, 12);
    shape_line(group, 20, 12, 23, 12);
    shape_line(group, 4, 4, 6, 6);
    shape_line(group, 18, 4, 20, 6);
    shape_line(group, 4, 20, 6, 18);
    shape_line(group, 18, 20, 20, 18);
    return group;
}

static lv_obj_t *make_icon_cloud(lv_obj_t *parent, int y)
{
    lv_obj_t *group = transparent_box(parent, 0, y, 24, 18);
    shape_dot(group, 3, 7, 9);
    shape_dot(group, 9, 3, 10);
    shape_dot(group, 14, 7, 8);
    lv_obj_t *base = box(group, 3, 12, 19, 5);
    lv_obj_set_style_radius(base, 3, 0);
    lv_obj_set_style_bg_color(base, lv_color_black(), 0);
    return group;
}

static lv_obj_t *make_icon_rain(lv_obj_t *parent)
{
    lv_obj_t *group = transparent_box(parent, 0, 0, 24, 24);
    make_icon_cloud(group, 0);
    shape_line(group, 7, 18, 5, 22);
    shape_line(group, 12, 18, 10, 22);
    shape_line(group, 17, 18, 15, 22);
    return group;
}

static lv_obj_t *make_icon_snow(lv_obj_t *parent)
{
    lv_obj_t *group = transparent_box(parent, 0, 0, 24, 24);
    make_icon_cloud(group, 0);
    shape_dot(group, 5, 18, 3);
    shape_dot(group, 11, 20, 3);
    shape_dot(group, 17, 18, 3);
    return group;
}

static void weather_icon_build(lv_obj_t *parent)
{
    s_iconSun = make_icon_sun(parent);
    s_iconCloud = make_icon_cloud(parent, 3);
    s_iconRain = make_icon_rain(parent);
    s_iconSnow = make_icon_snow(parent);
    s_iconDash = transparent_box(parent, 0, 0, 24, 24);
    shape_line(s_iconDash, 5, 12, 19, 12);
    lv_obj_add_flag(s_iconSun, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_iconCloud, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_iconRain, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_iconSnow, LV_OBJ_FLAG_HIDDEN);
}

static void weather_icon_set(bool ok, const char *text)
{
    if (!s_iconSun) return;
    lv_obj_add_flag(s_iconSun, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_iconCloud, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_iconRain, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_iconSnow, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_iconDash, LV_OBJ_FLAG_HIDDEN);
    if (!ok || !text || !text[0]) {
        lv_obj_clear_flag(s_iconDash, LV_OBJ_FLAG_HIDDEN);
        return;
    }
    if (strstr(text, "雪")) lv_obj_clear_flag(s_iconSnow, LV_OBJ_FLAG_HIDDEN);
    else if (strstr(text, "雨") || strstr(text, "雷")) lv_obj_clear_flag(s_iconRain, LV_OBJ_FLAG_HIDDEN);
    else if (strstr(text, "云") || strstr(text, "阴") || strstr(text, "雾") || strstr(text, "霾"))
        lv_obj_clear_flag(s_iconCloud, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_clear_flag(s_iconSun, LV_OBJ_FLAG_HIDDEN);
}

static void dock_cb(lv_event_t *event)
{
    int which = (int)(intptr_t)lv_event_get_user_data(event);
    if (s_launch) s_launch(which);
}

static void dock(lv_obj_t *parent, int x, const char *text, int which)
{
    lv_obj_t *btn = transparent_box(parent, x, 226, 120, 70);
    lv_obj_add_flag(btn, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(btn, dock_cb, LV_EVENT_CLICKED, (void *)(intptr_t)which);
    if (which == 0) icon_photo(btn, 42, 4);
    else if (which == 1) icon_settings(btn, 43, 3);
    else icon_sprout(btn, 42, 2);
    lv_obj_t *name = label(btn, text, &gb_font_16, 0, 38, 120, 20);
    lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
}

static void child_cb(lv_event_t *event)
{
    int index = (int)(intptr_t)lv_event_get_user_data(event);
    gb_terminal_select_child(index);
}

static void link_cb(lv_event_t *event)
{
    (void)event;
    gb_terminal_launch(1);
}

/* 调试用：把 LVGL 顶层对象树打到串口，定位越界/多余绘制的对象。 */
static void dump_obj(lv_obj_t *obj, int depth)
{
    if (!obj || depth > 4) return;
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    const char *kind = "obj";
    const char *text = "";
    if (lv_obj_check_type(obj, &lv_label_class)) {
        kind = "label";
        text = lv_label_get_text(obj);
    } else if (lv_obj_check_type(obj, &lv_obj_class)) {
        kind = "box";
    }
    ESP_LOGI(TAG, "OBJ %*s%d/%s p=%p (%d,%d %dx%d) hidden=%d t=%.12s",
             depth * 2, "", depth, kind, (void *)obj,
             (int)a.x1, (int)a.y1,
             (int)lv_area_get_width(&a), (int)lv_area_get_height(&a),
             (int)lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN), text);
    uint32_t n = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < n && i < 40; i++) {
        dump_obj(lv_obj_get_child(obj, i), depth + 1);
    }
}

void gb_ui_dump_tree(void)
{
    ESP_LOGI(TAG, "--- obj tree begin ---");
    dump_obj(lv_layer_top(), 0);
    dump_obj(lv_layer_sys(), 0);
    dump_obj(lv_screen_active(), 0);
    ESP_LOGI(TAG, "--- obj tree end ---");
}

static void create_dashboard(lv_obj_t *parent)
{
    s_root = box(parent, 0, 0, 400, 300);
    lv_obj_set_style_bg_color(s_root, lv_color_white(), 0);

    // 左列：上午 / 时间 / 日期
    s_ampm = label(s_root, "上午", &gb_font_16, 14, 2, 60, 18);
    s_clock = label(s_root, "--:--", &lv_font_montserrat_48, 12, 16, 152, 52);
    s_date = label(s_root, "--", &gb_font_16, 14, 68, 180, 18);

    // 顶部右侧：孩子 Tab（每个孩子一页，点哪个看哪个，当前反白）
    for (int i = 0; i < GB_MAX_CHILDREN; i++) {
        lv_obj_t *tab = box(s_root, 176, 2, 60, 24);
        style_border(tab, 1);
        lv_obj_add_flag(tab, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_add_event_cb(tab, child_cb, LV_EVENT_CLICKED, (void *)(intptr_t)i);
        lv_obj_add_flag(tab, LV_OBJ_FLAG_HIDDEN);
        s_tabText[i] = label(tab, "", &gb_font_16, 0, 2, 60, 20);
        lv_label_set_long_mode(s_tabText[i], LV_LABEL_LONG_CLIP);
        lv_obj_set_style_text_align(s_tabText[i], LV_TEXT_ALIGN_CENTER, 0);
        s_tabs[i] = tab;
    }

    // 天气：图标 + 温度 + 城市 + 现象
    s_weatherIcon = transparent_box(s_root, 176, 30, 24, 24);
    weather_icon_build(s_weatherIcon);
    s_weatherTemp = label(s_root, "--", &lv_font_montserrat_24, 206, 26, 64, 28);
    s_weatherCity = label(s_root, "", &gb_font_16, 176, 58, 44, 18);
    s_weatherText = label(s_root, "", &gb_font_16, 222, 58, 76, 18);

    // 连接状态 + 电量（右上角，压在天气右侧）
    s_linkDot = box(s_root, 300, 32, 8, 8);
    lv_obj_set_style_radius(s_linkDot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(s_linkDot, lv_color_black(), 0);
    s_linkLabel = label(s_root, "没联网", &gb_font_16, 306, 28, 82, 18);
    lv_obj_add_flag(s_linkLabel, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_linkLabel, link_cb, LV_EVENT_CLICKED, nullptr);

    s_battery = label(s_root, "电量 --", &gb_font_16, 300, 50, 88, 18);

    // 两条 1px 细线分区（不用包围式边框）
    hline(s_root, 12, 88, 376);
    hline(s_root, 12, 168, 376);

    // 三项指标：小标签 + 大数值，竖向细线分列
    label(s_root, "零钱", &gb_font_16, 14, 96, 80, 18);
    s_money = label(s_root, "0.00 元", &gb_font_20, 14, 116, 122, 26);
    label(s_root, "勋章", &gb_font_16, 158, 96, 80, 18);
    s_medals = label(s_root, "0 枚", &gb_font_20, 158, 116, 88, 26);
    label(s_root, "温湿度", &gb_font_16, 266, 96, 80, 18);
    s_indoor = label(s_root, "--", &gb_font_20, 266, 116, 116, 26);
    vline(s_root, 142, 94, 64);
    vline(s_root, 254, 94, 64);

    // 每日格言：正文 + 右下出处
    s_quote = label(s_root, "学而时习之，不亦说乎？", &gb_font_16, 20, 174, 368, 36);
    lv_label_set_long_mode(s_quote, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_line_space(s_quote, 2, 0);
    s_quoteSource = label(s_root, "孔子 · 论语·学而", &gb_font_16, 20, 196, 356, 18);
    lv_obj_set_style_text_align(s_quoteSource, LV_TEXT_ALIGN_RIGHT, 0);

    dock(s_root, 20, "照片", 0);
    dock(s_root, 140, "小芽", 2);
    dock(s_root, 260, "设置", 1);
}

static void overlay_hide(void)
{
    if (!s_overlay) return;
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
    s_overlayActive = false;
    s_overlayReminder = -1;
    s_overlayReminderId[0] = '\0';
}

static int find_reminder_index(const char *id)
{
    if (!id || !id[0]) return -1;
    for (int i = 0; i < g_model.reminderCount; i++) {
        if (!strcmp(g_model.reminders[i].id, id)) return i;
    }
    return -1;
}

static void show_reminder(int index, bool snoozed)
{
    gb_reminder_t reminder = {};
    gb_model_lock();
    if (index < 0 || index >= g_model.reminderCount) {
        gb_model_unlock();
        return;
    }
    reminder = g_model.reminders[index];
    gb_model_unlock();

    struct tm tm;
    gb_model_lock();
    bool timeOk = gb_model_now(&tm);
    bool quiet = false;
    if (timeOk) {
        int minute = tm.tm_hour * 60 + tm.tm_min;
        quiet = minute >= 21 * 60 + 30 || minute < 7 * 60;
    }
    gb_model_unlock();

    char clock[16] = "--:--";
    if (timeOk) {
        int hour = tm.tm_hour % 12;
        if (hour == 0) hour = 12;
        snprintf(clock, sizeof(clock), "%d:%02d", hour, tm.tm_min);
    }
    lv_label_set_text(s_overlayTime, clock);
    lv_label_set_text(s_overlayTag, snoozed ? "稍后提醒" : "提醒");
    /* 提醒文案是家长自己填的，可能带字库没有的字（生僻字/emoji），剔掉再画 */
    static char overlaySafe[sizeof(reminder.text) + 8];
    lv_label_set_text(s_overlayText, gb_text_safe(reminder.text, &gb_font_20, overlaySafe, sizeof(overlaySafe)));
    lv_obj_clear_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);
    lv_obj_move_foreground(s_overlay);
    s_overlayActive = true;
    s_overlayReminder = index;
    copy_str(s_overlayReminderId, sizeof(s_overlayReminderId), reminder.id);
    s_overlayShownMs = now_ms();
    s_overlayAutoCloseMs = quiet ? 30000 : 300000;

    if (quiet || !reminder.voice) return;
    gb_clip_id_t clip = gb_clip_from_text(reminder.clip);
    if (clip != GB_CLIP_NONE) {
        gb_voice_play_clip(clip);
    } else if (!strcmp(reminder.clip, "custom")) {
        gb_model_lock();
        bool online = g_model.snapshot.bridgeOnline;
        gb_model_unlock();
        if (online) gb_net_request_voice(reminder.text);
        else gb_voice_beep();
    }
}

static void queue_reminder(int index)
{
    gb_model_lock();
    if (index < 0 || index >= g_model.reminderCount) {
        gb_model_unlock();
        return;
    }
    const char *id = g_model.reminders[index].id;
    for (int i = 0; i < s_pendingCount; i++) {
        if (!strcmp(s_pendingIds[i], id)) {
            gb_model_unlock();
            return;
        }
    }
    if (s_pendingCount < GB_MAX_REMINDERS) {
        copy_str(s_pendingIds[s_pendingCount++], sizeof(s_pendingIds[0]), id);
        if (s_pendingCount == 1) s_pendingAtMs = now_ms() + 30000;
    }
    gb_model_unlock();
}

static void remove_snooze_at(int index)
{
    gb_model_lock();
    if (index >= 0 && index < g_model.snoozeCount) {
        for (int i = index; i < g_model.snoozeCount - 1; i++) {
            g_model.snooze[i] = g_model.snooze[i + 1];
        }
        g_model.snoozeCount--;
        gb_store_save_snooze();
    }
    gb_model_unlock();
}

static void add_snooze(int index)
{
    if (index < 0) return;
    gb_model_lock();
    int found = -1;
    for (int i = 0; i < g_model.snoozeCount; i++) {
        if (g_model.snooze[i].reminder == index && !strcmp(g_model.snooze[i].date, g_model.today)) {
            found = i;
        }
    }
    if (found >= 0 && g_model.snooze[found].count >= 3) {
        gb_model_unlock();
        return;
    }
    struct tm tm;
    bool timeOk = gb_model_now(&tm);
    if (!timeOk) {
        gb_model_unlock();
        return;
    }
    int total = tm.tm_hour * 60 + tm.tm_min + 10;
    if (total >= 24 * 60) {
        total -= 24 * 60;
        tm.tm_mday++;
        mktime(&tm); // 让 libc 归一化跨天日期
    }
    char dueDate[GB_DATE_LEN];
    gb_model_date(&tm, dueDate);
    if (found < 0) {
        if (g_model.snoozeCount >= GB_MAX_SNOOZE) {
            gb_model_unlock();
            return;
        }
        found = g_model.snoozeCount++;
        memset(&g_model.snooze[found], 0, sizeof(gb_snooze_t));
        g_model.snooze[found].reminder = index;
    }
    copy_str(g_model.snooze[found].date, sizeof(g_model.snooze[found].date), dueDate);
    g_model.snooze[found].minute = (uint16_t)total;
    g_model.snooze[found].count++;
    gb_store_save_snooze();
    gb_model_unlock();
}

void gb_terminal_reminder_action(bool snooze)
{
    if (!s_overlayActive) return;
    gb_model_lock();
    int index = find_reminder_index(s_overlayReminderId);
    gb_model_unlock();
    if (index < 0) index = s_overlayReminder;
    if (snooze) add_snooze(index);
    overlay_hide();
    if (s_pendingCount > 0) s_pendingAtMs = now_ms() + 30000;
}

void gb_terminal_voice_test(void)
{
    gb_voice_play_clip(GB_CLIP_HOMEWORK);
}

static void snooze_cb(lv_event_t *event)
{
    (void)event;
    gb_terminal_reminder_action(true);
}

static void ok_cb(lv_event_t *event)
{
    (void)event;
    gb_terminal_reminder_action(false);
}

static void create_overlay(void)
{
    s_overlay = lv_obj_create(lv_layer_top());
    plain(s_overlay);
    lv_obj_set_pos(s_overlay, 0, 0);
    lv_obj_set_size(s_overlay, 400, 300);
    lv_obj_set_style_border_width(s_overlay, 4, 0);
    lv_obj_set_style_border_color(s_overlay, lv_color_black(), 0);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_flag(s_overlay, LV_OBJ_FLAG_HIDDEN);

    s_overlayTime = label(s_overlay, "17:00", &lv_font_montserrat_48, 16, 12, 180, 54);
    s_overlayTag = label(s_overlay, "提醒", &gb_font_16, 296, 24, 88, 20);
    lv_obj_set_style_text_align(s_overlayTag, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_t *lineObj = box(s_overlay, 16, 80, 368, 2);
    lv_obj_set_style_bg_color(lineObj, lv_color_black(), 0);
    s_overlayText = label(s_overlay, "该写作业了", &gb_font_20, 24, 100, 352, 96);
    lv_label_set_long_mode(s_overlayText, LV_LABEL_LONG_WRAP);
    lv_obj_set_style_text_line_space(s_overlayText, 6, 0);

    s_overlaySnooze = box(s_overlay, 24, 228, 168, 48);
    style_border(s_overlaySnooze, 2);
    lv_obj_add_flag(s_overlaySnooze, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_overlaySnooze, snooze_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *snoozeLabel = label(s_overlaySnooze, "10 分钟后", &gb_font_20, 0, 12, 168, 26);
    lv_obj_set_style_text_align(snoozeLabel, LV_TEXT_ALIGN_CENTER, 0);

    s_overlayOk = box(s_overlay, 208, 228, 168, 48);
    style_border(s_overlayOk, 2);
    lv_obj_set_style_bg_color(s_overlayOk, lv_color_black(), 0);
    lv_obj_add_flag(s_overlayOk, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(s_overlayOk, ok_cb, LV_EVENT_CLICKED, nullptr);
    lv_obj_t *okLabel = label(s_overlayOk, "知道了", &gb_font_20, 0, 12, 168, 26);
    lv_obj_set_style_text_color(okLabel, lv_color_white(), 0);
    lv_obj_set_style_text_align(okLabel, LV_TEXT_ALIGN_CENTER, 0);
}

static void scan_reminders(void)
{
    struct tm tm;
    gb_model_lock();
    bool timeOk = gb_model_now(&tm);
    char today[GB_DATE_LEN];
    copy_str(today, sizeof(today), g_model.today);
    int count = g_model.reminderCount;
    gb_model_unlock();
    if (!timeOk || !today[0]) return;

    uint32_t minuteKey = (uint32_t)(tm.tm_yday * 1440 + tm.tm_hour * 60 + tm.tm_min);
    bool minuteChanged = minuteKey != s_lastMinute;
    if (!minuteChanged) return;
    s_lastMinute = minuteKey;
    int minute = tm.tm_hour * 60 + tm.tm_min;

    // 到点提醒
    for (int i = 0; i < count; i++) {
        gb_reminder_t rem;
        gb_model_lock();
        rem = g_model.reminders[i];
        gb_model_unlock();
        if (!rem.enabled || !gb_time_valid(rem.time)) continue;
        if (rem.date[0]) {
            if (strcmp(rem.date, today)) continue;
        } else if (rem.weekdays) {
            if (!(rem.weekdays & (1 << tm.tm_wday))) continue;
        }
        int due = (rem.time[0] - '0') * 600 + (rem.time[1] - '0') * 60 +
                  (rem.time[3] - '0') * 10 + (rem.time[4] - '0');
        if (due != minute) continue;
        if (!strcmp(rem.lastFired, today)) continue;
        gb_model_lock();
        copy_str(g_model.reminders[i].lastFired, sizeof(g_model.reminders[i].lastFired), today);
        gb_store_save_reminders();
        gb_model_unlock();
        if (s_overlayActive) queue_reminder(i);
        else show_reminder(i, false);
    }

    // 稍后提醒
    int snoozeCount = 0;
    gb_snooze_t snooze[GB_MAX_SNOOZE];
    gb_model_lock();
    snoozeCount = g_model.snoozeCount;
    memcpy(snooze, g_model.snooze, sizeof(snooze));
    gb_model_unlock();
    for (int i = snoozeCount - 1; i >= 0; i--) {
        if (strcmp(snooze[i].date, today)) {
            remove_snooze_at(i);
            continue;
        }
        if (minute < snooze[i].minute) continue;
        if (minute - snooze[i].minute > 5) {
            remove_snooze_at(i);
            continue;
        }
        int reminder = snooze[i].reminder;
        remove_snooze_at(i);
        if (s_overlayActive) queue_reminder(reminder);
        else show_reminder(reminder, true);
    }
}

static void format_money(int fen, char *out, size_t len)
{
    const char *sign = fen < 0 ? "-" : "";
    int value = fen < 0 ? -fen : fen;
    snprintf(out, len, "%s%d.%02d 元", sign, value / 100, value % 100);
}

static void update_dashboard(void)
{
    gb_snapshot_t snap;
    gb_model_copy_snapshot(&snap);
    struct tm tm;
    bool timeOk;
    gb_model_lock();
    timeOk = gb_model_now(&tm);
    gb_model_unlock();

    if (timeOk) {
        int hour12 = tm.tm_hour % 12;
        if (hour12 == 0) hour12 = 12;
        char clock[16];
        snprintf(clock, sizeof(clock), "%d:%02d", hour12, tm.tm_min);
        lv_label_set_text(s_clock, clock);
        lv_label_set_text(s_ampm, tm.tm_hour < 12 ? "上午" : "下午");
        static const char *weekdays[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};
        char date[32];
        snprintf(date, sizeof(date), "%s %d月%d日", weekdays[tm.tm_wday], tm.tm_mon + 1, tm.tm_mday);
        if (strcmp(date, s_lastDate)) {
            lv_label_set_text(s_date, date);
            copy_str(s_lastDate, sizeof(s_lastDate), date);
        }
    } else {
        lv_label_set_text(s_clock, "--:--");
        lv_label_set_text(s_ampm, "");
        lv_label_set_text(s_date, "--");
        s_lastDate[0] = '\0';
    }

    char money[32];
    format_money(snap.balanceFen, money, sizeof(money));
    lv_label_set_text(s_money, money);
    char medals[24];
    snprintf(medals, sizeof(medals), "%d 枚", snap.medals);
    lv_label_set_text(s_medals, medals);

    bool weatherFresh = snap.weatherOk;
    if (weatherFresh && snap.weatherAt > 0 && timeOk) {
        struct tm local = tm;
        time_t nowEpoch = mktime(&local);
        if (nowEpoch > 0 && nowEpoch - snap.weatherAt > 24 * 3600) weatherFresh = false;
    }
    if (weatherFresh) {
        char temp[16];
        snprintf(temp, sizeof(temp), "%dC", snap.weatherTemp);
        lv_label_set_text(s_weatherTemp, temp);
        /* 城市名是家长填的、现象来自天气接口，都过一遍字库（缺字就跳过，不画方块） */
        static char weatherSafe[sizeof(snap.weatherText) + 8];
        lv_label_set_text(s_weatherText,
                          gb_text_safe(snap.weatherText[0] ? snap.weatherText : "天气 --", &gb_font_16,
                                       weatherSafe, sizeof(weatherSafe)));
        static char citySafe[sizeof(snap.weatherCity) + 8];
        lv_label_set_text(s_weatherCity, gb_text_safe(snap.weatherCity, &gb_font_16, citySafe, sizeof(citySafe)));
    } else {
        lv_label_set_text(s_weatherTemp, "--");
        lv_label_set_text(s_weatherText, "天气 --");
        lv_label_set_text(s_weatherCity, "");
    }
    weather_icon_set(weatherFresh, snap.weatherText);

    /* 孩子 Tab 排布：等分 176..388，当前孩子反白；名字变了才重设文字 */
    {
        int shown = snap.childCount;
        if (shown < 0) shown = 0;
        if (shown > GB_MAX_CHILDREN) shown = GB_MAX_CHILDREN;
        int gap = 4, left = 176, span = 212;
        int w = shown > 0 ? (span - gap * (shown - 1)) / shown : span;
        if (w > 72) w = 72;
        if (w < 44) w = 44;
        bool countChanged = shown != s_tabShown;
        for (int i = 0; i < GB_MAX_CHILDREN; i++) {
            if (i >= shown) {
                lv_obj_add_flag(s_tabs[i], LV_OBJ_FLAG_HIDDEN);
                continue;
            }
            lv_obj_clear_flag(s_tabs[i], LV_OBJ_FLAG_HIDDEN);
            lv_obj_set_pos(s_tabs[i], left + i * (w + gap), 2);
            lv_obj_set_size(s_tabs[i], w, 24);
            lv_obj_set_width(s_tabText[i], w);
            if (countChanged || strcmp(s_tabNames[i], snap.childNames[i])) {
                /* 孩子名字也可能是生僻字，缺字形就跳过，别在页签上画方块 */
                static char tabNameSafe[sizeof(s_tabNames[0]) + 8];
                lv_label_set_text(s_tabText[i], gb_text_safe(snap.childNames[i], &gb_font_16, tabNameSafe,
                                                             sizeof(tabNameSafe)));
                copy_str(s_tabNames[i], sizeof(s_tabNames[i]), snap.childNames[i]);
            }
            bool active = (i == snap.childIndex);
            lv_obj_set_style_bg_opa(s_tabs[i], active ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
            lv_obj_set_style_bg_color(s_tabs[i], lv_color_black(), 0);
            lv_obj_set_style_border_width(s_tabs[i], active ? 0 : 1, 0);
            lv_obj_set_style_text_color(s_tabText[i], active ? lv_color_white() : lv_color_black(), 0);
        }
        s_tabShown = shown;
    }

    bool online = snap.bridgeOnline;
    lv_obj_set_style_bg_color(s_linkDot, online ? lv_color_black() : lv_color_white(), 0);
    lv_obj_set_style_border_width(s_linkDot, online ? 0 : 2, 0);
    lv_obj_set_style_border_color(s_linkDot, lv_color_black(), 0);
    if (!snap.wifiConnected) lv_label_set_text(s_linkLabel, "没联网");
    else if (!snap.bridgePaired) lv_label_set_text(s_linkLabel, "没连电脑");
    else if (!online) lv_label_set_text(s_linkLabel, "等电脑");
    else lv_label_set_text(s_linkLabel, "电脑已连接");

    char battery[20];
    if (snap.batteryPercent >= 0) snprintf(battery, sizeof(battery), "电量 %d%%", snap.batteryPercent);
    else snprintf(battery, sizeof(battery), "电量 --");
    lv_label_set_text(s_battery, battery);

    copy_str(s_lastQuote, sizeof(s_lastQuote), snap.quote);
    copy_str(s_lastSource, sizeof(s_lastSource), snap.quoteSource);
    if (snap.date[0] && timeOk) {
        char today[GB_DATE_LEN];
        gb_model_date(&tm, today);
        if (strcmp(today, snap.date)) {
            size_t used = strlen(s_lastSource);
            if (used < sizeof(s_lastSource) - 12) strcat(s_lastSource, " · 离线");
        }
    }
    static char quoteSafe[sizeof(s_lastQuote) + 8];
    static char sourceSafe[sizeof(s_lastSource) + 8];
    lv_label_set_text(s_quote, gb_text_safe(s_lastQuote, &gb_font_16, quoteSafe, sizeof(quoteSafe)));
    lv_label_set_text(s_quoteSource, gb_text_safe(s_lastSource, &gb_font_16, sourceSafe, sizeof(sourceSafe)));
}

static void ui_timer(lv_timer_t *timer)
{
    (void)timer;
    int64_t now = now_ms();
    if (now - s_lastSensorMs >= 30000) {
        s_lastSensorMs = now;
        float temp = 0, hum = 0;
        if (bsp_sensor_read_environment(&temp, &hum) == ESP_OK) {
            int t = (int)(temp + (temp >= 0 ? 0.5f : -0.5f));
            int h = (int)(hum + 0.5f);
            if (t != s_lastTemp || h != s_lastHum) {
                s_lastTemp = t;
                s_lastHum = h;
                char indoor[24];
                snprintf(indoor, sizeof(indoor), "%d度 %d%%", t, h);
                lv_label_set_text(s_indoor, indoor);
                gb_model_lock();
                g_model.snapshot.sensorOk = true;
                g_model.snapshot.temperature = t;
                g_model.snapshot.humidity = h;
                gb_model_unlock();
            }
        } else {
            lv_label_set_text(s_indoor, "--");
        }
    }
    if (now - s_lastBatteryMs >= 60000) {
        s_lastBatteryMs = now;
        bsp_battery_info_t info;
        int percent = -1;
        if (bsp_battery_get_info(&info) == ESP_OK) percent = info.percent;
        if (percent != s_lastBattery) {
            s_lastBattery = percent;
            gb_model_lock();
            g_model.snapshot.batteryPercent = percent;
            gb_model_unlock();
        }
    }

    update_dashboard();

    if (s_overlayActive && now - s_overlayShownMs >= s_overlayAutoCloseMs) {
        overlay_hide();
        if (s_pendingCount > 0) s_pendingAtMs = now + 30000;
    }
    if (!s_overlayActive && s_pendingCount > 0 && now >= s_pendingAtMs) {
        char nextId[40];
        copy_str(nextId, sizeof(nextId), s_pendingIds[0]);
        for (int i = 1; i < s_pendingCount; i++) {
            copy_str(s_pendingIds[i - 1], sizeof(s_pendingIds[0]), s_pendingIds[i]);
        }
        s_pendingCount--;
        gb_model_lock();
        int next = find_reminder_index(nextId);
        gb_model_unlock();
        if (next >= 0) show_reminder(next, false);
        if (s_pendingCount > 0) s_pendingAtMs = now + 30000;
    }
    scan_reminders();
}

void gb_ui_mount(lv_obj_t *parent)
{
    if (s_root) return;
    create_dashboard(parent);
    create_overlay();
    lv_timer_create(ui_timer, 1000, nullptr);
    update_dashboard();
    /* 反射屏会保留上一次断电前的像素，必须整屏重画一次把残影盖掉。 */
    lv_obj_invalidate(s_root);
    ESP_LOGI(TAG, "dashboard mounted");
}

void gb_ui_tick(void)
{
    // 保留给桌面 App 的 resume 钩子；实际刷新由 lv_timer 驱动。
}

void gb_terminal_set_launcher(void (*launch)(int))
{
    s_launch = launch;
}

void gb_terminal_launch(int which)
{
    if (s_launch) s_launch(which);
}

bool gb_terminal_cycle_child(int delta)
{
    gb_model_lock();
    int count = g_model.childCount;
    int index = g_model.childIndex;
    gb_model_unlock();
    if (count <= 1) return false;
    int next = (index + delta) % count;
    if (next < 0) next += count;
    gb_net_select_child(next);
    return true;
}

void gb_terminal_refresh_now(void)
{
    gb_net_refresh_now();
}

bool gb_terminal_select_child(int index)
{
    gb_model_lock();
    int count = g_model.childCount;
    int cur = g_model.childIndex;
    gb_model_unlock();
    if (index < 0 || index >= count) return false;
    if (index == cur) return false;
    gb_net_select_child(index);
    return true;
}

void gb_terminal_copy_snapshot(gb_snapshot_t *out)
{
    gb_model_copy_snapshot(out);
}

const char *gb_terminal_device_code(void)
{
    return g_model.deviceCode;
}

bool gb_terminal_voice_endpoint(char *host, uint32_t hostLen, uint16_t *voicePort, char *token,
                                uint32_t tokenLen)
{
    if (!host || !hostLen || !voicePort || !token || !tokenLen) return false;
    bool ok = false;
    gb_model_lock();
    if (g_model.bridgeIp[0] && g_model.token[0]) {
        snprintf(host, hostLen, "%s", g_model.bridgeIp);
        *voicePort = (uint16_t)((g_model.bridgePort > 0 ? g_model.bridgePort : 8788) + 1);
        snprintf(token, tokenLen, "%s", g_model.token);
        ok = true;
    }
    gb_model_unlock();
    return ok;
}