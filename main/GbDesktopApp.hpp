#pragma once

#include "systems/phone/esp_brookesia_phone_app.hpp"

namespace gb {
class DesktopApp : public esp_brookesia::systems::phone::App {
public:
    static DesktopApp *requestInstance();
    static void setTargetAppIds(int photos, int settings, int xiaoya);

protected:
    DesktopApp();
    ~DesktopApp() override;
    bool init() override;    bool run() override;
    bool back() override;
    bool close() override;
    bool deinit() override;
    bool pause() override;
    bool resume() override;

private:
    static Config makeConfig();
    static DesktopApp *s_instance;
    static int s_photosId;
    static int s_settingsId;
    static int s_xiaoyaId;
    static void launchFromUi(int which);
};
} // namespace gb