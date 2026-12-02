#include <Arduino.h>
#include <Schedule.h>
#include <ESP8266WiFi.h>
#include <time.h>

#include "board_pins.h"
#include "config_store.h"
#include "btc_client.h"
#include "eink_ui.h"

static AppConfig      gCfg;
static EnvReading     gEnv;
static MarketSnapshot gCache[ASSET_COUNT];
static MarketSnapshot gScratchSnap; // 静态复用缓冲区，避免 ESP8266 4KB 主栈溢出
static EinkRenderer   gUi;

// ==================== 硬件外部中断 + UART0 RX 双模按键引擎 ====================
// 兼容两代主板硬件:
//   - V2.2: 按键3 接在 GPIO5 (独立中断)
//   - V2.3/V2.4 (当前实机): 按键3 接在 GPIO3 (与 UART0 RX 共用!)
// 绝妙共存方案: 保持 Serial 全双工(115200)供 USB 即插即用，同时开启 GPIO3 内部上拉 (GPFPU)
// 并通过硬件寄存器 USS(0) 的 USRXD 位检测 >= 22ms 持续低电平(串口单字节低脉冲仅 <0.06ms，零冲突!)
static volatile int16_t  gAssetDelta    = 0; // KEY3 (右键): 切换品种 (BTC/ETH/NVDA/QQQ)
static volatile int16_t  gTfDelta       = 0; // KEY2 (中键): 切换趋势周期 (15m/1h/4h/1d)
static volatile uint32_t gLastIsrMs     = 0;
static volatile uint32_t gBtnTriggerCnt = 0;
static volatile bool     gKey2Touched   = false;
static bool              gPin0Armed     = false;
static bool              gPin5Armed     = false;
static bool              gRxBtnArmed    = false;
static uint32_t          gRxLowSinceMs  = 0;
static uint32_t          gRxHighSinceMs = 0;
static bool              gRxBtnLatched  = false;

static inline bool isRxPinLow() {
  return (USS(0) & (1UL << USRXD)) == 0;
}

void IRAM_ATTR onBtnKey3ISR() {
  uint32_t now = millis();
  if (now - gLastIsrMs >= 75) {
    gLastIsrMs = now;
    gAssetDelta = gAssetDelta + 1; // 按键3 (KEY3 右键): 切换下一个品种
    gBtnTriggerCnt = gBtnTriggerCnt + 1;
  }
}

void IRAM_ATTR onBtnKey2ISR() {
  uint32_t now = millis();
  if (now - gLastIsrMs >= 75) {
    gLastIsrMs = now;
    gTfDelta = gTfDelta + 1; // 按键2 (KEY2 中键 GPIO0): 循环切换趋势周期 15m -> 1h -> 4h -> 1d
    gBtnTriggerCnt = gBtnTriggerCnt + 1;
    gKey2Touched = true;
  }
}

// 轮询 UART0 RX (GPIO3) 物理按键: 持续低电平 >= 22ms 判定为人手按下按键3 (绝不与 0.06ms USB 串口数据冲突!)
static void pollRxSharedButton() {
  if (!gRxBtnArmed) return;
  uint32_t now = millis();
  if (isRxPinLow()) {
    gRxHighSinceMs = 0;
    if (gRxLowSinceMs == 0) gRxLowSinceMs = now;
    if (!gRxBtnLatched && (now - gRxLowSinceMs >= 22UL)) {
      gRxBtnLatched = true;
      noInterrupts();
      if (now - gLastIsrMs >= 90) {
        gLastIsrMs = now;
        gAssetDelta = gAssetDelta + 1;
        gBtnTriggerCnt = gBtnTriggerCnt + 1;
      }
      interrupts();
      // 丢弃按键拉低 RX 期间 UART 硬件产生的 0x00 Break 字节，保持 JSON 协议干净
      while (Serial.available() > 0 && Serial.peek() == 0) {
        Serial.read();
      }
    }
  } else {
    gRxLowSinceMs = 0;
    if (gRxBtnLatched) {
      if (gRxHighSinceMs == 0) gRxHighSinceMs = now;
      if (now - gRxHighSinceMs >= 20UL) {
        gRxBtnLatched = false;
        while (Serial.available() > 0 && Serial.peek() == 0) {
          Serial.read();
        }
      }
    }
  }
}

// 关键防死机保护: 中键(GPIO0)与墨水屏 DC 物理共用!
// 驱动 SPI 前必须确保用户手指已松开中键(GPIO0 稳定高电平 14ms)，否则短路 DC 导致墨水屏芯片死机!
static void waitKey2Released(uint32_t maxWaitMs = 1500UL) {
  pinMode(KEY2_PIN, INPUT_PULLUP);
  if (digitalRead(KEY2_PIN) == HIGH) return;
  uint32_t t0 = millis();
  uint32_t highSince = 0;
  while (millis() - t0 < maxWaitMs) {
    ESP.wdtFeed();
    if (digitalRead(KEY2_PIN) == HIGH) {
      if (highSince == 0) highSince = millis();
      if (millis() - highSince >= 14UL) return;
    } else {
      highSince = 0;
    }
    delay(2);
  }
}

static void onBeforeEpdSpi() {
  if (gPin0Armed) {
    detachInterrupt(digitalPinToInterrupt(KEY2_PIN));
  }
  waitKey2Released(1500UL);
}

static void onAfterEpdSpi() {
  idleEpdPins(); // 刷屏/传感器结束后立刻释放 EPD_CS 下拉与 GPIO13/14，消除常驻漏电
  pinMode(KEY2_PIN, INPUT_PULLUP);
  delayMicroseconds(300);
  GPIO_REG_WRITE(GPIO_STATUS_W1TC_ADDRESS, BIT(KEY2_PIN));
  if (gPin0Armed) {
    attachInterrupt(digitalPinToInterrupt(KEY2_PIN), onBtnKey2ISR, FALLING);
  }
}

static void setupButtonInterrupts() {
  pinMode(KEY2_PIN, INPUT_PULLUP);
  pinMode(KEY3_PIN_5, INPUT_PULLUP);
  // 保持 GPIO3 为 U0RXD (供 USB 串口接收)，同时开启硬件内部上拉，拔掉 USB 电池供电时照样稳定高电平!
  GPF(KEY3_PIN_RX) |= (1 << GPFPU);
  delay(8);

  if (digitalRead(KEY2_PIN) == HIGH) {
    gPin0Armed = true;
    GPIO_REG_WRITE(GPIO_STATUS_W1TC_ADDRESS, BIT(KEY2_PIN));
    attachInterrupt(digitalPinToInterrupt(KEY2_PIN), onBtnKey2ISR, FALLING);
  }
  if (digitalRead(KEY3_PIN_5) == HIGH) {
    gPin5Armed = true;
    GPIO_REG_WRITE(GPIO_STATUS_W1TC_ADDRESS, BIT(KEY3_PIN_5));
    attachInterrupt(digitalPinToInterrupt(KEY3_PIN_5), onBtnKey3ISR, FALLING);
  }
  if (!isRxPinLow()) {
    gRxBtnArmed = true;
  }
}

