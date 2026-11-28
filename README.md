# pocket-mijia-switch

ESP32-C3 SuperMini 口袋米家无线开关（**ESP-IDF WiFi 版**，v1.0）。

一块集 OLED 时钟、旋钮/按键、DRV2605L 触觉反馈、米家 BLE 无线开关于一体的小device。上电 SNTP 对时后关闭 WiFi，BLE 常开，米家 App 可发现并绑定为一个单键无线开关（XMWXKG01CM / PID 0x2387），按键/旋钮旋转有振动反馈。

## 硬件

| 模块 | 接法 |
|---|---|
| 主控 | ESP32-C3 SuperMini（4MB Flash） |
| OLED | SH1106 128x64，I2C SDA=GPIO4 / SCL=GPIO5，地址 0x3C |
| 旋钮编码器 | A=GPIO0 / B=GPIO1 / 按下=GPIO6 |
| 按键 | OK=GPIO3 / BACK=GPIO10 |
| 触觉 | DRV2605L，I2C 0x5A（与 OLED 共用总线），EN=GPIO7 |
| 执行器 | 0916 X 轴 LRA，谐振 130Hz（开环 OL_LRA_PERIOD=0x4E） |

## 固件特性

- **米家 BLE**：MiBeacon 协议（SDK 见 `miot-ble-sdk-main/`），未绑定 hello 帧 `30 2A`（solicited），绑定后 v5 nomac 加密帧，GATT FE95 + 0010/0019/001A/001B。
- **SNTP 对时**：开机一次性对时（ntp.aliyun.com / pool.ntp.org，TZ=CST-8），成功后 `esp_sntp_stop()` + 关 WiFi 射频，之后全走本地 RTC。
- **低功耗启动**：取消阻塞 ping、对时超时 10s、发射功率 4dBm、开机 1.5s 稳定延时、idle 30s 自动 light sleep。
- **BOD**：这块板在标准 3V3 下会误触发 Brownout 复位，固件全程 `esp_brownout_disable()` 关闭片内欠压保护。
- **Coredump**：崩溃现场存 flash（0x300000），可用 espcoredump.py 解析。

## 编译 / 烧录

需要 ESP-IDF 5.5.4（本仓库测试环境）。在工程根目录：

```powershell
idf.py set-target esp32c3
idf.py build
idf.py -p COMx flash monitor
```

Windows 下先 `dot-source esp_env.ps1` 加载 IDF 环境（见本机配置）。

## 配网

首次上电无 WiFi 凭据 → 自动开 SoftAP `PMJ-SETUP`（密码 `12345678`），浏览器访问设备页填写 WiFi SSID/密码，保存后自动重启进入 STA。之后开机自动对时一次。

## 目录

- `main/` — 应用源码（BLE 开关、WiFi/SNTP、DRV2605、OLED UI、输入、电源、闹钟）
- `miot-ble-sdk-main/` — 米家 BLE 协议 SDK（MiBeacon / MIOT spec / 认证状态机）
- `partitions.csv` — 4MB 分区表（含 coredump 分区）
- `sdkconfig.defaults` — 默认配置（ESP-IDF 5.5.4 / esp32c3）

## 许可

仅供学习与个人使用。米家协议相关实现参考开源社区研究，不含任何小米官方代码或凭据。
