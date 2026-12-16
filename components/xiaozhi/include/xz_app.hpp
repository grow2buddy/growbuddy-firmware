#pragma once

#include "systems/phone/esp_brookesia_phone_app.hpp"

namespace xz {

/* 小芽语音 App：Brookesia 的一个独立 App，由启动器磁贴（which=2）启动。
 * 进入时全屏接管 400x300 区域并 acquire 语音音频会话，退出时释放，
 * 保证与 Music 播放、Mic Test 三者互斥（见 docs/小智整合方案.md 第九节）。 */
class XzApp : public esp_brookesia::systems::phone::App {
public:
    static XzApp *requestInstance();
    /* 等价于点一下「返回」：走 Brookesia 关闭流程回桌面。台架自测和以后的
     * 超时自动退出都用它，界面里的返回键走的是同一条路径。 */
    static void requestBack();

protected:
    XzApp();
    ~XzApp() override;
    bool init() override;
    bool run() override;
    bool back() override;
    bool close() override;
    bool deinit() override;
    bool pause() override;
    bool resume() override;

private:
    static Config makeConfig();
    static XzApp *s_instance;
    /* LVGL 回调里不能直接调 protected 的 back()，用静态成员转发。 */
    static void on_back_request();
};

/* 等价于点一下「返回」：走 Brookesia 的关闭流程回桌面。
 * 给台架自测和以后的超时自动退出用（界面里的返回键就是调这个）。 */
void xz_app_request_back(void);
} // namespace xz