// 仅检测按键3 (GPIO5 或 GPIO3/RX) 是否在复位时按住! (切勿按住中键 GPIO0 按 RST，会进刷机模式)
static bool isWakeButtonHeldAtBoot() {
  pinMode(KEY3_PIN_5, INPUT_PULLUP);
  GPF(KEY3_PIN_RX) |= (1 << GPFPU);
  delay(5);
  int lowCnt = 0;
  for (int i = 0; i < 12; ++i) {
    if (digitalRead(KEY3_PIN_5) == LOW || isRxPinLow()) lowCnt++;
    delay(4);
  }
  return lowCnt >= 9;
}

// ==================== 运行时状态 ====================
static bool     gCfgDirty        = false;
static uint32_t gCfgDirtyMs      = 0;
static uint8_t  gPartialCount    = 0;
static uint32_t gLastCycleMs     = 0;
static uint32_t gLastEnvMs       = 0;
static uint32_t gLastSyncMs      = 0;
static uint32_t gLastSyncEpoch   = 0;
static uint8_t  gBootResetReason = 0;
static bool     gWifiActive      = false;
static bool     gLastSyncOk      = false;
static char     gLastSyncMsg[128] = "Offline Ready";

// 每个品种的行情时效: 0 = 正常, 1 = Wi-Fi 连不上 (网络已断开), 2 = 已联网但拉取失败
static uint8_t  gAssetState[ASSET_COUNT]   = {0};
static uint32_t gAssetOkEpoch[ASSET_COUNT] = {0};  // 每个品种最后一次成功更新的 UTC 时间
static uint8_t  gSyncFailCount   = 0;               // 连续同步失败次数 (常亮模式下用于退避重试)
static uint32_t gTfAssetFetchedMs[4][ASSET_COUNT] = {{0}}; // 每个(周期,品种)最近成功同步时间 (2分钟内免重复联网)
static const uint32_t WIFI_CONNECT_TIMEOUT_MS = 12000UL;

// 断网/拉取状态持久存储 (LittleFS /net_state.bin，仅状态变化时落盘，几乎零 Flash 损耗，
// 深睡、按 RST 甚至拔电重启都可靠保留「网络已断开」，直到真正连网同步成功才清除)
struct PersistedNetState {
  uint32_t magic;
  uint8_t  assetState[ASSET_COUNT];
  uint8_t  syncFailCount;
  uint16_t checksum;
  uint32_t assetOkEpoch[ASSET_COUNT];
};
static const uint32_t NET_STATE_MAGIC = 0x4E455433UL; // "NET3" (4品种版)
static const char*    NET_STATE_FILE  = "/net_state.bin";
static const char*    NET_STATE_TMP   = "/net_state.tmp";
static uint8_t        gSavedAssetState[ASSET_COUNT] = {0};
static bool           gNetStateLoaded = false;

// 上次实际刷到墨水屏玻璃上的帧哈希 (RTC 槽 88..91)，供深睡定时唤醒时 0ms 跳过像素完全一致的冗余刷屏!
struct RtcFrameState {
  uint32_t magic;
  uint32_t frameHash;
  uint32_t validMarker;
  uint32_t checksum;
};
static const uint32_t RTC_FRAME_MAGIC  = 0x46524D31UL; // "FRM1"
static const uint32_t RTC_FRAME_OFFSET = 88;
static uint32_t       gLastRenderedHash = 0;

static uint32_t calcRtcFrameChecksum(const RtcFrameState& s) {
  return fnv1a32(&s, sizeof(RtcFrameState) - sizeof(uint32_t));
}

static void saveRenderedFrameHash(uint32_t hash) {
  gLastRenderedHash = hash;
  RtcFrameState s = { RTC_FRAME_MAGIC, hash, 1UL, 0 };
  s.checksum = calcRtcFrameChecksum(s);
  ESP.rtcUserMemoryWrite(RTC_FRAME_OFFSET, (uint32_t*)&s, sizeof(s));
}

static uint32_t loadRenderedFrameHash() {
  RtcFrameState s = {};
  ESP.rtcUserMemoryRead(RTC_FRAME_OFFSET, (uint32_t*)&s, sizeof(s));
  if (s.magic == RTC_FRAME_MAGIC && s.validMarker == 1UL && s.checksum == calcRtcFrameChecksum(s)) {
    gLastRenderedHash = s.frameHash;
    return s.frameHash;
  }
  return 0;
}

static uint16_t calcNetStateChecksum(const PersistedNetState& s) {
  uint32_t h = 0x5A3CU ^ s.magic ^ s.syncFailCount;
  for (int i = 0; i < ASSET_COUNT; ++i) {
    h = (h * 33U) ^ s.assetState[i] ^ (s.assetOkEpoch[i] & 0xFFFFU) ^ (s.assetOkEpoch[i] >> 16);
  }
  return (uint16_t)(h & 0xFFFFU);
}

static __attribute__((noinline)) void saveNetStateIfChanged() {
  bool changed = !gNetStateLoaded;
  for (int i = 0; i < ASSET_COUNT; ++i) {
    if (gAssetState[i] != gSavedAssetState[i]) { changed = true; break; }
  }
  if (!changed) return;

  PersistedNetState s = {};
  s.magic         = NET_STATE_MAGIC;
  s.syncFailCount = gSyncFailCount;
  for (int i = 0; i < ASSET_COUNT; ++i) {
    s.assetState[i]   = gAssetState[i];
    s.assetOkEpoch[i] = gAssetOkEpoch[i];
  }
  s.checksum = calcNetStateChecksum(s);
  // 原子落盘: 先写 .tmp 再 rename，防止写入途中断电损毁状态文件
  File f = LittleFS.open(NET_STATE_TMP, "w");
  if (f) {
    bool ok = (f.write((const uint8_t*)&s, sizeof(s)) == sizeof(s));
    f.close();
    if (ok && LittleFS.rename(NET_STATE_TMP, NET_STATE_FILE)) {
      for (int i = 0; i < ASSET_COUNT; ++i) gSavedAssetState[i] = gAssetState[i];
      gNetStateLoaded = true;
    } else {
      LittleFS.remove(NET_STATE_TMP);
    }
  }
}

static __attribute__((noinline)) void loadNetState() {
  if (!LittleFS.exists(NET_STATE_FILE) && LittleFS.exists(NET_STATE_TMP)) {
    LittleFS.rename(NET_STATE_TMP, NET_STATE_FILE);
  }
  File f = LittleFS.open(NET_STATE_FILE, "r");
  if (!f) return;
  PersistedNetState s = {};
  size_t n = f.read((uint8_t*)&s, sizeof(s));
  f.close();
  if (n != sizeof(s) || s.magic != NET_STATE_MAGIC || s.checksum != calcNetStateChecksum(s)) return;
  gSyncFailCount = s.syncFailCount;
  for (int i = 0; i < ASSET_COUNT; ++i) {
    gAssetState[i]      = (s.assetState[i] <= 2) ? s.assetState[i] : 0;
    gSavedAssetState[i] = gAssetState[i];
    if (s.assetOkEpoch[i] > gAssetOkEpoch[i]) {
      gAssetOkEpoch[i] = s.assetOkEpoch[i];
    }
  }
  gNetStateLoaded = true;
}

