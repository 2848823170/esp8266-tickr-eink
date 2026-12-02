# ESP8266 2.9" 墨水屏开发板硬件规格、避坑手册与 AI 交接文档

> **用途说明**：本文档汇总了当前接入 Windows 电脑 `COM7` 端口的墨水屏开发板的**实测硬件参数、精确引脚表、已踩过的 16 个核心硬件/软件大坑、实测可用免代理 API、PlatformIO 编译模板与固件恢复命令**。可直接全文发送给其他 AI 编程助手，让其零试错直接开始二次开发。

---

## 1. 设备硬件身份与实测参数

| 项目 | 实测确认信息 |
| :--- | :--- |
| **硬件原型** | 甘草酸不酸 天气墨水屏 / 口袋墨水屏阅读器（开源参考：`https://gitee.com/Lichengjiez/weather-ink-screen`） |
| **主控芯片** | `ESP8266EX`（80MHz / 160MHz，26MHz 晶振，80KB DRAM，4KB `cont` 栈） |
| **Flash 闪存** | `4MB`（Manufacturer `0x5e`, Device `0x4016`，推荐分区表 `eagle.flash.4m2m.ld` + `LittleFS`） |
| **设备 MAC** | `XX:XX:XX:XX:XX:XX`（实机刷录日志可见） |
| **USB 转串口** | `WCH CH340`（`USB\VID_1A86&PID_7523`），当前端口 **`COM7`** |
| **墨水屏型号** | **2.9 寸 A01 黑白电子纸（`GDEM029A01 / GDEH029A1`）**，分辨率 **`296 × 128`** |
| **墨水屏驱动** | `GxEPD2` 库的 **`GxEPD2_290`**（已从原厂固件二进制中 100% 核对全刷/局刷 LUT 字节完全一致） |
| **板载温湿度** | `SHT30 / GXHT30`（I2C 地址 `0x44`，已实测通过 CRC-8 校验读取正常） |
| **电池检测** | 板载锂电池充放电管理 + `A0` 分压采样电路（供电受 `GPIO12` 控制，实测 `3.77V ~ 4.20V`） |
| **扩展接口** | 主板背面带 MicroSD 卡槽（与墨水屏共用 SPI），外壳正面带 3 颗物理微动按键 |

---

## 2. 完整 GPIO 引脚定义表（务必注意复用冲突！）

| ESP8266 GPIO | 功能分配 | 复用冲突与注意事项 |
| :---: | :--- | :--- |
| **`GPIO 15`** | 墨水屏 `CS`（片选） | 启动时须保持低电平（板载下拉，勿强拉高） |
| **`GPIO 0`** | 墨水屏 `DC` + **中间按键（按键2）** | **高危复用！** 刷屏时须为 `OUTPUT` 且**必须摘除中断**；空闲时设为 `INPUT_PULLUP` |
| **`GPIO 2`** | 墨水屏 `RST`（屏幕复位） | 启动时须为高电平 |
| **`GPIO 4`** | 墨水屏 `BUSY`（忙状态输入） | 高电平表示屏幕内部正在刷新 |
| **`GPIO 13`** | 硬件 SPI `MOSI` + I2C `SDA`（SHT30） | **SPI / I2C 复用！** 调完 `Wire.begin(13, 14)` 后必须调 `SPI.begin()` 归还给墨水屏 |
| **`GPIO 14`** | 硬件 SPI `SCK` + I2C `SCL`（SHT30） | **SPI / I2C 复用！** 同上 |
| **`GPIO 12`** | 外设供电开关（电池分压 + SHT30 电源） | 采样前拉高 `HIGH` 等 3ms，采样完毕务必拉低并设为 `INPUT` 防止电池漏电 |
| **`A0`** | 电池电压 ADC 输入（0~1V） | 换算公式：`volts = analogRead(A0) * 0.0009765625f * 5.607f` |
| **`GPIO 5`** | 按键3（V2.2 及早期硬件） / SD 卡 `CS` | `INPUT_PULLUP`，空闲高电平，按下拉低 |
| **`GPIO 3`** | `UART0 RX` / **按键3（V2.3/V2.4 硬件）** | 用 `Serial.begin(115200, SERIAL_8N1, SERIAL_TX_ONLY)` 释放后可正常作为 `INPUT_PULLUP` 按键与中断输入 |
| **`GPIO 1`** | `UART0 TX`（串口日志输出） | 波特率 `115200` |
| **`GPIO 16`** | 深度睡眠唤醒（已短接至 `RST`） | 支持 `ESP.deepSleep(us, WAKE_RF_DEFAULT)` 定时唤醒 |
| **`RST`** | **硬件复位按键（按键1）** | PCB 硬件直连 ESP8266 复位脚，不可软件重映射 |

