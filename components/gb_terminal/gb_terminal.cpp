#include "gb_terminal.h"

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "bsp/esp-bsp.h"
#include "gb_model.h"
#include "gb_net.h"
#include "gb_voice.h"
#include "wifi_manager.h"

static const char *TAG = "gb_terminal";

static void ensure_device_code(void)
{
    if (g_model.deviceCode[0]) return;
    uint8_t mac[6] = {};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        snprintf(g_model.deviceCode, sizeof(g_model.deviceCode), "000000");
        return;
    }
    snprintf(g_model.deviceCode, sizeof(g_model.deviceCode), "%02X%02X%02X", mac[3], mac[4], mac[5]);
    gb_store_set_str("dev", g_model.deviceCode);
}

static void i2c_bus_scan(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (!bus) { ESP_LOGW(TAG, "i2c bus handle null"); return; }
    int found = 0;
    for (uint8_t addr = 0x08; addr < 0x78; addr++) {
        if (i2c_master_probe(bus, addr, 20) == ESP_OK) {
            ESP_LOGI(TAG, "i2c device 0x%02x", addr);
            found++;
        }
    }
    ESP_LOGI(TAG, "i2c scan done, %d device(s)", found);
}

void gb_terminal_set_audio_yield(bool (*fn)(bool yield))
{
    gb_voice_set_audio_yield(fn);
}

void gb_terminal_set_remote_speak(bool (*fn)(const char *text))
{
    gb_voice_set_remote_speak(fn);
}

bool gb_terminal_now(struct tm *out)
{
    if (!out) return false;
    gb_model_lock();
    const bool ok = gb_model_now(out);
    gb_model_unlock();
    return ok;
}

void gb_terminal_start(void)
{
    gb_model_init();
    ensure_device_code();
    i2c_bus_scan();
    if (pcf_init() != ESP_OK) ESP_LOGW(TAG, "RTC init failed; time may be unavailable offline");
    if (shtc3_init() != ESP_OK) ESP_LOGW(TAG, "SHTC3 init failed; indoor temperature unavailable");
    g_model.wifiConnected = wifi_manager_is_connected();
    g_model.snapshot.wifiConnected = g_model.wifiConnected;
    g_model.snapshot.bridgePaired = g_model.paired;
    g_model.snapshot.bridgeOnline = false;

    struct tm tm;
    if (gb_model_now(&tm)) {
        ESP_LOGI(TAG, "time %04d-%02d-%02d %02d:%02d", tm.tm_year + 1900, tm.tm_mon + 1,
                 tm.tm_mday, tm.tm_hour, tm.tm_min);
    }
    gb_voice_start();
    gb_net_start();
    ESP_LOGI(TAG, "started fw=%s dev=%s children=%d reminders=%d voicePack=%u",
             GB_TERMINAL_FW, g_model.deviceCode, g_model.childCount, g_model.reminderCount,
             gb_voice_pack_bytes_total());
}