// 深度省电模式下: 手动按 RST / 上电后先保持唤醒一段时间，期间按键可切换品种，无操作再自动深睡
static const uint32_t DEEP_MODE_AWAKE_MS = 60000UL;
static uint32_t gDeepAwakeUntilMs = 0;

// USB 调参会话保护: 当电脑网页通过 USB 连接时，自动暂停深睡，让用户从容调参并实时预览
static bool     gUsbSession      = false;
static uint32_t gUsbLastRxMs     = 0;
static char     gSerialLine[1024];
static size_t   gSerialPos       = 0;

// ==================== 彻底关闭 / 按需短连 Wi-Fi 引擎 ====================
static void turnWifiOff() {
  WiFi.disconnect(false);
  WiFi.mode(WIFI_OFF);
  WiFi.forceSleepBegin();
  delay(2);
  gWifiActive = false;
}

static void safeReadSensors(bool readSht30 = true) {
  onBeforeEpdSpi();
  readSensors(gEnv, readSht30);
  onAfterEpdSpi();
}

static __attribute__((noinline)) void emitJsonEvent(const char* type, const char* msg) {
  JsonDocument doc;
  doc["type"] = type;
  doc["msg"]  = msg;
  Serial.print("@@");
  serializeJson(doc, Serial);
  Serial.println();
  Serial.flush();
}

static __attribute__((noinline)) void emitStatusJson() {
  JsonDocument doc;
  doc["type"]           = "status";
  doc["ver"]            = "v7.0-USB";
  doc["rxBtnArmed"]     = gRxBtnArmed;
  doc["wifiActive"]     = gWifiActive;
  doc["ssid"]           = gCfg.ssid;
  doc["bat"]            = gEnv.batteryVolts;
  doc["batPct"]         = gEnv.batteryPct;
  doc["tempC"]          = gEnv.shtValid ? gEnv.tempC : -99.0f;
  doc["humiPct"]        = gEnv.shtValid ? gEnv.humiPct : -1.0f;
  doc["assetIdx"]       = gCfg.assetIdx;
  doc["uiTheme"]        = gCfg.uiTheme;
  doc["timeframeIdx"]   = gCfg.timeframeIdx;
  doc["refreshMinutes"] = gCfg.refreshMinutes;
  doc["autoCycleSec"]   = gCfg.autoCycleSec;
  doc["powerMode"]      = gCfg.powerMode;
  doc["cleanEveryN"]    = gCfg.cleanEveryN;
  doc["swapButtons"]    = gCfg.swapButtons;
  doc["rotation"]       = gCfg.rotation;
  doc["uptimeSec"]      = (uint32_t)(millis() / 1000UL);
  doc["freeHeap"]       = ESP.getFreeHeap();
  doc["epdResets"]      = gUi.epdResetCount;
  doc["lastDrawMs"]     = gUi.lastDrawDurationMs;
  doc["btnCount"]       = (uint32_t)gBtnTriggerCnt;
  doc["rstReason"]      = gBootResetReason;
  doc["lastSyncOk"]     = gLastSyncOk;
  doc["lastSyncMsg"]    = gLastSyncMsg;
  doc["lastSyncEpoch"]  = gLastSyncEpoch;
  doc["netState"]       = gAssetState[gCfg.assetIdx % ASSET_COUNT];
  doc["syncFails"]      = gSyncFailCount;

  JsonArray arr = doc["assets"].to<JsonArray>();
  for (int i = 0; i < ASSET_COUNT; ++i) {
    JsonObject o = arr.add<JsonObject>();
    o["sym"]   = ASSETS[i].symbol;
    o["valid"] = gCache[i].valid && (gCache[i].timeframeIdx == gCfg.timeframeIdx);
    o["price"] = gCache[i].price;
    o["chg"]   = gCache[i].changePct;
    o["src"]   = gCache[i].source;
  }

  Serial.print("@@");
  serializeJson(doc, Serial);
  Serial.println();
  Serial.flush();
}

static __attribute__((noinline)) void renderCurrentAsset(bool forceFull, bool hibernateAfter = false, bool skipIfUnchanged = false) {
  uint8_t idx = gCfg.assetIdx % ASSET_COUNT;
  bool doFull = forceFull || (gCfg.cleanEveryN <= 1) || (gPartialCount >= gCfg.cleanEveryN);
  time_t nowSec = time(nullptr);
  if (nowSec < 1700000000 && gLastSyncEpoch > 1700000000) {
    nowSec = (time_t)gLastSyncEpoch;
  }
  gUi.staleReason = gAssetState[idx];
  gUi.lastOkEpoch = gAssetOkEpoch[idx];
  uint32_t drawnHash = 0;
  bool didDraw = gUi.renderActiveScreen(gCfg, gCache[idx], gEnv, nowSec, doFull, hibernateAfter,
                                        skipIfUnchanged, gLastRenderedHash, &drawnHash);
  if (didDraw) {
    if (gUi.loadingStep == 0 && drawnHash != 0) {
      saveRenderedFrameHash(drawnHash);
    }
    if (doFull) gPartialCount = 0;
    else        gPartialCount++;
  }
}

static void syncNtpClock(uint32_t timeoutMs = 1200) {
  configTime(0, 0, "ntp.aliyun.com", "ntp.tencent.com", "pool.ntp.org");
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    if (time(nullptr) > 1700000000) return;
    delay(40);
    ESP.wdtFeed();
  }
}

