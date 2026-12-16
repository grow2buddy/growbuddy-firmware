#include "GbDesktopApp.hpp"

#include <new>

#include "esp_log.h"
#include "gb_terminal.h"
#include "home_icon.h"

namespace gb {
static const char *TAG = "GbDesktop";
DesktopApp *DesktopApp::s_instance = nullptr;
int DesktopApp::s_photosId = -1;
int DesktopApp::s_settingsId = -1;
int DesktopApp::s_xiaoyaId = -1;

DesktopApp *DesktopApp::requestInstance()
{
    if (!s_instance) s_instance = new (std::nothrow) DesktopApp();
    return s_instance;
}

DesktopApp::DesktopApp()
    : App(esp_brookesia::systems::base::App::Config::SIMPLE_CONSTRUCTOR("成长伙伴", &home_icon, true),
          makeConfig()) {}

esp_brookesia::systems::phone::App::Config DesktopApp::makeConfig()
{
    // 不要状态栏、不要导航栏；同时关掉导航手势——否则在屏幕上往上滑一下就会跳回
    // Brookesia 的图标桌面（Photos / Settings），信息板看起来像“自己退出了”。
    auto cfg = Config::SIMPLE_CONSTRUCTOR(nullptr, false, false);
    cfg.flags.enable_navigation_gesture = 0;
    return cfg;
}

DesktopApp::~DesktopApp()
{
    s_instance = nullptr;
}

void DesktopApp::setTargetAppIds(int photos, int settings, int xiaoya)
{
    s_photosId = photos;
    s_settingsId = settings;
    s_xiaoyaId = xiaoya;
}

bool DesktopApp::init()
{
    return true;
}

bool DesktopApp::run()
{
    ESP_LOGI(TAG, "desktop run");
    const lv_area_t area = getVisualArea();
    if (lv_area_get_width(&area) != 400 || lv_area_get_height(&area) != 300) {
        ESP_LOGE(TAG, "unexpected visual area");
        return false;
    }
    gb_ui_mount(lv_screen_active());
    gb_terminal_set_launcher(launchFromUi);
    return true;
}

void DesktopApp::launchFromUi(int which)
{
    int id = which == 0 ? s_photosId : (which == 1 ? s_settingsId : s_xiaoyaId);
    if (id < 0 || !s_instance) return;
    esp_brookesia::systems::base::Context::AppEventData event = {
        .id = id,
        .type = esp_brookesia::systems::base::Context::AppEventType::START,
        .data = nullptr,
    };
    if (!s_instance->getSystemContext()->sendAppEvent(&event)) {
        ESP_LOGW(TAG, "start app %d failed", id);
    }
}

bool DesktopApp::back()
{
    // 桌面是最底层页面，返回键不退出到官方图标桌面。
    ESP_LOGI(TAG, "desktop back ignored");
    return true;
}

bool DesktopApp::close()
{
    ESP_LOGW(TAG, "desktop close requested");
    return true;
}

bool DesktopApp::deinit()
{
    return true;
}

bool DesktopApp::pause()
{
    ESP_LOGW(TAG, "desktop paused");
    return true;
}

bool DesktopApp::resume()
{
    ESP_LOGW(TAG, "desktop resumed");
    return true;
}
} // namespace gb