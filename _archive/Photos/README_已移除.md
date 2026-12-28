# 相册模块（已移除）

2026-12-16 按产品要求：孩子不该在这台设备上翻照片。

这个目录已移出 `components/`，不参与构建。

## 恢复办法

1. 把本目录整体搬回 `components/Photos`；
2. `main/CMakeLists.txt` 的 `PRIV_REQUIRES` 加回 `Photos`；
3. `main.cpp` 恢复 `#include "Photos.hpp"`、`Photos::requestInstance()` → `installApp(photos)`；
4. `GbDesktopApp::setTargetAppIds` 加回 `photosId` 参数，`launchFromUi` 加回 `which == 0` 分支；
5. `gb_ui.cpp` 的 `s_root` 里加回第三个 `dock(...)`，并恢复 `icon_photo()`。

## 注意

- `espressif/esp_new_jpeg` 本来就是 `esp-dl` 的传递依赖，一直会被下载；相册是唯一引用它的组件。恢复相册后它的 70KB 代码才会重新进镜像，固件体积从 3.72MiB 回到 3.80MiB。
- 相册依赖 SD 卡 `/photo` 目录，卡没插时会显示错误页，属预期。