> **外壳按键物理位置（当屏幕正向 `rotation = 1`、三颗白色按键位于右下角时）**：
> 从左到右依次为：**左1（`GPIO5 / GPIO3`）**、**中键（`GPIO0`）**、**最右（硬件 `RST`）**。

---

## 3. 十六大实机避坑指南（全部为真机踩坑实证）

### 坑 1：CH340 串口波特率千万不要设 921600 / 460800
- **现象**：使用 `esptool read-flash` 在 `921600` 或 `460800` 下会丢字节报错 `Corrupt data`。
- **避坑**：`platformio.ini` 与 `esptool` 统一锁定 **`115200`** 波特率（压缩烧录 550KB 固件约 35 秒，100% 稳定）。

### 坑 2：`U8g2_for_Adafruit_GFX` 切换字体必出“黑斑/黑块”
- **根因**：`U8g2_for_Adafruit_GFX.cpp` 第 588 行 `u8g2_SetFont()` 每次切换不同字号都会把 `is_transparent` 偷偷重置为 `0`（不透明），而默认 `bg_color = 0`（`GxEPD_BLACK`），导致白底黑字全变成实心黑方块！
- **避坑**：封装一个 `selectFont()` 辅助函数，**每次 `u8g2.setFont(font)` 之后必须紧接着调用**：
  ```cpp
  u8g2.setFont(font);
  u8g2.setFontMode(1);            // 必须放在 setFont 之后！
  u8g2.setForegroundColor(fg);
  u8g2.setBackgroundColor(bg);
  ```

### 坑 3：`U8g2_for_Adafruit_GFX` 在 ESP8266 上默认把字库塞进 DRAM
- **根因**：原版 `u8g2_fonts.h` 只对 AVR 启用了 `PROGMEM`，在 ESP8266 上会把所有字库放进宝贵的 80KB DRAM（瞬间吃掉 11KB+ 内存），导致 BearSSL TLS 握手因堆不足失败。
- **避坑**：在 `platformio.ini` 中加入以下 `build_flags` 将字库全部移入 Flash（`.irom0.text`）：
  ```ini
  build_flags =
      -D PIO_FRAMEWORK_ARDUINO_LWIP2_LOW_MEMORY
      -D U8X8_PROGMEM=PROGMEM
      -D "u8x8_pgm_read(adr)=pgm_read_byte(adr)"
      -D "U8X8_FONT_SECTION(name)=__attribute__((section(\".irom0.text.\" name)))"
  ```

### 坑 4：2.9 寸 A01 四周容易残留黑边
- **避坑**：每次全刷 `display.init(0, true, 10, false)` 之后，向墨水屏边界波形寄存器发送指令 `0x3C`、数据 `0x33`（即原厂 `xiaobian()` 函数），即可让四周白边干净无黑框。

### 坑 5：重复调用 `display.init()` + `display.powerOff()` 导致切屏高达 3~4 秒
- **现象**：每次局部刷新前都调 `display.init()` 且刷完立刻 `display.powerOff()`，会导致屏控反复软复位、清 RAM、重新升压，局刷延迟飙到 2.5~3.5 秒。
- **避坑**：
  - 仅开机/全刷时调用 `display.init(0, fullInit, 10, false, SPI, SPISettings(8000000, MSBFIRST, SPI_MODE0))`（`8MHz` 稳定 SPI + `160MHz` CPU），连续切换直接调用 `display.display(true)` 走热态全帧局刷，并可向寄存器 `0x32` 写入 15 帧丝滑快刷波形（末尾 4 字节时序 `0x12, 0x13, 0x33, 0x11`），将整屏局刷进一步压低至 **~360ms**！
  - 空闲 **15 秒**无操作后再自动调用一次 `display.powerOff()` 关闭升压泵护屏；每累计 12 次局刷（网页端可调）自动做一次全刷去残影。

