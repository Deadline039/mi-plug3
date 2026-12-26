# 小米智能插座 3（`cuco.plug.v3` / ESP32-C3）第三方开源固件

基于 **ESP-IDF v6.0**（同时支持 `CMake / idf.py` 与 `PlatformIO`）编写的小米智能插座 3 替代固件，零外部依赖、轻量化设计、保留双分区 OTA 防变砖回滚，支持 **BL0942 电量计量、网页后台（gzip 压缩）、功耗历史曲线、NTP/Cron 定时、自动热点强制门户配网、MQTT / Homebridge / Home Assistant 集成**。

> [!WARNING]
> **高压安全提示**：小米智能插座 3 内部为非隔离电源，主板 GND 可能带 220V 市电电位。**连接 USB 转串口线调试/烧录时严禁接入 220V 市电**，请仅使用隔离低压 3.3V 供电；完成首次烧录并验证 Wi-Fi/Web 后，请断开所有调试线装回外壳再通市电，后续可通过网页 **OTA** 无线升级。

---
## 界面截图

| 控制台 | 功率与耗电曲线 |
| :---: | :---: |
| ![控制台](docs/dashboard.png) | ![耗电曲线](docs/chart.png) |

| Cron 定时与对时 | 系统设置与 MQTT |
| :---: | :---: |
| ![定时](docs/schedule.png) | ![设置](docs/settings.png) |

---

## 功能特性

- **双构建系统 & CI 自动编译**：同一套目录结构兼容 `idf.py build` 与 `pio run`，内置 GitHub Actions 自动构建并上传固件产物。
- **精准电量计量与安全保护（BL0942 + NTC）**：
  - 实时采集 **电压 (V)、电流 (A)、有功功率 (W)、电网频率 (Hz)、累计电量 (kWh)、板载温度 (°C)**。
  - 支持网页端微调电压/电流/功率倍率及一键清零累计电量。
  - 累计电量掉电持久化至 NVS（每满 `0.01 kWh`、每 30 分钟变动、关断继电器或 OTA 前自动保存）。
  - 支持可配置的 **过功率保护**（默认 `2500 W`）与 **NTC 过温保护**（默认 `75 °C`），连续 3 秒超限自动切断继电器并红灯快闪告警。
- **响应式 Web 管理后台（构建时 gzip 压缩嵌入 Flash）**：
  - 前端源码独立放在 `web/` 目录（可直接浏览器打开预览），CMake 构建时自动 `gzip -9 -n` 压缩嵌入固件（总计仅约 **10 KB**），浏览器自动解压，无需烧录 SPIFFS。
  - **手机 / 电脑自适应布局**，自动适配系统深色/浅色模式。
  - 支持可选 **HTTP Basic 登录认证**（默认关闭，AP 配网模式下自动放行）。
  - 实时显示 **设备时钟** 与 **固件编译时间**。
- **多周期功率与耗电曲线**：
  - 原生 SVG 矢量图表（零外部 JS 依赖），支持 **近 1 小时 / 1 天 / 7 天 / 30 天** 切换。
  - 同时展示 **功率趋势折线图（W）**、**耗电量柱状图（Wh）**、区间峰值/平均/总耗电统计，支持鼠标悬停/手指滑动竖线参考与读数高亮。
  - 历史数据保存在 NVS 环形缓冲区中，掉电不丢失。
- **自动热点 + 强制门户配网（Captive Portal）**：
  - 首次开机无凭据或断连路由器超过 30 秒，自动开启开放热点 **`MiPlug3-XXXX`**（AP+STA 共存，后台每 60 秒静默重试原路由器）。
  - 内置 UDP 53 DNS 劫持与全平台探测重定向，手机/电脑连入后自动弹出配网页面。
