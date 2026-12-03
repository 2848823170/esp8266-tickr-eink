# TICKR · E-INK — ESP8266 2.9" 墨水屏桌面行情终端 (`v7.0-USB`)

![Platform](https://img.shields.io/badge/Platform-ESP8266EX%20(160MHz)-blue)
![Display](https://img.shields.io/badge/Display-2.9%22%20IL3820%20296%C3%97128-black)
![Power](https://img.shields.io/badge/Deep%20Sleep%20Wake-3.90s%20(Wi--Fi%201.54s)-brightgreen)
![Battery](https://img.shields.io/badge/Battery%20Life-4.5~9%20Months%20(1000mAh)-success)
![Flasher](https://img.shields.io/badge/Web%20Flasher-One--Click%20Online-orange)

> **⚡ 免装任何软件！Chrome / Edge 在线一键刷机 + USB 调参控制台**：
> 👉 **[点此打开在线一键刷机 &amp; USB 控制台（GitHub Pages）](https://2848823170.github.io/esp8266-tickr-eink/)**
> 插上 USB 线 → 35 秒一键刷入最新 `v7.0-USB` 固件（已锁定 `115200` 适配 CH340）→ 同页面直接配 Wi-Fi 与换 UI！

专为 **2.9 寸黑白电子纸开发板（甘草酸不酸 天气墨水屏 / `ESP8266EX` + `GDEM029A01 / GDEH029A1` `296×128` `IL3820`）** 打造的极简低功耗加密 + 美股行情显示器。

复刻 **Tickrmeter** 工业极简视觉，内置 **5 套墨水屏专属 UI**、**4 大核心标的（`BTC` / `ETH` / `NVDA` / `QQQ`）**、**4 档趋势周期（`15M` / `1H` / `4H` / `1D`）**、**全链路零常驻 Wi-Fi + `1.05s` BSSID/静态 IP 秒连**，以及 **Chrome / Edge 免安装 USB 串口网页控制台**。

---

## 一、实机拍照效果（5 套内置 UI）

> 全部画面由自研 **关升压纯净软 SPI 驱动** 绘制，彻底消除 `IL3820` 面板常见的高压列串扰细线与黑框残影。

| UI 0 · Tickr 巨字 | UI 1 · Tickr + K 线 | UI 2 · Tickr + 走势 |
| :---: | :---: | :---: |
| <img src="docs/photos/ui0_tickr_big.jpg" width="260" alt="UI 0 Tickr 巨字"/> | <img src="docs/photos/ui1_tickr_kline.jpg" width="260" alt="UI 1 Tickr K线"/> | <img src="docs/photos/ui2_tickr_spark.jpg" width="260" alt="UI 2 Tickr 走势"/> |
| 超大号粗体报价 + 周期涨跌徽标 | 左黑侧栏（±% / 品种 / 周期）+ 24 根 OHLC 蜡烛图 | 左黑侧栏 + 交错斜向网点走势面积图 |

| UI 3 · Pro K 线 | UI 4 · Swiss 面积 |
| :---: | :---: |
| <img src="docs/photos/ui3_pro_kline.jpg" width="320" alt="UI 3 Pro K线"/> | <img src="docs/photos/ui4_swiss_area.jpg" width="320" alt="UI 4 Swiss 面积"/> |
| 全宽 24 根专业 K 线 + 顶部 4 品种导航栏 + 右侧坐标轴 | 瑞士极简全宽面积走势图 + 美股 / 加密自适应刻度 |

### 真实显存（`296×128` 1-bit）像素级总览

![全部 5 套 UI 真实显存预览](screenshots/ALL_UI_Preview.png)

> 原始 `1:1`（`296×128`）与 `3×` 高清单图均保存在 [`screenshots/`](screenshots/) 目录。

---

## 二、核心特性

### 1. 极致省电架构（`1000 mAh` 实测可用 `4.5 ~ 9 个月`）
- **零常驻 Wi-Fi**：彻底取消常驻 AP / WebServer / mDNS，仅在定时刷新或手动切换周期时短暂唤醒射频，数据到手立刻 `WIFI_OFF + forceSleepBegin()`。
- **Wi-Fi 智能秒连缓存**：将已关联路由器的 `BSSID + 信道 + 静态 IP/网关/DNS` 存入 RTC 内存与原子 LittleFS（`/wifi_fast.bin`），跳过 13 信道扫描与 DHCP 协商，Wi-Fi 连接耗时从 **`3,843 ms` 骤降至 `1,046 ~ 1,087 ms`**（超时 `2.2s` 自动回退全扫描 DHCP，IP 冲突自动清缓存自愈）。
- **HTTP `Date:` 0ms 免费授时**：直接用纯整数算法解析行情响应自带的 RFC-7231 `Date:` 头校准 UTC 时钟，彻底省去每次醒来 `0.5 ~ 1.5s` NTP 等待耗电。
- **深睡全链路裁剪**：
  - 默认 `WAKE_NO_RFCAL`（省去开机 `250 ms` `300 mA` RF 校准尖峰，每 24 次唤醒或失败后自动补一次 `WAKE_RF_DEFAULT`）+ `ESP.deepSleepInstant()`；
  - 定时静默唤醒跳过不显示的 `SHT30` 采样（仅 `2.5 ms` ADC 测电），开机 USB 握手窗缩至 `35 ms`（检测到串口数据自动延至 `450 ms`）；
  - 帧缓冲 FNV-1a 哈希与上次一致时（如美股周末休市、持续断网）**`0 ms` 跳过 `2s` 墨水屏全刷**；
  - 画面已干净时进深睡调用 `hibernateOnly()`（仅发 `0x10 0x01`，`< 20 ms`），避免多余全刷；
  - 支持 `1m / 3m / 5m / 10m / 15m / 1h / 4h / 8h` 定时刷新（4h / 8h 通过 RTC 槽 `64..67` 分段接力深睡，中间段 `WAKE_RF_DISABLED` 仅醒 `5 ms`）；持续断网 3 次后温和退避至 `2×` 间隔（上限 4h）。
- **GPIO 漏电清零 (`idleEpdPins()`)**：每次刷屏或传感器采样后立即将 `GPIO 13/14` 拉低阻断向断电 `SHT30` ESD 二极管反灌，并将 `GPIO 15 (EPD_CS)` 切 `INPUT` 消除 `3.3V / 10kΩ = 0.33 mA` 常驻下拉漏电。

### 2. 工业级鲁棒性与抗死机设计
- **关升压纯净软 SPI 驱动 (`IL3820`)**：在 `±15V` 升压泵完全关闭状态下，通过直接寄存器软 SPI（`GPOS/GPOC`）执行单次 `0x4E=0 / 0x4F=0 / 0x24` 连续 `4,736 B` 写显存；刷新并 `0xC3` 关闭升压泵后再同步乒乓显存第二帧，**彻底根治列串扰反色细线与第 142 行 `BUSY` 锁死白屏**。
- **4KB 主栈防溢出根治**：全链路采用零堆静态复用缓冲（`gSharedFrameBuf` 在联网与绘图间安全复用，为 BearSSL 腾出 `33 KB+` 可用堆）、零栈结构体清零 `clearMarketSnapshot()`、`__attribute__((noinline))` 拆帧及 USB 指令顶层延迟调度；联网主栈进入 BearSSL 前压低至 `608 B`，连续 12 次 TLS 握手后 `ESP.getFreeContStack()` 稳守 **`1,216 B`**，彻底消灭隐形栈溢出伪装成的 `Soft WDT reset`。
- **全文件原子落盘**：`/btc_cfg.json`、`/mkt_tf0..3.bin`、`/net_state.bin`、`/wifi_fast.bin` 全部采用 `.tmp` 写入校验 + `LittleFS.rename()` 原子替换与断电恢复，按 `RST` 或拔电绝不损毁 Wi-Fi 凭证。
- **断网感知与持久化**：Wi-Fi 不可用时自动在左侧栏顶部显示「网络已断开」（已连网但单品种拉取失败显示「行情获取失败」），并通过变化才写盘的 `/net_state.bin` 跨 `RST` / 深睡可靠保留，直到重新联网同步成功自动消除。
- **电池防误保护**：`24` 次 ADC 采样去 2 极大 + 2 极小截尾均值滤波，并需 `15 ms` 后二次复核低于 `3.30V` 才进入低电保护休眠，防止单次毛刺误关机。

### 3. 免代理国内直连数据源
| 品种 | 类别 | 主数据源 | 备用数据源 | 解析方式 |
| :--- | :--- | :--- | :--- | :--- |
| **`BTC`** / **`ETH`** | 加密货币 | Gate.io Spot API (`HTTPS`) | Binance Vision (`HTTPS`，失败自动熔断 5 分钟) | 静态 `gHttpBuf` 零 `String` 解析 + `BearSSL::Session` 复用 |
| **`NVDA`** / **`QQQ`** | 美股 / ETF | 腾讯财经 `proxy.finance.qq.com` (**免 TLS 明文 HTTP**) | `web.ifzq.gtimg.cn` (`HTTPS`) | 零堆流式直解（`usMinute` 分时 & `fqkline/get` 日线） |

---

## 三、物理按键与操作指南

外壳正面共 3 颗白色微动按键（横屏倒置 `rotation = 3`，按键位于**左上角**时，从左至右依次为）：

| 物理位置 | 硬件引脚 | 功能 | 说明 |
| :--- | :---: | :--- | :--- |
| **左键（按键 1）** | `RST` | 硬件复位 / 唤醒深睡 | 深睡状态下短按立刻唤醒，进入 **60 秒可操作窗口**（每次按键顺延 60 秒，无操作自动重回深睡） |
| **中键（按键 2）** | `GPIO 0`（与 `EPD_DC` 复用） | **切换趋势周期** (`15M → 1H → 4H → 1D`) | 支持 **`420 ms` 连按合并**（连按多下直达目标周期不浪费中间联网）；2 分钟内同周期缓存直接 `0.7s` 秒切；需联网时自动展示 **3 阶段加载进度条**（`加载中... 30%` → `同步中... 72%` → 完成）并仅同步当前单品种（约 `3.7 ~ 4.5s`） |
| **右键（按键 3）** | `GPIO 3 (RX)` / `GPIO 5` | **离线秒切品种** (`BTC → ETH → NVDA → QQQ`) | 100% 读取本地 LittleFS 按周期离线缓存 + `0.68s` 极速局刷，**0 Wi-Fi 耗电** |

> **⚠️ 硬件安全提示**：
> - `GPIO 0` 同时为 ESP8266 串口下载模式脚，**切勿按住中键按 `RST`**（会进入刷机等待态）；如需强制唤醒并阻止自动深睡，请**按住右键（最右侧按键）再按 `RST`**。
> - 固件已内建 `waitKey2Released()` 与 `OUTPUT_OPEN_DRAIN` 保护，刷屏前必等中键彻底松开，杜绝手指按压短路 `EPD_DC` 导致的屏控死锁。

---

## 四、免安装 USB 网页控制台 (`TickrEInk_USB_Console.html`)

日常独立运行 **零常驻 Wi-Fi**；需要配网、换主题或调参时：

1. 用 Type-C / Micro-USB 数据线将墨水屏连接到电脑。
2. 用 **Chrome 或 Edge** 浏览器直接双击打开项目根目录的 [`TickrEInk_USB_Console.html`](TickrEInk_USB_Console.html)（纯单文件离线运行，无需联网或安装驱动/软件）。
3. 点击右上角 **「连接设备 (USB 串口)」**，选择 `USB-SERIAL CH340` 串口：
   - 网页通过 Web Serial 自动脉冲 `RTS` 唤醒深睡中的开发板并完成握手；
   - 连接期间自动暂停深睡，支持实时配置 **Wi-Fi 凭证、4 品种切换、4 周期切换、5 套 UI 主题、刷新间隔（1m~8h）、自动轮播、电源模式、旋转方向、强制洗屏 / 深度洗屏、查看实时电池电压与 SHT30 温湿度**；
   - 调参完成后点击 **「立即进入深睡省电」** 或直接拔线按一次 `RST` 即可恢复极低功耗独立运行。

<p align="center">
  <img src="docs/photos/usb_console.jpg" width="380" alt="TICKR E-INK 离线 USB 网页控制台截图"/>
</p>

---

## 五、实测功耗与续航数据

全部数据于 `ESP8266EX @ 160MHz` + `GDEM029A01 2.9"` 实机（`v7.0-USB`）通过串口精确打点测得：

| 指标 | 优化前 (`v6.9-USB`) | 优化后 (`v7.0-USB`) | 改善 |
| :--- | :---: | :---: | :---: |
| **Wi-Fi 关联耗时** | `3,843 ms`（全扫描 + DHCP） | **`1,046 ~ 1,087 ms`**（BSSID + 静态 IP） | **-72.7%** |
| **UTC 时钟同步耗时** | `500 ~ 1,500 ms`（NTP） | **`0 ms`**（HTTP `Date:` 免费授时） | **-100%** |
| **深睡整点唤醒总清醒耗时** | `~9 ~ 11 s` | **`3.90 s`**（Wi-Fi 仅开启 **`1.54 s`**） | **单次功耗 -65%+** |
| **干净画面进深睡前耗时** | `2.0 s`（重复全刷） | **`< 20 ms`**（`hibernateOnly()`） | **省 2 秒全刷** |
| **BearSSL TLS 握手后 4KB 主栈余量** | 曾压至溢出 | 稳守 **`1,216 B ~ 2,592 B`** | **0 软狗重启** |

### 续航估算（`1000 mAh` 锂电，1 小时刷新 + 不轮播 + 深度省电）

| 停留标的 | 单次唤醒耗电 | 每日唤醒 (24次) | 整板深睡底噪 (`0.05~0.15 mA`) | 日均总耗电 | **预计实际续航** |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **`NVDA / QQQ`（美股 HTTP）** | `~0.059 mAh` | `~1.4 mAh/天` | `1.2 ~ 3.6 mAh/天` | `~2.6 ~ 5.0 mAh/天` | **约 5.5 ~ 9 个月** |
| **`BTC / ETH`（加密 HTTPS）** | `~0.087 mAh` | `~2.1 mAh/天` | `1.2 ~ 3.6 mAh/天` | `~3.3 ~ 5.7 mAh/天` | **约 4.5 ~ 7 个月** |

> 整板深睡底噪取决于开发板 LDO 稳压芯片静态电流与锂电自然自放电；周末美股休市同帧跳刷与断网退避会进一步延长续航。

---

## 六、硬件规格与 GPIO 引脚表

| 硬件模块 | 规格 |
| :--- | :--- |
| **主控** | `ESP8266EX`（`160 MHz`，80KB DRAM，4MB Flash `eagle.flash.4m2m.ld` + LittleFS） |
| **墨水屏** | `2.9"` 黑白电子纸 `GDEM029A01 / GDEH029A1`（`IL3820`，`296 × 128`） |
| **传感器** | 板载 `SHT30 / GXHT30`（I2C `0x44`）+ `A0` 电池分压检测（`GPIO 12` 供电开关） |
| **USB 串口** | `CH340`（烧录与通信统一锁定 `115200` 波特率，避免丢包） |

| GPIO | 信号 | 复用与注意事项 |
| :---: | :--- | :--- |
| `GPIO 15` | `EPD_CS` | 启动须下拉低电平；空闲切 `INPUT` 消除 `0.33 mA` 下拉漏电；读 `SHT30` 前须拉 `HIGH` |
| `GPIO 0` | `EPD_DC` + **中键** | 高危复用！刷屏前摘除中断并等松手，采用开漏上拉驱动 |
| `GPIO 2` | `EPD_RST` | 墨水屏硬件复位脚 |
| `GPIO 4` | `EPD_BUSY` | 高电平表示刷新中（`0x10` 深睡态高电平属正常） |
| `GPIO 13` / `14` | 软 SPI `MOSI/SCK` + I2C `SDA/SCL` | 空闲拉 `OUTPUT LOW` 防止向断电 `SHT30` 反灌漏电 |
| `GPIO 12` | 电池分压 + `SHT30` 电源开关 | 采样时拉 `HIGH`，完毕立刻拉 `LOW` 并设 `INPUT` |
| `GPIO 3` / `5` | `UART0 RX` + **右键** | 保持 `115200` 全双工 + 内部上拉，通过 `USS(0) & USRXD` 检测 `>= 22 ms` 低电平零冲突共存 |
| `GPIO 16` | `WAKE`（短接至 `RST`） | 深度睡眠定时唤醒 |

### RTC User Memory 槽位规划（零冲突）
- **槽 `64..67` (`16 B`)**：`RtcSleepRelay` — 4h/8h 分段深睡剩余秒数 + `wakeCount`（每 24 次校准一次 RF）
- **槽 `72..81` (`40 B`)**：`WifiFastCache` — SSID+密码 FNV-1a 哈希 + IP/网关/掩码/DNS + BSSID + 信道
- **槽 `88..91` (`16 B`)**：`RtcFrameState` — 上次上屏帧缓冲 FNV-1a 哈希（供深睡同帧 `0 ms` 跳过）

---

## 七、快速上手：在线一键刷机 / 命令行烧录 / 源码编译

### 方式 A：浏览器在线一键刷入（最推荐 ⭐，免装 Python / PlatformIO）

1. 用数据线将墨水屏连接到电脑（如首次使用未识别串口，先装 [CH340 驱动](https://www.wch.cn/downloads/CH341SER_EXE.html)）。
2. 用 **Chrome 或 Edge** 打开 👉 **[在线一键刷机 &amp; USB 控制台](https://2848823170.github.io/esp8266-tickr-eink/)**。
3. 点击 **「⚡ 一键刷入 v7.0-USB 最新固件」**，选择 `CH340` 串口，等待约 35 秒自动刷完重启。
4. 点击下方 **「🔌 连接墨水屏」**，直接输入 2.4GHz Wi-Fi 名称与密码、选好 UI 主题即可拔线使用！

### 方式 B：命令行 `esptool` 直接刷入预编译固件

安装 `esptool`（`pip install esptool`）后，将 `COM7` 替换为你的设备端口：

```bash
esptool --port COM7 --baud 115200 write-flash 0x0 backup/tickr_eink_v7_lowpower_verified.bin
```

> 刷写 `0x0` 主固件区域**不会擦除** LittleFS 中已保存的个人 Wi-Fi 配置（位于 `0x200000`）。

### 方式 C：使用 PlatformIO 从源码编译烧录

```bash
# 1. 编译
pio run

# 2. 烧录到开发板（修改 platformio.ini 中的 upload_port 或通过参数指定）
pio run -t upload --upload-port COM7

# 3. 查看串口日志
pio device monitor -b 115200 -p COM7
```

> 若修改了中文提示点阵（`include/zh_bitmaps.h`），可运行 `python tools/gen_zh_bitmaps.py` 重新生成。

---

## 八、目录结构

```text
esp8266-btc-eink/
├── platformio.ini                      # PlatformIO 配置 (ESP8266 160MHz, LittleFS, PROGMEM 字库优化)
├── src/
│   └── main.cpp                        # 主流程：零常驻 Wi-Fi 调度、按键引擎、USB 串口协议、RTC 深睡接力
├── include/
│   ├── board_pins.h                    # 引脚定义、GPIO 漏电隔离、24 次截尾滤波 ADC、SHT30 驱动
│   ├── config_store.h                  # LittleFS 原子落盘配置存储 (/btc_cfg.json)
│   ├── btc_client.h                    # 零堆流式行情客户端、HTTP Date 授时、Wi-Fi 秒连缓存、原子行情缓存
│   ├── eink_ui.h                       # 关升压软 SPI IL3820 驱动 + 5 套 UI 渲染引擎 + 帧哈希跳刷
│   └── zh_bitmaps.h                    # 12px 1-bit 中文字模点阵 (PROGMEM)
├── tools/
│   └── gen_zh_bitmaps.py               # 中文 1-bit 点阵生成脚本
├── backup/
│   └── tickr_eink_v7_lowpower_verified.bin  # 最新实机验证预编译固件 (可直接 esptool 烧录)
├── docs/photos/                        # 5 套 UI 实机拍照图 + USB 控制台截图 (已清除 EXIF 并脱敏)
├── screenshots/                        # 5 套 UI 真实显存像素级导出 (1:1 & 3x & 总览拼图)
├── index.html                          # GitHub Pages 在线一键刷机 (esptool-js) + USB 控制台合一页
├── vendor/esptool-js.bundle.js         # 官方 esptool-js 离线内置包 (免受国内 CDN 波动影响)
├── TickrEInk_USB_Console.html          # 单文件免安装本地离线 USB Web Serial 控制台
├── AI_HANDOFF_DEVICE_GUIDE.md          # 16 条硬件/ESP8266/BearSSL 实测踩坑深度指南
└── README.md                           # 本项目文档
```

---

## 九、更多技术细节

完整的 16 条 ESP8266 / IL3820 / BearSSL Core 3.1.2 实机踩坑分析与底层寄存器调试记录，请参阅：
👉 **[`AI_HANDOFF_DEVICE_GUIDE.md`](AI_HANDOFF_DEVICE_GUIDE.md)**

---

*Built with ❤️ by Rick · Powered by ESP8266EX & 2.9" E-Ink*