### 坑 6：`GPIO 0` 与墨水屏 `DC` 共用导致按键中断狂触发或「屏幕死机」
- **血泪根因（原厂 `xz014_02A3.ino` 第 13 行明文警告）**：`GPIO 0` 同时是「中键」和墨水屏 `DC` 脚。如果按下中键瞬间手指还没松开（约 80~150ms）就开始用推挽 `OUTPUT HIGH` 驱动 `DC` 刷屏，手指会直接把 `DC` 对地短路，导致墨水屏芯片 `IL3820` 误收指令进入硬件死锁（`屏幕死机`）甚至拉低 3.3V 复位！另外 `GPIO 0` 也是 ESP8266 烧录启动脚，**绝不能按住中键按 `RST`**（会进入 UART 刷机模式彻底卡死；深睡唤醒只能按住「左1键」再按 `RST`）。
- **避坑**：
  - 每次操作 SPI / 墨水屏前，先 `detachInterrupt(0)`，然后 **等待 `GPIO 0` 稳定回到 `HIGH`（松手 14ms）** 再切输出！
  - 将 `EPD_DC (GPIO 0)` 设为 **`OUTPUT_OPEN_DRAIN` + 内部上拉**（`GPF(0) |= (1 << GPFPU)`），即使刷屏途中误按中键也仅流过 <0.5mA，绝不短路重启；同时监测 `EPD_BUSY` 与刷新耗时（异常 `<150ms` 或 `>2500ms` 自动硬件拉低 `EPD_RST` 自愈）。
  - 刷屏结束后恢复 `pinMode(0, INPUT_PULLUP)`、`delayMicroseconds(300)`，调用 **`GPIO_REG_WRITE(GPIO_STATUS_W1TC_ADDRESS, BIT(0))`** 清残留硬件标志后再 `attachInterrupt`。
  - 读取 `SHT30`（`readSensors()`）同样须套上 `detach/attach` 保护！

### 坑 7：V2.3/V2.4 主板按键3 接在 `GPIO 3 (RX)` 上
- **坑点**：普通 `Serial.begin(115200)` 会把 `GPIO 3` 复用成 `U0RXD`，此时读取 `GPIO 3` 电平会异常。
- **避坑**：若不需要串口接收指令，使用 **`Serial.begin(115200, SERIAL_8N1, SERIAL_TX_ONLY)`**，这样既保留 `COM7` 115200 串口日志输出，又完整释放 `GPIO 3` 给 `pinMode(3, INPUT_PULLUP)` 和下降沿中断！

### 坑 8：ESP8266 仅有 4KB 主栈 + BearSSL 3.1.2 隐藏 15 秒超时、Soft WDT 重启与 33KB OOM 崩溃
- **实机抓包确认的三大 Core 3.1.2 暗坑**：
  1. **`WiFiClientSecure::setTimeout()` 漏透传**：ESP8266 Core 3.1.2 的包装类未覆盖 `setTimeout()`，导致内部 `WiFiClientSecureCtx::_timeout` 永远卡在 `15000ms (0x3a98)`。必须继承 `BearSSL::WiFiClientSecure` 并操作受保护指针 `_owned->setTimeout(ms)`。
  2. **BearSSL `_run_until` 触发 `Soft WDT reset (rst=3)`**：握手等待只调 `optimistic_yield(100)` 不喂软狗。必须在 `setup()` 注册 `schedule_recurrent_function_us([](){ ESP.wdtFeed(); return true; }, 250000);` 且在空闲 `loop()` 末尾调用 `delay(1)`。
  3. **`BearSSL (22.5KB)` + `https.getString() (9KB)` + `ESP8266mDNS (3KB)` 叠加耗尽 33KB 堆**：会触发 `MDNSResponder::_updateProbeStatus()` 异常重启 (`rst=2`)！
- **避坑**：
  - 移除 `ESP8266mDNS`；`ESP8266WebServer` 调用 `server.keepAlive(false)` 防止浏览器持久连接阻塞；
  - 绝不在局部栈上定义大结构体；HTTPS 响应改用 `http.useHTTP10(true)` 直接流式读入**静态 BSS 缓冲区**，读完立刻 `https.end(); client.reset();` 释放全部 22.5KB BearSSL 后再解析 JSON（或对大 JSON 做零堆流式直解，并用 `BearSSL::Session` 缓存会话提速）。
  - 腾讯美股接口优先走免 TLS 明文 HTTP：`http://proxy.finance.qq.com/ifzqgtimg/appstock/app/usMinute/query?code=usNVDA.OQ` 与 `http://proxy.finance.qq.com/ifzqgtimg/appstock/app/fqkline/get?param=usNVDA.OQ,day,,,25,qfq`（0 BearSSL 内存消耗，零泄漏！）。