// 核心省电联网策略:
//   1. 优先用 RTC/LittleFS 缓存的 BSSID + 信道 + 静态 IP 秒连 (~0.5~0.9s)，超时 2.2s 自动回退全信道 DHCP 扫描!
//   2. 顺手从行情响应的 HTTP Date 头免费同步 UTC 时钟 (0ms)，免去每次醒来等 NTP 耗电!
//   3. 拉完立刻彻底关断 Wi-Fi 射频!
static __attribute__((noinline)) bool syncMarketsWithBriefWifi(bool fetchAll, bool drawAfter, bool forceFullDraw, bool showProgress = false) {
  if (strlen(gCfg.ssid) == 0) {
    gUi.loadingStep = 0;
    gLastSyncOk = false;
    strlcpy(gLastSyncMsg, "未配置 Wi-Fi 凭证", sizeof(gLastSyncMsg));
    if (gUsbSession) emitJsonEvent("log", gLastSyncMsg);
    return false;
  }

  uint8_t active = gCfg.assetIdx % ASSET_COUNT;

  // 阶段 1: 立即在屏幕左上角显示「加载中...」与 30% 进度条，让按键切换有即时动画反馈绝不显死机!
  if (showProgress) {
    gUi.loadingStep = 1;
    renderCurrentAsset(false, false);
  }

  if (gUsbSession) emitJsonEvent("busy", "正在短暂连接 Wi-Fi 拉取最新行情...");
  gWifiActive = true;
  WiFi.forceSleepWake();
  delay(8); // 给 RF 射频模块 8ms 稳态唤醒时间，避免首次关联丢包超时
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setSleepMode(WIFI_NONE_SLEEP);
  WiFi.setAutoReconnect(false);

  // 智能秒连: 命中 BSSID+信道+IP 缓存可跳过 13 信道扫描与 DHCP，省掉 60~80% Wi-Fi 耗电!
  WifiFastCache fastCfg = {};
  bool usedFastCache = loadWifiFastCache(gCfg.ssid, gCfg.password, fastCfg);
  uint32_t tWifiStart = millis();
  wl_status_t st = WL_IDLE_STATUS;
  bool dhcpResetDone = false;

  if (usedFastCache) {
    WiFi.config(IPAddress(fastCfg.ip), IPAddress(fastCfg.gw), IPAddress(fastCfg.mask),
                IPAddress(fastCfg.dns1), IPAddress(fastCfg.dns2));
    WiFi.begin(gCfg.ssid, gCfg.password, fastCfg.channel, fastCfg.bssid, true);
    st = WiFi.status();
    while (st != WL_CONNECTED && (millis() - tWifiStart) < 2200UL) {
      if (st == WL_NO_SSID_AVAIL || st == WL_CONNECT_FAILED || st == WL_WRONG_PASSWORD) break;
      delay(40);
      ESP.wdtFeed();
      st = WiFi.status();
    }
    if (st != WL_CONNECTED) {
      // 路由器换了信道/IP 或热点不在 -> 立刻切回完整扫描 + DHCP 兜底，绝不死磕旧缓存!
      Serial.printf("[WIFI] Fast connect miss (%lums, st=%d) -> fallback DHCP\n",
                    (unsigned long)(millis() - tWifiStart), (int)st);
      usedFastCache = false;
      WiFi.disconnect(false);
      WiFi.config(0U, 0U, 0U);
      dhcpResetDone = true;
      delay(15);
    } else {
      Serial.printf("[WIFI] Fast connected in %lu ms (ch=%u)\n",
                    (unsigned long)(millis() - tWifiStart), (unsigned)fastCfg.channel);
    }
  }

  if (st != WL_CONNECTED) {
    uint32_t tFullStart = millis();
    if (!dhcpResetDone) {
      WiFi.config(0U, 0U, 0U);
    }
    WiFi.begin(gCfg.ssid, gCfg.password);
    st = WiFi.status();
    while (st != WL_CONNECTED && (millis() - tWifiStart) < WIFI_CONNECT_TIMEOUT_MS) {
      if ((millis() - tFullStart) > 2500UL &&
          (st == WL_NO_SSID_AVAIL || st == WL_CONNECT_FAILED || st == WL_WRONG_PASSWORD)) {
        break;
      }
      delay(60);
      ESP.wdtFeed();
      st = WiFi.status();
    }
    if (st == WL_CONNECTED) {
      Serial.printf("[WIFI] Full DHCP connected in %lu ms (ch=%d)\n",
                    (unsigned long)(millis() - tWifiStart), WiFi.channel());
    }
  }

  if (st != WL_CONNECTED) {
    turnWifiOff();
    gUi.loadingStep = 0;
    gLastSyncOk = false;
    gLastSyncMs = millis();               // 记录本次尝试时间，配合退避避免连续重试
    if (gSyncFailCount < 255) gSyncFailCount++;
    for (int i = 0; i < ASSET_COUNT; ++i) {
      gAssetState[i] = 1; // Wi-Fi 整体断连，全部品种均标记为「网络已断开」
    }
    saveNetStateIfChanged();
    const char* why = (st == WL_NO_SSID_AVAIL)   ? "找不到该 Wi-Fi" :
                      (st == WL_WRONG_PASSWORD)  ? "Wi-Fi 密码错误" :
                      (st == WL_CONNECT_FAILED)  ? "Wi-Fi 连接被拒绝" : "Wi-Fi 连接超时";
    snprintf(gLastSyncMsg, sizeof(gLastSyncMsg), "%s(%s)，屏幕已标记「网络已断开」", why, gCfg.ssid);
    if (drawAfter) {
      safeReadSensors(gUsbSession);
      renderCurrentAsset(forceFullDraw, false);
    }
    if (gUsbSession) {
      emitJsonEvent("log", gLastSyncMsg);
      emitStatusJson();
    }
    return false;
  }

  int okCnt = 0;
  bool fetchedOk[ASSET_COUNT] = {false};
  bool attempted[ASSET_COUNT] = {false};

  // 1. 优先拉取当前显示品种 (同时通过 HTTP Date 响应头 0ms 免费校准 UTC 系统时钟!)
  attempted[active] = true;
  if (fetchAssetMarket(active, gCfg.timeframeIdx, gScratchSnap)) {
    gCache[active] = gScratchSnap;
    fetchedOk[active] = true;
    okCnt++;
    time_t midNow = time(nullptr);
    if (midNow > 1700000000) gLastSyncEpoch = (uint32_t)midNow;
    else if (gCache[active].latestSec > 1700000000) gLastSyncEpoch = gCache[active].latestSec;
    gAssetState[active]   = 0;
    gAssetOkEpoch[active] = gLastSyncEpoch;
  }

  // 阶段 2: 当前品种已到手，立刻先刷出新走势图并推进进度条到 72% (「同步中...」)!
  if (showProgress && fetchAll) {
    gUi.loadingStep = 2;
    renderCurrentAsset(false, false);
  }

  // 2. 若需全量更新，紧接着拉完其余品种存入本地离线缓存
  if (fetchAll) {
    // 网络很差时 (连续 2 个品种都拉不到) 提前收工，不再空耗 Wi-Fi 电量
    int consecutiveFail = fetchedOk[active] ? 0 : 1;
    for (int i = 0; i < ASSET_COUNT; ++i) {
      if ((uint8_t)i == active) continue;
      if (consecutiveFail >= 2) break;
      attempted[i] = true;
      if (fetchAssetMarket((uint8_t)i, gCfg.timeframeIdx, gScratchSnap)) {
        gCache[i] = gScratchSnap;
        fetchedOk[i] = true;
        okCnt++;
        consecutiveFail = 0;
      } else {
        consecutiveFail++;
      }
    }
  }

  // 仅当全部 HTTP 响应均未带 Date 头时才回退一次短时 NTP，平时 0ms 零额外耗电!
  if (okCnt > 0 && time(nullptr) < 1700000000) {
    syncNtpClock(1200);
  }

  // 若秒连缓存连上了路由但全品种均不通 (可能是静态 IP 冲突/过期)，自动清缓存让下次走 DHCP 自愈!
  if (okCnt > 0) {
    saveWifiFastCacheIfChanged(gCfg.ssid, gCfg.password);
  } else if (usedFastCache) {
    Serial.println("[WIFI] Static IP cache produced 0 fetches -> clearing fast cache");
    clearWifiFastCache();
  }

  time_t nowSec = time(nullptr);
  if (nowSec > 1700000000) {
    gLastSyncEpoch = (uint32_t)nowSec;
  } else if (gCache[active].latestSec > 1700000000) {
    gLastSyncEpoch = gCache[active].latestSec;
  }
  for (int i = 0; i < ASSET_COUNT; ++i) {
    if (!attempted[i]) {
      if (okCnt > 0 && gAssetState[i] == 1) gAssetState[i] = 0; // Wi-Fi 已恢复，清除旧断网标记
      continue;
    }
    if (fetchedOk[i]) {
      gAssetState[i]   = 0;
      gAssetOkEpoch[i] = gLastSyncEpoch;
    } else {
      gAssetState[i] = 2;
    }
  }
  if (okCnt > 0) gSyncFailCount = 0;
  else if (gSyncFailCount < 255) gSyncFailCount++;
  saveNetStateIfChanged();

  // 3. 行情到手，立刻彻底关闭 Wi-Fi 射频!
  turnWifiOff();

  // 4. 将离线缓存写入 LittleFS (单品种模式仅增量合并该品种，绝不覆盖该周期下其他已缓存品种!)
  if (okCnt > 0) {
    uint8_t tf = gCfg.timeframeIdx % 4;
    uint32_t nowDone = millis();
    for (int i = 0; i < ASSET_COUNT; ++i) {
      if (fetchedOk[i]) gTfAssetFetchedMs[tf][i] = nowDone;
    }
    if (fetchAll) {
      saveMarketCache(gCache, tf, gLastSyncEpoch);
    } else if (fetchedOk[active]) {
      saveSingleAssetCache(active, gCache[active], tf, gLastSyncEpoch);
    }
  }

  // 阶段 3: 同步完成，清除加载动画与进度条，恢复干净的 ±% 界面!
  gUi.loadingStep = 0;
  gLastSyncMs = millis();
  gLastSyncOk = (okCnt > 0);
  snprintf(gLastSyncMsg, sizeof(gLastSyncMsg), "短暂联网同步 %d/%d 成功，Wi-Fi 已关闭",
           okCnt, fetchAll ? ASSET_COUNT : 1);

  if (drawAfter) {
    safeReadSensors(gUsbSession);
    renderCurrentAsset(forceFullDraw, false);
  }
  if (gUsbSession) {
    emitJsonEvent("log", gLastSyncMsg);
    emitStatusJson();
  }
  return gLastSyncOk;
}