- **Cron 定时开关 + NTP 联网对时**：
  - 内置 **自动 NTP 对时**（默认 `ntp.aliyun.com`，UTC+8 北京时间），联网后自动校准；支持手动触发 NTP 对时、**一键同步本机时间** 或手动指定日期时间。
  - 提供无 RTC 掉电时钟重置提醒与 **未对时行为设置**（跳过定时任务 / 默认打开 / 默认关闭）。
  - 支持最多 **8 条标准 5 段 Cron 规则**（`分 时 日 月 星期`），掉电保存。
- **轻量 MQTT 3.1.1 客户端（Homebridge / Home Assistant）**：
  - 零外部组件依赖，支持账密/匿名认证、断线自动重连、LWT 遗嘱离线检测、Retained 状态保留消息与 JSON 遥测上报。
- **物理交互与指示灯**：
  - **短按按键**：翻转继电器开关（或解除保护告警）。
  - **长按 5 秒**：清除 Wi-Fi 凭据并开启配网热点。
  - **长按 10 秒**：恢复出厂设置（清除 Wi-Fi 与配置）。
  - **蓝灯**：跟随继电器开关状态（配网期间依然实时响应；支持夜间模式关闭）。
  - **红灯**：配网热点 1Hz 慢闪 / 保护告警 4Hz 快闪 / OTA 升级与蓝灯交替快闪。
- **在线 OTA 升级（双分区防变砖回滚）**：
  - 网页直接上传 `.bin` 文件，升级期间 **自动断开物理继电器** 保证安全，但 **保留 NVS 中记录的开关状态**，重启后按“通电恢复策略”自动恢复。

---

## 硬件引脚（实测确认 `cuco.plug.v3` / ESP32-C3FH4 4MB）

| 外设功能 | ESP32-C3 GPIO | 极性 / 参数 | 说明 |
| :--- | :--- | :--- | :--- |
| 调试串口 (UART0) | `TX=21`, `RX=20` | `115200 8N1` | 烧录与日志输出 |
| BL0942 计量 (UART1) | `TX=7`, `RX=6` | `9600 8N1` | 采样电阻 `1mΩ` |
| 主继电器 | `GPIO10` | 高电平吸合 | 上电策略可配（关/开/恢复） |
| 物理按键 | `GPIO19` | 内部上拉低有效 | 已禁用 Secondary USB 释放引脚 |
| 蓝色指示灯 | `GPIO5` | 低电平点亮 | 开关状态指示（可设夜间关闭） |
| 红色指示灯 | `GPIO18` | 低电平点亮 | 网络/告警指示（已释放 USB 占用） |
| 板载 NTC 温度传感器 | `GPIO4` | `ADC1_CH4` | 过温保护采样 |

---

## 目录结构

```text
mi-plug3/
├── .github/workflows/build.yml # GitHub Actions CI 自动编译
├── CMakeLists.txt              # ESP-IDF 顶层 CMake 工程
├── platformio.ini              # PlatformIO 配置（共用 main/ 与 components/）
├── partitions.csv              # 4MB 双 OTA + NVS + Storage 分区表
├── sdkconfig.defaults          # ESP32-C3 默认配置（禁用 USB 占用、开启 OTA 回滚）
├── web/                        # 独立前端源码（构建时自动 gzip 嵌入 Flash）
│   ├── index.html
│   ├── style.css
│   └── app.js
├── main/
│   ├── Kconfig.projbuild       # GPIO、BL0942、AP 前缀、HomeKit 占位参数
│   └── main.c                  # 系统初始化与模块协同入口
└── components/
    ├── board_io/               # 继电器、按键、红蓝双色 LED 状态机
    ├── bl0942/                 # BL0942 驱动、NTC 测温、三级历史曲线、安全保护
    ├── wifi_portal/            # Wi-Fi STA/AP 状态机 + UDP 53 DNS 强制门户
    ├── web_admin/              # HTTP 服务器、gzip 静态资源、REST API、OTA
    ├── mqtt_bridge/            # 轻量纯 C MQTT 3.1.1 客户端
    ├── scheduler/              # NTP 联网对时与 5 段 Cron 定时调度器
    └── homekit_bridge/         # 原生 HomeKit 接口预留
```