### 坑 9：`WIFI_MODEM_SLEEP` 会让局域网网页控制台响应卡顿 0.5~1.5 秒
- **避坑**：插电常亮或带局域网 Web 控制台的场景下，连上 Wi-Fi 后设置 **`WiFi.setSleepMode(WIFI_NONE_SLEEP)`**，网页 HTTP 响应延迟可从 1000ms+ 降至 **45~85ms**。（仅在纯电池整点深睡模式才考虑低功耗关闭 Wi-Fi）。

### 坑 10：国内免代理网络实测可用的 HTTPS/HTTP 接口坑点 & 假死避坑
- **加密货币（免代理 TLS 1.2 实测通过）**：
  - **推荐主源 Gate.io**：`https://api.gateio.ws/api/v4/spot/candlesticks?currency_pair=BTC_USDT&interval=1h&limit=25`（仅 2.3KB，国内直连最稳定）
  - **备用源 Binance Vision**：`https://data-api.binance.vision/api/v3/klines?symbol=BTCUSDT&interval=1h&limit=25`（**坑点**：国内部分路由器上会间歇性超时卡死；务必将 `HTTPClient` 超时控制在 `<= 2800ms` 并优先用 Gate.io，否则阻塞主循环导致按键和网页同时卡死！）
- **美股 / ETF（国内直连实测通过）**：
  - 腾讯美股分时：`https://web.ifzq.gtimg.cn/appstock/app/usMinute/query?code=usNVDA.OQ`
  - 腾讯美股日线：`https://web.ifzq.gtimg.cn/appstock/app/fqkline/get?param=usNVDA.OQ,day,,,25,qfq`
  - **注意两个坑**：① 必须直接用 **`https://`**（`http://` 会返回 `302` 跳转）；② 纳斯达克标的必须带 **`.OQ` 后缀**（如 `usNVDA.OQ`、`usQQQ.OQ`），不带 `.OQ` 只返回 2 条数据！
- **超长深睡（4h / 8h）坑点**：ESP8266 单次 `ESP.deepSleep()` 硬件上限约 3.5 小时，实现 4h / 8h 深睡需用 `ESP.rtcUserMemoryWrite()` 存剩余秒数，每段最多睡 `7200s`（中间段使用 `WAKE_RF_DISABLED` 唤醒 5ms 静默接力，几乎零耗电）。
- **Wi-Fi 已记忆凭证**：ESP8266 底层 Flash（`0x3FE000`）与 `LittleFS`（`/btc_cfg.json`，位于 `0x200000`）均已保存家里 Wi-Fi，烧录 `0x0` 固件不会擦除 `LittleFS`，新固件直接调 `WiFi.begin()` 或读 `/btc_cfg.json` 即可秒连。

### 坑 11：`IL3820` 面板列串扰竖线（QQQ/ETH 反色竖线）与关升压软 SPI 根治方案
- **现象**：帧缓冲 RAM 100% 干净，但物理屏幕在 `QQQ` 走势图出现 4 条反色竖线，在 `ETH` 右侧 `x ≈ 270` 出现 1 条反色竖线。
- **根因**：① 硬件 SPI 连续突发写入叠加 `±15V` 升压泵开启与 `1/3` 高频竖向网点（`0xB6/0xDB/0x6D`）导致高压串扰；② `ETH` 走势图与右上角涨跌幅框叠在同一物理列时，触发该面板单列驱动串扰。
- **避坑（v6.4~v6.8 已根治）**：
  - 放弃 `GxEPD2` 硬件 SPI 突发驱动，改用静态 `EinkCanvas` + **直接寄存器软 SPI**（`GPOS/GPOC`，~400kHz），在 **±15V 升压泵关闭状态**写完全帧后再短时开启升压刷新并立刻 `0xC3` 关断；刷屏期间短时拉高 `GPIO12` 给共用 `GPIO13/14` 总线的 `SHT30` 供电，防止其断电保护二极管拉弱信号。
  - 面积图阴影改为交错 `1/6` 斜向半色调网点，并将 UI 1 / UI 2 的涨跌幅移入左侧黑色品种侧栏（`x=0..77`，替代冗余 `USD`），避开与走势图共用屏幕列。

