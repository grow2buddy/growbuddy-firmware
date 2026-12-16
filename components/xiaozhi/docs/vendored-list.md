# 小芽（xiaozhi）组件 · 待 vendored 文件清单

> 版本：M0（2026-12-15）　对应方案：[小智整合方案.md](./小智整合方案.md) 第 M0、五节
> 上游参考仓库：`E:\Repos\xiaozhi-esp32`（MIT），本板目录 `main/boards/waveshare/esp32-s3-rlcd-4.2`。
> 原则：**只搬协议与状态机，不搬 Board/Display/Network/Assets 抽象**；所有硬件入口接我方 BSP。

## 一、结论

| 类别 | 处理方式 | 说明 |
| --- | --- | --- |
| Application 状态机 | 改造后拷入 | 去掉 OTA/设备激活/官方云域名，保留 idle→connecting→listening→speaking 状态流转 |
| AudioService | 重写 | 上游依赖 `AudioCodec` 抽象 + Opus 队列；我方 M1 走 PCM 直通，只需要采集/播放两个环形缓冲 |
| AudioCodec | 不拷，写适配层 | 见 `gb_xz_audio.h`：4ch TDM→MIC1、stereo 写出、16k/24k |
| Protocol（websocket_protocol.cc） | 改造后拷入 | 保留 JSON 报文结构（hello/listen/stt/tts），对端改为电脑端语音模块 |
| Display / 表情接口 | 不拷 | 用我方 LVGL + 1bpp 自绘表情（M3），不引入彩色 GIF/字体 |
| Board / Network | 不拷 | 用 BSP + `wifi_manager`；配网、SNTP 全复用 |
| Assets / xiaozhi-fonts | 不拷 | 用我方 `gb_font_16/20` |

## 二、逐文件清单

| 上游路径 | 我方落点 | 处理 | 备注 |
| --- | --- | --- | --- |
| `main/application.cc/.h` | `components/xiaozhi/xz_session.cpp` | 重写（M2） | 去掉 OTA 检查、`api.tenclass.net` 激活流程、MQTT；保留状态机与超时退出 |
| `main/audio/audio_service.cc` | `components/xiaozhi/xz_audio_service.cpp` | 重写（M1） | 只做「PTT 采集→上行队列」「下行 PCM→播放」，不做 AEC/AFE |
| `main/audio/audio_codec.cc` | 不引入 | 替代 | `gb_xz_audio.cpp` 直接调 `bsp_audio_voice_*` |
| `main/protocols/websocket_protocol.cc` | `components/xiaozhi/xz_protocol.cpp` | 改造（M2） | 报文 JSON 用我方 `cJSON`；地址来自 NVS，不硬编码 |
| `main/protocols/protocol.cc` | 合并进 `xz_protocol.cpp` | 改造 | 抽象层只有一种传输，不需要多态 |
| `main/display/display.cc`（表情） | `components/xiaozhi/xz_ui.cpp` | 重写（M3） | 7 个 1bpp 单色表情，状态映射同上游 `SetEmotion` 语义 |
| `main/boards/waveshare/esp32-s3-rlcd-4.2/*` | 不引入 | 参考 | 仅作 I2S/ES8311/ES7210 参数交叉核对 |
| `main/boards/common/board.cc` | 不引入 | 参考 | 板级信息由 BSP 提供 |
| `main/ota.cc` | 不引入 | 丢弃 | GrowBuddy 走 USB 烧录，不做双 OTA |
| `main/settings.cc` | 不引入 | 丢弃 | 配置走 NVS namespace `xz_cfg` + 电脑端下发 |

## 三、M0 实际新增文件

| 文件 | 作用 | 状态 |
| --- | --- | --- |
| `CMakeLists.txt` / `Kconfig` / `idf_component.yml` | 组件骨架与配置项 | 完成 |
| `include/xz_app.hpp` / `xz_app.cpp` | Brookesia App（启动器第三块磁贴） | 完成（占位页） |
| `include/xz_ui.h` / `xz_ui.cpp` | 小芽界面 + 状态枚举 | 完成（文本态，M3 换表情） |
| `include/gb_xz_audio.h` / `gb_xz_audio.cpp` | 音频适配层接口 | 接口定稿，实现待 M1 |

## 四、sdkconfig 预留项核对（M0）

`sdkconfig.defaults` 里原本有 4 个 `CONFIG_XIAOZHI_*` 项，但组件不存在时它们只是悬空符号。
M0 建组件后由 `components/xiaozhi/Kconfig` 正式定义，语义如下：

| 配置项 | 默认 | 语义 |
| --- | --- | --- |
| `XIAOZHI_APP_TRANSPORT_WEBSOCKET` | y | 只保留 WebSocket 传输（对端=电脑端语音模块） |
| `XIAOZHI_APP_UI_LANGUAGE_ENGLISH` | n | 上游英文字符串开关，我方保持中文 |
| `XIAOZHI_INFO_TIMEOUT_MS` | 8000 | 状态提示停留时间 |
| `XIAOZHI_SYNC_SYSTEM_TIME_FROM_SERVER` | n | 必须关闭：校时统一由 `wifi_manager` 的 SNTP 负责 |
| `XIAOZHI_PTT_ENABLE` | y | M1 按键/触摸对讲 |
| `XIAOZHI_LOOPBACK_SELFTEST` | n | 台架回环自测开关，量产必须关 |

`CONFIG_SR_WN_WN9_HIESP`、`CONFIG_AUDIO_ENCODER_OPUS_SUPPORT`、
`CONFIG_AUDIO_DECODER_OPUS_SUPPORT` 属于 esp-sr / esp_audio_codec，组件尚未拉入，
M0 保留在 `sdkconfig.defaults` 但**不生效**；M1 如果不启用 Opus，可一并删除避免误解。
