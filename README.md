# gb-terminal 固件（第一阶段）

GrowBuddy 书桌终端，硬件为微雪 **ESP32-S3-Touch-RLCD-4.2B**（400×300 全反射单色屏、触摸、PCF85063A RTC、SHTC3 温湿度、ES8311 喇叭、18650）。

第一阶段只做 **8 项信息展示 + 到点提醒 + 小芽 / 设置两个 App**。作业计时、阅读、打卡、分钟统计不在本工程里；相册（原 Photos）已按产品要求从固件移除，源码归档在 `_archive/Photos`。

## 1. 当前状态

| 项 | 状态 |
| --- | --- |
| 电脑端设置 / `/state` / `/reminders` / `/voice` / Windows SAPI | 已完成，`npm run typecheck` 与全量 1070 条测试通过 |
| 固件源码 | 已完成，基于官方 `examples/factory` 骨架 |
| `idf.py build` | **未执行**：开发机没有 ESP-IDF |
| 烧录 / 上板 | **未执行** |
| 屏幕、触摸、RTC、SHTC3、音频、SD 卡 | **未上板验证** |

不要把“源码完成”当成“硬件跑通”。第一次上板要按第 7 节逐项验收。

## 2. 环境

- ESP-IDF **6.0.2**（官方 factory 工程使用的版本）
- Python 3.11+
- 目标芯片 `esp32s3`，Flash 16MB，PSRAM 8MB
- Windows / macOS / Linux 均可；本工程没有依赖 Windows 的构建步骤

`idf.py` 必须来自 ESP-IDF 环境。Windows 下先运行：

```powershell
C:\esp\esp-idf\export.ps1
```

路径按实际安装位置替换。运行 `idf.py --version` 能输出 6.0.x 再继续。

## 3. 构建

```powershell
cd E:\products\宝贝快长大\hardware\firmware\gb-terminal
idf.py set-target esp32s3
idf.py build
```

首次构建会拉取 `idf_component.yml` 里的组件，需要网络。产物：

```
build/gb_terminal.bin
build/bootloader/bootloader.bin
build/partition_table/partition-table.bin
```

分区表沿用官方 factory：

| 分区 | 偏移 | 大小 |
| --- | --- | --- |
| `nvs` | `0x9000` | `0x6000` |
| `phy_init` | `0xf000` | `0x1000` |
| `factory` | `0x10000` | 8MB |
| `storage`（SPIFFS） | — | 7MB |
| `model`（SPIFFS） | — | `0xF0000` |

没有 OTA 槽。第一阶段用 USB 烧录。

## 4. 烧录

```powershell
idf.py -p COM5 flash monitor
```

`COM5` 换成设备管理器的实际串口。退出 monitor：`Ctrl+]`。

如果板子进不了下载模式：按住 `BOOT`，点一下 `RST`，松开 `BOOT` 再执行烧录。

## 5. 首次开机

1. 设备启动后进入「成长伙伴」桌面，显示 8 项信息和底部「小芽 / 设置」。
2. 进「设置 → Wi-Fi」完成 2.4GHz 配网。配网由官方 `network_service` 负责，设备会开 SoftAP（`RLCD4.2-<MAC后3字节>`，密码 `12345678`）；连上热点后浏览器打开 `http://192.168.4.1`，页面支持中英文（默认跟随系统语言，右上角可手动切换）。表单两格是「要连的家里 Wi-Fi 名 + 密码」，密码留空=开放网络；填了必须是 8–63 字节或 64 位十六进制。配网成功后热点和这个页面都会关闭，联网期间访问 80 端口会拒绝，属正常。
3. 电脑端打开 **家长中心 → 设备 → 书桌终端**，打开家庭桥。
4. 点「添加设备」，2 分钟内设备会自动出现在设备列表；设备端不需要输入配对码。
5. 在电脑端设置默认孩子、天气城市、提醒排程。设备下一轮 `/state`（≤45 秒）生效。

## 6. 数据与语音

### 6.1 设备本地