---

## 编译与烧录

### 方式一：原生 ESP-IDF（推荐，v6.0+）

```bash
IDF_COMPONENT_MANAGER=0 idf.py set-target esp32c3
IDF_COMPONENT_MANAGER=0 idf.py build
```

进入下载模式（`IO9` 拉低、`IO8` 与 `IO2` 拉高、复位 `EN`）后首次全量烧录：

```bash
esptool.py --chip esp32c3 -p <PORT> -b 460800 write_flash \
  --flash_mode dio --flash_size 4MB --flash_freq 80m \
  0x0 build/bootloader/bootloader.bin \
  0x8000 build/partition_table/partition-table.bin \
  0x17000 build/ota_data_initial.bin \
  0x20000 build/mi_plug3.bin
```

首次烧录接线参考：

![接线参考](docs/esp32c3.png)

> [!WARNING]
> **高压安全提示**：烧录时只需要 TTL 的 3.3V 给 ESP32-C3 芯片供电即可，严禁接入 220V 市电！否则可能有触电风险！

> 后续更新只需在网页 **「OTA」** 页签上传 `build/mi_plug3.bin`（或 GitHub Actions 构建产物中的 `mi_plug3.bin`），无需再拆机飞线。

### 方式二：PlatformIO

```bash
pio run
pio run -t upload -t monitor
```

---

## 使用说明

### 1. 首次配网
1. 上电后无 Wi-Fi 配置时红灯 1Hz 慢闪，手机/电脑连接开放热点 **`MiPlug3-XXXX`**。
2. 等待自动弹出认证页面（若未弹出，手动访问 `http://192.168.4.1`）。
3. 切到 **「Wi-Fi」** 扫描并选择 2.4G 网络、输入密码保存，设备连接成功后通过路由器分配的 IP 访问后台。

### 2. MQTT 与 Homebridge 接入（Apple “家庭” / Siri）

在网页 **「设置」→「MQTT (Homebridge / HA)」** 中启用并填入 Broker 地址、端口（默认 `1883`）、Topic 前缀（默认 `miplug3`）及可选账密。

| Topic（前缀 `miplug3`） | 方向 | 内容 |
| :--- | :--- | :--- |
| `miplug3/set` | 订阅 | `ON` / `OFF` / `TOGGLE` / `1` / `0` |
| `miplug3/state` | 发布 (Retained) | `ON` 或 `OFF` |
| `miplug3/inuse` | 发布 (Retained) | `true`（开启且功率 > 1W）/ `false` |
| `miplug3/status` | 发布 (LWT Retained) | `online` / `offline` |
| `miplug3/telemetry` | 发布（每 5s） | JSON：`relay`、`inuse`、`voltage`、`current`、`power`、`freq`、`energy`、`temp`、`rssi`、`fault` |

Homebridge 安装 `homebridge-mqttthing` 插件后，参考配置：

```json
{
  "accessory": "mqttthing",
  "type": "outlet",
  "name": "小米智能插座3",
  "url": "mqtt://192.168.1.10:1883",
  "username": "",
  "password": "",
  "topics": {
    "getOnline": "miplug3/status",
    "getOn": "miplug3/state",
    "setOn": "miplug3/set",
    "getInUse": "miplug3/inuse"
  },
  "onValue": "ON",
  "offValue": "OFF",
  "onlineValue": "online",
  "offlineValue": "offline"
}
```

### 3. Cron 定时与对时
- 在 **「定时」** 页签配置自动 NTP 或手动校时（无 RTC 备用电池，掉电后时钟会重置，请确保联网或选择「未对时行为」）。
- 标准 5 段 Cron 格式：`分 时 日 月 星期`（星期 `0` 与 `7` 均代表周日），最多 8 条：
  - `0 8 * * *`：每天 08:00
  - `30 23 * * 1-5`：周一至周五 23:30
  - `*/30 * * * *`：每 30 分钟