// ==================== RTC 分段接力深睡 (支持 4h/8h 0.03mA + 免高频 RF 校准省电!) ====================
struct RtcSleepRelay {
  uint32_t magic;
  uint32_t remainSec;
  uint32_t wakeCount; // 累计唤醒次数: 每 24 次做一次全 RF 校准，其余用 WAKE_NO_RFCAL 省掉 250ms 300mA 尖峰!
  uint32_t checksum;
};
static const uint32_t RTC_SLEEP_MAGIC      = 0x51EE9003UL;
static const uint32_t RTC_SLOT_OFFSET      = 64;
static const uint32_t MAX_SINGLE_SLEEP_SEC = 7200; // 每段最多睡 2 小时
static uint32_t       gSleepWakeCount      = 0;

static uint32_t calcRtcSleepChecksum(const RtcSleepRelay& r) {
  return fnv1a32(&r, sizeof(RtcSleepRelay) - sizeof(uint32_t));
}

static void sleepRemainingViaRtc(uint32_t totalRemainSec, uint32_t wakeCount) {
  uint32_t chunk     = (totalRemainSec > MAX_SINGLE_SLEEP_SEC) ? MAX_SINGLE_SLEEP_SEC : totalRemainSec;
  uint32_t leftAfter = totalRemainSec - chunk;

  RtcSleepRelay r = { RTC_SLEEP_MAGIC, leftAfter, wakeCount, 0 };
  r.checksum = calcRtcSleepChecksum(r);
  ESP.rtcUserMemoryWrite(RTC_SLOT_OFFSET, (uint32_t*)&r, sizeof(r));

  // 中间静默接力段关 RF; 最终唤醒段默认 WAKE_NO_RFCAL 省去 250ms 大电流校准 (每 24 次或连网失败时自动补一次全校准)
  RFMode wakeMode = WAKE_RF_DISABLED;
  if (leftAfter == 0) {
    bool needRfCal = (gSyncFailCount > 0) || ((wakeCount % 24UL) == 0);
    wakeMode = needRfCal ? WAKE_RF_DEFAULT : WAKE_NO_RFCAL;
  }
  turnWifiOff();
  idleEpdPins();
  digitalWrite(BAT_SWITCH_PIN, LOW);
  pinMode(BAT_SWITCH_PIN, INPUT);
  Serial.flush();
  // Wi-Fi 已彻底关断，用 deepSleepInstant 省去默认 deepSleep ~100ms 空等耗电!
  ESP.deepSleepInstant((uint64_t)chunk * 1000000ULL, wakeMode);
  delay(100);
}

static void enterConfiguredDeepSleep() {
  uint32_t sleepSec = (gCfg.autoCycleSec >= 60)
                          ? (uint32_t)gCfg.autoCycleSec
                          : ((uint32_t)gCfg.refreshMinutes * 60UL);
  if (sleepSec < 60)    sleepSec = 60;
  if (sleepSec > 28800) sleepSec = 28800; // 最长支持 8 小时

  // 持续断网 (连续失败 >= 3 次) 时温和拉长深睡间隔 (最多翻倍且不超 4 小时)，外出离网更省电
  if (gCfg.autoCycleSec < 60 && gSyncFailCount >= 3) {
    uint32_t stretched = sleepSec * 2UL;
    if (stretched > 14400UL) stretched = 14400UL;
    if (stretched > sleepSec) sleepSec = stretched;
  }

  if (gCfg.autoCycleSec >= 60) {
    gCfg.assetIdx = (gCfg.assetIdx + 1) % ASSET_COUNT;
    saveConfig(gCfg);
  } else if (gCfgDirty) {
    saveConfig(gCfg);
    gCfgDirty = false;
  }

  sleepRemainingViaRtc(sleepSec, gSleepWakeCount + 1UL);
}