### 坑 12：逐行重复发 `0x4E/0x4F/0x24` 会触发 `IL3820` 第 142 行 `BUSY` 锁死变全白
- **现象**：断网提示画面全刷后屏幕突然**全白**，按 `RST` 后又能正常显示；实测逐行写显存在第 142 行发出 `0x4F 0x8E 0x00` 瞬间，`EPD_BUSY` 异常跳高 ~130ms 甚至永久锁死，导致后续 `0xC0 / 0xC4` 指令被吞。
- **避坑（v6.8 最终版已根治）**：
  - 写显存必须采用**单次 `0x4E=0 / 0x4F=0 / 0x24` + 连续 4736 字节软 SPI 写入**（与原厂协议一致，耗时仅 `104ms`，比逐行还快 ~40ms），全刷前做干净的 `epdHardwareReset() + 0x12`（总耗时 `~2.0s`），局刷跳过复位（`~0.7s`）；**且第二遍乒乓显存同步必须放在关闭升压泵（`0xC3`）之后**，避免高压开启状态下写乒乓显存导致切页局刷产生细线回归。
  - 屏控进深睡（`0x10 0x01`）后 `EPD_BUSY` 会按规范保持高电平，严禁把 `hibernateAfter=true` 之后的 `BUSY=HIGH` 误判为卡死触发自愈。

### 坑 13：`BearSSL` TLS 握手 28KB 堆 OOM 崩溃（`_installClientX509Validator`）
- **现象**：独立 4736B 帧缓冲 + 4200B `gHttpBuf` 静态数组并存时，TLS 握手剩余堆仅 `28.7KB`，触发 `Unhandled C++ exception: OOM`（`1496B` 分配失败重启）。
- **避坑**：让 `EinkCanvas::buf` 与 `gHttpBuf[4200]` **共用同一块 4736B 静态内存 `gSharedFrameBuf`**（联网期间无需保留旧画布，刷屏前必重绘），静态 DRAM 降至 `44.8KB (54.8%)`，TLS 期间可用堆回升至 **~33.2KB**；同时增加 `tlsHeapAvailable()` 守卫（`freeHeap < 26500 || maxBlk < 17200` 优雅跳过不崩）。

### 坑 14：`GPIO 3 (RX)` 按键与 USB 串口共存，以及硬件 `RST` 清空 RTC 内存
- **双模共存**：保持 `Serial.begin(115200)` 全双工供免安装 USB 网页控制台（`TickrEInk_USB_Console.html`）使用，同时开启 `GPF(3) |= (1 << GPFPU)` 内部上拉，轮询 `USS(0) & (1UL << USRXD)` 检测 `>= 22ms` 持续低电平作为按键 3（与 `<0.06ms` 串口单字节脉冲零冲突）。
- **`RST` 会清 RTC 内存**：本板按物理 `RST`（或 CH340 脉冲 `RTS`）重启后 `rstReason=0`，会清空 ESP8266 RTC User Memory。因此需要跨 `RST`/深睡保留的断网状态（如「网络已断开」+ 最后更新时间），应写入 LittleFS `/net_state.bin` 并**仅在状态变化时落盘**（稳态运行零 Flash 损耗）。另在深度省电模式（`powerMode == 2`）下，手动按 `RST`/上电预留 60 秒唤醒窗口（按键顺延），避免用户误以为按键失效/死机。

