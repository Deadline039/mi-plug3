# Xiaomi Smart Plug 3 Custom Firmware (ESP32-C3)

基于 **ESP-IDF** 框架（同时支持原生 `CMake / idf.py` 与 `PlatformIO`）的小米智能插座 3（ESP32-C3）第三方开源固件工程。

## 功能规划

- **双构建系统兼容**：同一套目录结构同时支持 `idf.py build` 与 `pio run`
- **BL0942 电量计量**：1mΩ (`1mR`) 采样电阻，实时测量电压、电流、有功功率、电网频率与累计电量 (kWh)
- **物理交互**：单按键手动开关/长按重置，红蓝双色 LED（蓝灯指示插座开关状态，红灯指示网络/告警状态）
- **自动热点与强制门户 (Captive Portal)**：未配网或连接失败时自动开启 SoftAP，手机/电脑连入后自动弹出配网认证页面扫描并选择 Wi-Fi
- **Web 后台与 OTA**：响应式网页管理面板（实时功率看板、开关控制、参数校准、HTTP 固件在线升级 + 双分区防变砖回滚）
- **Apple HomeKit**：原生接入苹果“家庭”App（智能插座 `Outlet` 服务，双向状态同步）

## 目录结构

```text
mi-plug3/
├── CMakeLists.txt              # ESP-IDF 顶层 CMake 工程文件
├── platformio.ini              # PlatformIO 配置文件 (指向 main/ 与 components/)
├── partitions.csv              # 4MB Flash 双 OTA + HomeKit (fctry) + NVS + Storage 分区表
├── sdkconfig.defaults          # ESP32-C3 默认 SDK 参数
├── main/
│   ├── CMakeLists.txt
│   ├── Kconfig.projbuild       # GPIO 引脚、BL0942、AP 热点与 HomeKit 参数配置菜单
│   ├── idf_component.yml       # ESP-IDF 组件管理器依赖清单
│   └── main.c                  # 系统初始化与模块协调入口
└── components/
    ├── board_io/               # 继电器、按键防抖/长短按、红蓝双色 LED 状态机
    ├── bl0942/                 # BL0942 通信驱动、1mR 换算公式与电量持久化
    ├── wifi_portal/            # Wi-Fi STA/AP 状态机与 DNS 劫持强制门户 (Captive Portal)
    ├── web_admin/              # 内嵌网页后台、配网 API 与 HTTP OTA 升级服务
    └── homekit_bridge/         # Apple HomeKit (esp-homekit-sdk) 插座配件桥接
```

## 构建命令

### 方式一：原生 ESP-IDF (CMake)
```bash
idf.py set-target esp32c3
idf.py build
idf.py -p <PORT> flash monitor
```

### 方式二：PlatformIO
```bash
pio run
pio run -t upload -t monitor
```