// ==================== 物理按键引擎: 中键切趋势周期 (15m/1h/4h/1d), 右键离线秒切品种 ====================
static __attribute__((noinline)) bool processButtonSwitch() {
  if (gAssetDelta == 0 && gTfDelta == 0) return false;

  // 若触发源包含中键(GPIO0)，先等松手再开连按合并窗:
  // 切换周期开 420ms 窗口，方便连按两三下直接从 15m 跳 4h/1d，避免对中间周期多余联网!
  // (右键 GPIO3 不经过此处等待，保持 0ms 瞬发切品种!)
  if (gKey2Touched) {
    waitKey2Released(1500UL);
    uint32_t winMs = gCfg.swapButtons ? 160UL : 420UL;
    uint32_t quietStart = millis();
    while (millis() - quietStart < winMs) {
      ESP.wdtFeed();
      pollRxSharedButton();
      if (digitalRead(KEY2_PIN) == LOW) {
        waitKey2Released(1500UL);
        quietStart = millis();
      }
      delay(2);
    }
  }

  noInterrupts();
  int16_t assetStep = gAssetDelta;
  int16_t tfStep    = gTfDelta;
  gAssetDelta       = 0;
  gTfDelta          = 0;
  gKey2Touched      = false;
  interrupts();

  if (gCfg.swapButtons) {
    int16_t tmp = assetStep;
    assetStep = tfStep;
    tfStep    = tmp;
  }

  if (assetStep == 0 && tfStep == 0) return false;

  if (assetStep != 0) {
    int nextIdx = ((int)gCfg.assetIdx + (assetStep % ASSET_COUNT) + ASSET_COUNT) % ASSET_COUNT;
    gCfg.assetIdx = (uint8_t)nextIdx;
    gCfgDirty     = true;
    gCfgDirtyMs   = millis();
    gLastCycleMs  = millis();
  }

  if (tfStep != 0) {
    uint8_t active = gCfg.assetIdx % ASSET_COUNT;
    // 以当前屏幕实际显示的周期为起点推进，确保切页后再按中键绝不跳漏周期
    uint8_t curTf = gCache[active].valid ? gCache[active].timeframeIdx : gCfg.timeframeIdx;
    int nextTf = ((int)curTf + (tfStep % 4) + 4) % 4;
    gCfg.timeframeIdx = (uint8_t)nextTf;
    saveConfig(gCfg);
    gCfgDirty    = false;
    gLastCycleMs = millis();

    // 先合并该周期已有缓存 (不丢其他品种缓存)
    mergeTimeframeCacheIfPresent(gCache, gCfg.timeframeIdx, gLastSyncEpoch);
    bool hasLocal = gCache[active].valid && (gCache[active].timeframeIdx == gCfg.timeframeIdx);
    bool fresh    = hasLocal && gTfAssetFetchedMs[gCfg.timeframeIdx][active] != 0 &&
                    (millis() - gTfAssetFetchedMs[gCfg.timeframeIdx][active] < 120000UL);

    if (fresh || strlen(gCfg.ssid) == 0) {
      // 2 分钟内刚拉过当前品种的该周期 -> 0.7s 离线秒切，无需等待联网!
      renderCurrentAsset(false, false);
      if (gUsbSession) emitStatusJson();
    } else {
      // 单品种极速模式: 显示「加载中...」+进度条，只拉当前这 1 个品种，约 3.5~4.5 秒即完成并关 Wi-Fi!
      if (gUsbSession) emitStatusJson();
      syncMarketsWithBriefWifi(false, true, false, true);
    }
    return true;
  }

  // 纯右键切品种: 全走本地离线缓存 + ~0.7s 丝滑极速局刷，0 Wi-Fi 功耗!
  renderCurrentAsset(false, false);
  if (gUsbSession) {
    emitStatusJson();
  }
  return true;
}

// ==================== USB 串口即插即用调参引擎 ====================
// 将耗时/高栈深操作 (Wi-Fi/BearSSL 联网、洗屏、深睡) 延迟到 loop() 顶层执行，
// 让 handleUsbCommand() 的 JsonDocument 栈帧先完全释放，为 BearSSL 留出 >2.5KB 充裕栈空间!
enum UsbActionKind : uint8_t {
  USB_ACT_NONE = 0,
  USB_ACT_DRAW,
  USB_ACT_REFRESH,
  USB_ACT_SYNC,
  USB_ACT_SLEEP,
};

struct PendingUsbAction {
  UsbActionKind kind     = USB_ACT_NONE;
  bool          fullDraw = false;
  bool          deepWash = false;
  bool          fetchAll = true;
  bool          showProg = true;
  char          testSsid[sizeof(gCfg.ssid)] = {0};
};
static PendingUsbAction gPendingUsb;

static __attribute__((noinline)) void runPendingUsbAction() {
  if (gPendingUsb.kind == USB_ACT_NONE) return;
  PendingUsbAction act = gPendingUsb;
  gPendingUsb.kind = USB_ACT_NONE;
  gPendingUsb.testSsid[0] = '\0';

  if (act.kind == USB_ACT_DRAW) {
    renderCurrentAsset(act.fullDraw, false);
    emitStatusJson();
  } else if (act.kind == USB_ACT_REFRESH) {
    safeReadSensors();
    if (act.deepWash) {
      emitJsonEvent("busy", "正在执行全黑→全白双循环深度洗屏（约 12 秒）...");
      gUi.deepWashPanel(gCfg.rotation);
    }
    renderCurrentAsset(act.fullDraw, false);
    emitStatusJson();
  } else if (act.kind == USB_ACT_SYNC) {
    if (act.testSsid[0] != '\0') {
      char saved[sizeof(gCfg.ssid)];
      strlcpy(saved, gCfg.ssid, sizeof(saved));
      strlcpy(gCfg.ssid, act.testSsid, sizeof(gCfg.ssid));
      syncMarketsWithBriefWifi(act.fetchAll, true, true, act.showProg);
      strlcpy(gCfg.ssid, saved, sizeof(gCfg.ssid));
    } else {
      syncMarketsWithBriefWifi(act.fetchAll, true, act.fullDraw, act.showProg);
    }
  } else if (act.kind == USB_ACT_SLEEP) {
    emitJsonEvent("log", "正在干净洗屏并进入 0.03mA 深度省电墨水模式...");
    safeReadSensors(false);
    if (gPartialCount > 0 || !gUi.epdReady) {
      renderCurrentAsset(true, true);
    } else {
      gUi.hibernateOnly(); // 画面已干净全刷过，直接令屏控休眠省去 2 秒重复刷屏!
    }
    enterConfiguredDeepSleep();
  }
}