### 坑 15：ESP8266 4KB `cont` 主栈隐形溢出覆盖 `g_pcont`，伪装成 BearSSL `Soft WDT reset`
- **血泪现象（v7.0-USB 实机 `addr2line` 活捉）**：看似在 `BearSSL::WiFiClientSecureCtx::_run_until()` 内部触发了 `Soft WDT reset (Exception 4)`，但栈顶打印 `end: 40103514`（`wDev_ProcessFiq`），而不是正常的 `0x3fffffb0`！
- **真凶**：
  1. `br_ssl_client_reset()` 与 `br_ssl_engine_flush()` 并**未**走 BearSSL 第二栈（`StackThunk`），而是直接在 4KB `cont` 主栈上跑 `br_ssl_hs_client_run` + `sha2big_round (896B)` + Wi-Fi 中断帧（`352B`），峰值吃掉 **~1,250B 主栈**。
  2. 如果上层调用链里写了 `snap = MarketSnapshot();`（C++ 临时对象直接吃掉 548B 栈！）或让编译器把多个带 `JsonDocument` / `char url[140]` 的 `inline` 函数内联到同一帧，主栈进入 BearSSL 前就会被压掉 `2,000B+`，进而越界覆盖 `0x3fffefb0` 处的 `g_pcont->pc_suspend` 与 `g_pcont->stack_end`，导致 `cont_can_suspend()` 永久返回 `false`、`optimistic_yield(100)` 失效、3.2 秒后必崩 `Soft WDT reset`！
- **避坑（v7.0-USB 已根治）**：
  - 严禁对大结构体写 `snap = MarketSnapshot();`，改用 `clearMarketSnapshot()`（`memset(static_cast<void*>(&s), 0, sizeof(s))` + `static_assert(std::is_trivially_copyable<...>)`，**0 字节栈消耗**）；
  - 所有重型联网/解析/存盘函数加 `__attribute__((noinline))` 禁止编译器合帧；USB 指令先退出 `handleUsbCommand()` 释放 `JsonDocument` 栈帧后再由 `loop()` 顶层触发联网；
  - 实测优化后进入 BearSSL 前主栈仅占 `608B`，连续 12 次 TLS 握手后 `ESP.getFreeContStack()` 仍稳守 **`1,216 B`** 零越界！

### 坑 16：`v7.0-USB` 极低功耗架构要点与 RTC User Memory 槽位表
- **八项硬件实测省电机制（不改网页配置与协议）**：
  1. **Wi-Fi BSSID + 信道 + 静态 IP 秒连缓存**（RTC 槽 `72..81` + 变化才原子写 LittleFS `/wifi_fast.bin`）：跳过 13 信道全扫描和 DHCP，Wi-Fi 关联从 `3,843 ms` 骤降至 **`1,046~1,087 ms`**（**-73% 射频耗电**），2.2s 未连上自动回退全扫描 DHCP，连上但 0 成功自动清缓存自愈。
  2. **HTTP `Date:` 响应头 0ms 免费授时**：解析行情接口自带的 RFC-7231 `Date:` 头直接 `settimeofday()`，彻底省去每次醒来 0.5~1.5s NTP 等待耗电。
  3. **深睡 `WAKE_NO_RFCAL` + `ESP.deepSleepInstant()`**：默认跳过开机 250ms 300mA 全 RF 校准（每 24 次唤醒或连网失败自动补一次 `WAKE_RF_DEFAULT`）及默认 `deepSleep()` 100ms 尾延。
  4. **GPIO 漏电清零 (`idleEpdPins()`)**：刷屏/采样结束后立即将 `GPIO 13/14` 置 `OUTPUT LOW`（消除向断电 SHT30 ESD 二极管反灌漏电），并将 `GPIO 15 (EPD_CS)` 切 `INPUT` 消除 `3.3V/10kΩ = 0.33mA` 下拉电阻常驻漏电；I2C 采 SHT30 前先拉高 `EPD_CS=HIGH` 避免误敲屏控。
  5. **深睡无人值守精细裁剪**：`fromDeepSleep` 跳过不显示的 SHT30（仅 2.5ms 截尾滤波 ADC 采样 + 低电二次复核）、开机 USB 握手窗缩至 `35ms`（有串口数据自动延至 `450ms`）、帧哈希完全一致时 **0ms 跳过 2 秒全刷**、干净画面休眠仅发 `0x10 0x01` (`hibernateOnly()`) 免 2 秒重复全刷、持续断网温和退避至 2 倍间隔（上限 4h）。
  6. **全链路原子落盘**：`/btc_cfg.json`、`/mkt_tf0..3.bin`、`/net_state.bin`、`/wifi_fast.bin` 全部采用 `.tmp` 写入校验 + `LittleFS.rename()` 原子替换，断电/按 `RST` 绝不丢 Wi-Fi 凭证。
  - **实测结果**：深度省电模式（`powerMode=2`）定时唤醒全流程（上电 → `WAKE_NO_RFCAL` → Fast Wi-Fi → 拉取 NVDA → HTTP `Date` 校时 → 1.88s 全刷 → 休眠）总清醒仅 **`3.90 秒`**（其中 Wi-Fi 射频开启仅 **`1.54 秒`**）。