- NVS namespace `gbterm`：`snap`、`kids`、`rem`、`snooze`、`token`、`ip`、`port`、`dev`、`selected`、`code`。
- 提醒表最多 20 条；断网、关电脑、重启后仍按本地表触发。
- 单次提醒（带 `date`）只在当天触发；设备只记 `lastFired`，不记录完成情况。
- 天气缓存来自 `/state.weather.at`，超过 24 小时显示 `天气 --`。

### 6.2 语音

- 7 条固定短语编译在 `gb_voice_clips.c`，24kHz/16bit/mono，断网可播。
- 自定义文案：设备在线时 `POST /voice {"text":"..."}`，电脑用 Windows SAPI 合成 WAV 返回；离线只亮屏 + 880Hz 提示音。
- 路由在电脑端设置：`auto`（设备优先）、`device`（只走设备）、`mi`（只走小爱）、`off`（都不播）。
- 设备音量用官方设置页；安静时段固定 21:30–07:00，不发声，提醒层 30 秒自动收起。

### 6.3 相册（已移除）

2026-12-16 按产品要求整模块移除：孩子不该在这台设备上翻照片。桌面磁贴、`main.cpp` 的 App 注册、`Photos` 组件依赖一并退出构建，源码归档在 `_archive/Photos`（搬回 `components/` 即可恢复）。`esp_new_jpeg` 仍是 `esp-dl` 的传递依赖，构建时会下载，但已无任何符号被引用、不进镜像。设置页仍会探测 SD 卡容量，但不扫 `/photo`、不解码图片。

## 7. 上板验收

按 `hardware/docs/phase1-display-reminder.md` 第 10 节 18 条执行。第一次上板至少确认：

1. 冷启动 3 秒内出桌面，8 项不重叠、中文无方块。
2. 12 小时制 0 点/12 点正确，星期月日正确。
3. 触摸切孩子、进小芽、进设置、返回桌面都正常。
4. RTC 断电走时；联网后 SNTP 校时；断网重启时间仍对。
5. SHTC3 温湿度 30 秒刷新；电量 60 秒刷新。
6. 电脑端改城市/提醒，设备 45 秒内生效。
7. 每天/工作日/单次三类提醒到点弹层；「知道了」「10 分钟后」可用；同一天不重复。
8. 断网、关电脑、重启设备后提醒仍触发。
9. 固定短语有声；自定义语音在线有声、离线只亮屏 + 提示音。
10. 桌面喊「小芽小芽」能进小芽；小芽进出 20 次不崩、不黑屏。

## 8. 已知限制

- 没有 OTA，升级要 USB。
- 没有设备端提醒开关；安静时段固定。
- 没有设备端输入配对码，配对靠电脑端 2 分钟窗口自动收。
- `gb_ui.cpp` 里天气图标是本地绘制的单色图形，不拉网络图片。
- 固件尚未编译；如遇 IDF 6.0.2 API 差异，以编译错误为准修，不要回退到 Arduino。

## 9. 目录

```
gb-terminal/
├─ main/
│  ├─ main.cpp
│  ├─ GbDesktopApp.cpp/.hpp
│  ├─ fonts/gb_font_16.c、gb_font_20.c
│  └─ CMakeLists.txt
├─ components/
│  ├─ gb_terminal/
│  │  ├─ include/gb_terminal.h、gb_voice_clips.h
│  │  ├─ gb_model.cpp
│  │  ├─ gb_net.cpp
│  │  ├─ gb_voice.cpp
│  │  ├─ gb_voice_clips.c
│  │  ├─ gb_ui.cpp
│  │  └─ CMakeLists.txt
│  ├─ esp32_s3_touch_rlcd_4_2b/
│  ├─ brookesia_core/
│  ├─ network_service/
│  ├─ xiaozhi/          （小芽：常驻语音服务 + 界面）
│  ├─ Settings/
│  ├─ rlcd_ui/
│  └─ waveshare__pcf85063a/
├─ _archive/
│  └─ Photos/           （相册模块，已移出构建）
└─ tools/
   ├─ build_voice.py
   └─ voice/*.wav
```