static __attribute__((noinline)) void handleUsbCommand(const char* line) {
  // 忽略空行或非 JSON 噪声
  while (*line == ' ' || *line == '\t' || *line == '\r') line++;
  if (*line != '{') return;

  JsonDocument doc;
  if (deserializeJson(doc, line)) return;

  const char* cmd = doc["cmd"] | "";
  if (strlen(cmd) == 0) return;

  gUsbSession  = true;
  gUsbLastRxMs = millis();

  if (strcmp(cmd, "ping") == 0 || strcmp(cmd, "status") == 0) {
    if (doc["refreshSensors"] | false) {
      safeReadSensors();
    }
    emitStatusJson();
    return;
  }

  if (strcmp(cmd, "config") == 0) {
    bool tfChanged    = false;
    bool themeChanged = false;
    bool rotChanged   = false;
    bool assetChanged = false;
    bool pwrToDeep    = false;

    if (!doc["assetIdx"].isNull()) {
      uint8_t v = doc["assetIdx"].as<uint8_t>() % ASSET_COUNT;
      if (v != gCfg.assetIdx) { gCfg.assetIdx = v; assetChanged = true; }
    }
    if (!doc["uiTheme"].isNull()) {
      uint8_t v = doc["uiTheme"].as<uint8_t>() % 5;
      if (v != gCfg.uiTheme) { gCfg.uiTheme = v; themeChanged = true; }
    }
    if (!doc["timeframeIdx"].isNull()) {
      uint8_t v = doc["timeframeIdx"].as<uint8_t>() % 4;
      if (v != gCfg.timeframeIdx) { gCfg.timeframeIdx = v; tfChanged = true; }
    }
    if (!doc["refreshMinutes"].isNull()) {
      uint16_t v = doc["refreshMinutes"].as<uint16_t>();
      if (v >= 1 && v <= 480) gCfg.refreshMinutes = v;
    }
    if (!doc["autoCycleSec"].isNull()) {
      uint16_t ac = doc["autoCycleSec"].as<uint16_t>();
      if (ac > 0 && ac < 15) ac = 15;
      if (ac > 14400) ac = 14400;
      gCfg.autoCycleSec = ac;
    }
    if (!doc["powerMode"].isNull()) {
      uint8_t pm = doc["powerMode"].as<uint8_t>() % 3;
      if (pm == 2 && gCfg.powerMode != 2) pwrToDeep = true;
      gCfg.powerMode = pm;
    }
    if (!doc["cleanEveryN"].isNull()) {
      uint8_t cn = doc["cleanEveryN"].as<uint8_t>();
      if (cn >= 1 && cn <= 50) gCfg.cleanEveryN = cn;
    }
    if (!doc["swapButtons"].isNull()) {
      gCfg.swapButtons = doc["swapButtons"].as<bool>();
    }
    if (!doc["rotation"].isNull()) {
      uint8_t r = (doc["rotation"].as<uint8_t>() == 3) ? 3 : 1;
      if (r != gCfg.rotation) { gCfg.rotation = r; rotChanged = true; }
    }
    if (!doc["tzOffsetHours"].isNull()) {
      int8_t tz = doc["tzOffsetHours"].as<int8_t>();
      if (tz >= -12 && tz <= 14) gCfg.tzOffsetHours = tz;
    }

    saveConfig(gCfg);
    gCfgDirty    = false;
    gLastCycleMs = millis();

    if (tfChanged) {
      // 网页控制台切换周期: 先合并已有缓存并回传状态，随后在 loop() 顶层全量同步 4 品种
      mergeTimeframeCacheIfPresent(gCache, gCfg.timeframeIdx, gLastSyncEpoch);
      emitStatusJson();
      gPendingUsb.kind        = USB_ACT_SYNC;
      gPendingUsb.fetchAll    = true;
      gPendingUsb.fullDraw    = false;
      gPendingUsb.showProg    = true;
      gPendingUsb.testSsid[0] = '\0';
    } else if (rotChanged) {
      gPendingUsb.kind     = USB_ACT_DRAW;
      gPendingUsb.fullDraw = true;
    } else if (themeChanged || assetChanged) {
      gPendingUsb.kind     = USB_ACT_DRAW;
      gPendingUsb.fullDraw = false;
    } else {
      if (pwrToDeep) {
        emitJsonEvent("log", "已保存深度省电模式；调参完毕可点「立即进入深睡」或直接拔线按一次 RST 生效");
      }
      emitStatusJson();
    }
    return;
  }

  if (strcmp(cmd, "refresh") == 0) {
    gPendingUsb.kind     = USB_ACT_REFRESH;
    gPendingUsb.fullDraw = doc["full"] | true;
    gPendingUsb.deepWash = doc["deep"] | false;
    return;
  }

  if (strcmp(cmd, "sync") == 0) {
    gPendingUsb.kind     = USB_ACT_SYNC;
    gPendingUsb.fetchAll = doc["all"].isNull() ? true : doc["all"].as<bool>();
    gPendingUsb.fullDraw = false;
    gPendingUsb.showProg = true;
    // 可选: 用一个临时 SSID 模拟断网测试 (只在内存里替换本次，不保存，测完自动还原)
    const char* testSsid = doc["testSsid"] | "";
    strlcpy(gPendingUsb.testSsid, testSsid, sizeof(gPendingUsb.testSsid));
    return;
  }

  if (strcmp(cmd, "wifi") == 0) {
    const char* s = doc["ssid"] | "";
    const char* p = doc["password"] | "";
    if (strlen(s) > 0) {
      strlcpy(gCfg.ssid, s, sizeof(gCfg.ssid));
      strlcpy(gCfg.password, p, sizeof(gCfg.password));
      gCfg.configured = true;
      clearWifiFastCache(); // 更换凭证立刻清掉旧 BSSID/静态 IP 缓存
      saveConfig(gCfg);
      emitJsonEvent("log", "Wi-Fi 凭证已保存（仅到点拉取行情时短暂连网 1~4 秒）");
      if (doc["test"] | true) {
        gPendingUsb.kind        = USB_ACT_SYNC;
        gPendingUsb.fetchAll    = true;
        gPendingUsb.fullDraw    = false;
        gPendingUsb.showProg    = true;
        gPendingUsb.testSsid[0] = '\0';
      } else {
        emitStatusJson();
      }
    } else {
      emitJsonEvent("log", "Wi-Fi 名称不能为空");
    }
    return;
  }

  if (strcmp(cmd, "sleep") == 0) {
    gCfg.powerMode = 2;
    saveConfig(gCfg);
    gPendingUsb.kind = USB_ACT_SLEEP;
    return;
  }
}

static void processUsbSerial() {
  while (Serial.available() > 0) {
    int c = Serial.read();
    if (c <= 0) continue; // 忽略按键3拉低 GPIO3/RX 产生的 0x00 Break 字节
    if (c == '\n') {
      gSerialLine[gSerialPos] = '\0';
      gSerialPos = 0;
      handleUsbCommand(gSerialLine);
    } else if (c != '\r') {
      if (gSerialPos + 1 < sizeof(gSerialLine)) {
        gSerialLine[gSerialPos++] = (char)c;
      } else {
        gSerialPos = 0; // 超长行丢弃防溢出
      }
    }
  }
}