- **RTC User Memory 槽位规划（零冲突，均在 `0..127` 合法用户区内）**：
  - 槽 `64..67`（16 B）：`RtcSleepRelay`（4h/8h 分段深睡剩余秒数 + `wakeCount` 射频校准计数）
  - 槽 `72..81`（40 B）：`WifiFastCache`（SSID+密码哈希 + IP/GW/Mask/DNS + BSSID + 信道）
  - 槽 `88..91`（16 B）：`RtcFrameState`（上次上屏帧缓冲 FNV-1a 哈希，供深睡同帧 0ms 跳过）

---

## 4. 开箱即用的 `platformio.ini` 模板

```ini
[env:esp12e]
platform = espressif8266
board = esp12e
framework = arduino
board_build.f_cpu = 160000000L
board_build.ldscript = eagle.flash.4m2m.ld
board_build.filesystem = littlefs
upload_port = COM7
upload_speed = 115200
monitor_port = COM7
monitor_speed = 115200
build_flags =
    -D PIO_FRAMEWORK_ARDUINO_LWIP2_LOW_MEMORY
    -D U8X8_PROGMEM=PROGMEM
    -D "u8x8_pgm_read(adr)=pgm_read_byte(adr)"
    -D "U8X8_FONT_SECTION(name)=__attribute__((section(\".irom0.text.\" name)))"
lib_deps =
    zinggjm/GxEPD2 @ ^1.5.9
    olikraus/U8g2_for_Adafruit_GFX @ ^1.8.0
    bblanchon/ArduinoJson @ ^7.2.0
```

**常用工具链**：
- PlatformIO CLI：`pio`（`platformio.org`）
- esptool CLI：`esptool`（`pip install esptool`）

---

## 5. 本地完整备份清单与一键恢复命令

项目根目录：`esp8266-btc-eink/`

| 文件路径 | 说明 |
| :--- | :--- |
| `AI_HANDOFF_DEVICE_GUIDE.md` | 本交接文档（直接发给其他 AI 阅读） |
| `TickrEInk_USB_Console.html` | **单文件免安装电脑 USB 网页控制台**（Chrome / Edge 直接双击打开，基于 Web Serial API 即插即用调参 + 自动唤醒深睡设备） |
| `backup/tickr_eink_v7_lowpower_verified.bin` | **最新实机验证版 v7.0-USB 超低功耗加固固件（唯一保留版本）**（4 品种 `BTC/ETH/NVDA/QQQ` + 右下角 `by Rick` 签名 + BSSID/静态 IP 1.05s 秒连 + HTTP `Date:` 0ms 授时 + `WAKE_NO_RFCAL` + `deepSleepInstant` + `idleEpdPins()` 消除 0.33mA 漏电 + `hibernateOnly()` + 同帧哈希跳刷 + 4KB 主栈防溢出根治 + 全文件原子落盘；深睡整点唤醒全程仅 3.90s、Wi-Fi 仅开 1.54s） |
| `backup/firmware_1MB.bin` *(仅本地保留，已加入 `.gitignore`)* | 开发板最初的原厂 1MB 主固件备份（甘草酸不酸 2.9寸 A01 天气阅读器） |
| `backup/tail_eeprom_rfcal_64KB.bin` *(仅本地保留，已加入 `.gitignore`)* | 开发板最初的 Flash 尾部 64KB 备份（`0x3F0000..0x400000`，含 EEPROM 与 RF 校准区） |

### 一键刷回备份固件命令（PowerShell / Bash）

```bash
# 1. 刷回最新 v7.0-USB 超低功耗加固版固件 (将 COM7 替换为你的实际串口)
esptool --port COM7 --baud 115200 write-flash 0x0 backup/tickr_eink_v7_lowpower_verified.bin

# 2. 刷回本地备份的原版出厂固件（仅本地有 backup/firmware_1MB.bin 时）
esptool --port COM7 --baud 115200 write-flash 0x0 backup/firmware_1MB.bin
```