void setup() {
  // 1. 最先检查是否为 4h/8h 分段深睡的中间静默唤醒段 (~5ms，不开 Wi-Fi 与墨水屏!)
  rst_info* ri = ESP.getResetInfoPtr();
  gBootResetReason = ri ? (uint8_t)ri->reason : 0;
  bool fromDeepSleep = (ri && ri->reason == REASON_DEEP_SLEEP_AWAKE);
  if (fromDeepSleep) {
    RtcSleepRelay r = {};
    ESP.rtcUserMemoryRead(RTC_SLOT_OFFSET, (uint32_t*)&r, sizeof(r));
    if (r.magic == RTC_SLEEP_MAGIC && r.checksum == calcRtcSleepChecksum(r)) {
      gSleepWakeCount = r.wakeCount;
      if (r.remainSec > 0) {
        sleepRemainingViaRtc(r.remainSec, r.wakeCount);
        return;
      }
    }
    loadRenderedFrameHash();
  } else {
    RtcSleepRelay clr = {};
    ESP.rtcUserMemoryWrite(RTC_SLOT_OFFSET, (uint32_t*)&clr, sizeof(clr));
  }

  // 2. 默认全程关闭 Wi-Fi 射频! (绝不常驻开 Wi-Fi / WebServer)
  turnWifiOff();

  // 3. 全双工 USB 串口即插即用调参通道 (115200)
  Serial.begin(115200);
  delay(fromDeepSleep ? 5 : 25);
  schedule_recurrent_function_us([]() -> bool {
    ESP.wdtFeed();
    return true;
  }, 250000);

  gUi.beforeSpi = onBeforeEpdSpi;
  gUi.afterSpi  = onAfterEpdSpi;

  // 深睡定时静默唤醒时仅测电池电压 (~2.5ms)，跳过不显示在屏上的 SHT30 I2C 采样省电!
  readSensors(gEnv, !fromDeepSleep);
  initStorage();
  loadConfig(gCfg);
  loadMarketCache(gCache, gCfg.timeframeIdx, gLastSyncEpoch);
  for (int i = 0; i < ASSET_COUNT; ++i) gAssetOkEpoch[i] = gLastSyncEpoch;
  loadNetState();

  bool heldAtBoot = isWakeButtonHeldAtBoot();
  setupButtonInterrupts();

  // 低电二次复核确认，防止单次瞬态电压跌落误进永久保护休眠
  if (confirmLowBattery(gEnv)) {
    gUi.drawLowBatteryScreen(gCfg, gEnv.batteryVolts);
    ESP.deepSleepInstant(0, WAKE_RF_DISABLED);
    return;
  }

  // 4. 开机 USB 握手窗: 手动唤醒保持 450ms 确保网页控制台 100% 捕获; 深睡定时醒来缩至 35ms (有串口字节自动延长!)
  Serial.println();
  emitJsonEvent("boot", "TICKR E-INK v7.0 (FastWifi + LowPower + Hardened)");
  uint32_t waitStart = millis();
  uint32_t waitBudget = fromDeepSleep ? 35UL : 450UL;
  while (millis() - waitStart < waitBudget) {
    if (Serial.available() > 0 && waitBudget < 450UL) waitBudget = 450UL;
    processUsbSerial();
    if (gUsbSession) break;
    delay(5);
    ESP.wdtFeed();
  }

  uint8_t active = gCfg.assetIdx % ASSET_COUNT;
  bool activeCached = gCache[active].valid && (gCache[active].timeframeIdx == gCfg.timeframeIdx);

  if (gUsbSession) {
    // USB 调参模式: 若此前因 fromDeepSleep 跳过了 SHT30，顺手补读一次供网页控制台显示温湿度
    if (fromDeepSleep) safeReadSensors(true);
    if (gPendingUsb.kind != USB_ACT_NONE) {
      // 刚在开机窗收到了同步/刷新/深睡指令，直接交由 loop() 顶层立即执行，避免重复刷屏
    } else if (!activeCached && strlen(gCfg.ssid) > 0) {
      syncMarketsWithBriefWifi(true, true, true);
    } else {
      renderCurrentAsset(true, false);
      emitStatusJson();
    }
  } else {
    // 独立运行模式: 仅深睡到点唤醒 或 本地离线缓存为空时才短暂连 Wi-Fi 同步!
    bool needSync = (fromDeepSleep || !activeCached) && (strlen(gCfg.ssid) > 0);
    if (needSync) {
      bool fetchAll = (!fromDeepSleep) || (gCfg.autoCycleSec > 0) || (gCfg.powerMode != 2);
      syncMarketsWithBriefWifi(fetchAll, false, false);
    }

    // 深度省电墨水模式 (0.03mA):
    //  - 定时醒来: 仅当画面像素有变化时才全刷 (同帧直接 0ms 跳过!), 刷完立即深睡
    //  - 手动按 RST / 上电: 先正常显示并保持唤醒 60 秒，期间可按键切换，无操作再自动深睡
    if (gCfg.powerMode == 2 && !heldAtBoot) {
      if (fromDeepSleep) {
        renderCurrentAsset(true, true, true);
        enterConfiguredDeepSleep();
        return;
      }
      gDeepAwakeUntilMs = millis() + DEEP_MODE_AWAKE_MS;
    }

    renderCurrentAsset(true, false);
  }

  gLastCycleMs = millis();
  gLastEnvMs   = millis();
  if (gLastSyncMs == 0) gLastSyncMs = millis();
}

void loop() {
  ESP.wdtFeed();

  // 1. 最高优先级: USB 串口即插即用调参指令 + GPIO3 共用按键检测 (零冲突共存!)
  pollRxSharedButton();
  processUsbSerial();
  if (gPendingUsb.kind != USB_ACT_NONE) {
    runPendingUsbAction();
    return;
  }

  // 2. 实体按键 (中键极速换周期 / 右键离线秒切品种)
  if (processButtonSwitch()) {
    if (gDeepAwakeUntilMs != 0) gDeepAwakeUntilMs = millis() + DEEP_MODE_AWAKE_MS;
    return;
  }

  uint32_t nowMs = millis();

  // 3. 延迟落盘保存按键切换后的品种索引
  if (gCfgDirty && (nowMs - gCfgDirtyMs >= 2500UL)) {
    saveConfig(gCfg);
    gCfgDirty = false;
  }

  // 4. 自动轮播模式 (完全离线切换缓存，0 Wi-Fi 功耗!)
  if (gCfg.autoCycleSec >= 15 && (nowMs - gLastCycleMs >= (uint32_t)gCfg.autoCycleSec * 1000UL)) {
    gLastCycleMs  = nowMs;
    gCfg.assetIdx = (gCfg.assetIdx + 1) % ASSET_COUNT;
    bool slowClean = (gCfg.autoCycleSec >= 600);
    renderCurrentAsset(slowClean, false);
    if (gUsbSession) emitStatusJson();
    return;
  }

  // 5. 定时到点 (1m / 15m / 1h / 4h / 8h) 短暂连 Wi-Fi 拉取最新 4 品种 -> 立刻关 Wi-Fi!
  uint32_t syncIntervalMs = (uint32_t)gCfg.refreshMinutes * 60000UL;
  if (gSyncFailCount > 0) {
    // 失败后退避重试: 5 → 10 → 20 → 40 分钟，且不超过设定的同步间隔
    uint8_t sh = (gSyncFailCount > 4) ? 3 : (uint8_t)(gSyncFailCount - 1);
    uint32_t backoffMs = (5UL * 60000UL) << sh;
    if (backoffMs < syncIntervalMs) syncIntervalMs = backoffMs;
  }
  if (strlen(gCfg.ssid) > 0 && (nowMs - gLastSyncMs >= syncIntervalMs)) {
    syncMarketsWithBriefWifi(true, true, true);
    return;
  }

  // 5b. 深度省电模式: 手动唤醒后 60 秒无按键操作 -> 自动深睡 (画面已干净时不重复 2 秒全刷!)
  if (gCfg.powerMode == 2 && !gUsbSession && gDeepAwakeUntilMs != 0 &&
      (int32_t)(nowMs - gDeepAwakeUntilMs) >= 0) {
    gDeepAwakeUntilMs = 0;
    if (gPartialCount > 0) renderCurrentAsset(true, true);
    else                   gUi.hibernateOnly();
    enterConfiguredDeepSleep();
    return;
  }

  // 6. 若在深度省电模式下曾进入 USB 调参，拔线/无操作 10 分钟后自动恢复深睡省电
  if (gCfg.powerMode == 2 && gUsbSession && (nowMs - gUsbLastRxMs >= 600000UL)) {
    if (gPartialCount > 0) renderCurrentAsset(true, true);
    else                   gUi.hibernateOnly();
    enterConfiguredDeepSleep();
    return;
  }

  // 7. 空闲 15 秒自动关闭墨水屏升压泵护屏
  gUi.checkIdlePowerOff(15000UL);

  // 8. 每 5 分钟离线采样一次电量 (独立待机跳过 SHT30，进一步降低待机功耗)
  if (nowMs - gLastEnvMs >= 300000UL) {
    safeReadSensors(gUsbSession);
    gLastEnvMs = nowMs;
  }

  // 自适应低功耗轮询: 无串口字节且按键未按下时 sleep 8ms (仍保证 >=22ms 按键零漏检、128B UART FIFO 零溢出)
  delay((!isRxPinLow() && Serial.available() == 0) ? 8 : 1);
}
