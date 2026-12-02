#pragma once
#include <Arduino.h>
#include <Adafruit_GFX.h>
#include <U8g2_for_Adafruit_GFX.h>
#include <time.h>
#include "board_pins.h"
#include "config_store.h"
#include "btc_client.h"
#include "zh_bitmaps.h"

static const uint16_t GxEPD_BLACK = 0x0000;
static const uint16_t GxEPD_WHITE = 0xFFFF;

typedef void (*SpiHookFn)();


// 纯静态 4736 字节全帧显存画布 (零堆分配，坐标映射与 GxEPD2_290 100% 一致: 0=黑, 1=白)
class EinkCanvas : public Adafruit_GFX {
public:
  static const int16_t PHYS_W = 128;
  static const int16_t PHYS_H = 296;
  uint8_t* const buf = gSharedFrameBuf;   // 与 HTTP 接收缓冲共用 (见 btc_client.h)

  EinkCanvas() : Adafruit_GFX(PHYS_W, PHYS_H) {
    memset(buf, 0xFF, FRAME_BUF_BYTES);
  }

  void fillScreen(uint16_t color) override {
    memset(buf, (color == GxEPD_BLACK) ? 0x00 : 0xFF, FRAME_BUF_BYTES);
  }

  void drawPixel(int16_t x, int16_t y, uint16_t color) override {
    if (x < 0 || x >= width() || y < 0 || y >= height()) return;
    int16_t t;
    switch (getRotation()) {
      case 1: t = x; x = PHYS_W - 1 - y; y = t; break;
      case 2: x = PHYS_W - 1 - x; y = PHYS_H - 1 - y; break;
      case 3: t = x; x = y; y = PHYS_H - 1 - t; break;
    }
    uint32_t i = (uint32_t)(x >> 3) + (uint32_t)y * 16U;
    uint8_t mask = (uint8_t)(0x80U >> (x & 7));
    if (color) buf[i] |= mask;
    else       buf[i] &= (uint8_t)(~mask);
  }
};

class EinkRenderer {
public:
  EinkCanvas            display;
  U8G2_FOR_ADAFRUIT_GFX u8g2;
  SpiHookFn             beforeSpi = nullptr;
  SpiHookFn             afterSpi  = nullptr;

  bool      epdReady           = false;
  bool      epdWarm            = false;
  bool      turboLutSet        = false;
  uint32_t  lastDrawMs         = 0;
  uint32_t  lastDrawDurationMs = 0;
  uint16_t  epdResetCount      = 0;

  // 行情时效状态 (由 main 在每次渲染前设置)
  // staleReason: 0 = 正常, 1 = Wi-Fi 连不上 (网络已断开), 2 = 已联网但该品种行情拉取失败
  // loadingStep: 0 = 正常静止, 1 = 加载中 (连接Wi-Fi/拉当前品种 ~30%), 2 = 同步中 (当前已出/补全其余 ~72%)
  uint8_t   staleReason        = 0;
  uint8_t   loadingStep        = 0;
  uint32_t  lastOkEpoch        = 0;   // 该品种最后一次成功更新的 UTC 时间

  EinkRenderer() {}

  // ==================== 零干扰直接寄存器软 SPI + 关升压逐行写显存引擎 ====================
  // 根治硬件 SPI 连续突发写入 + ±15V 升压泵同步开启导致的 QQQ/ETH 44px 反色竖线!
  static inline void swSpiByte(uint8_t v) {
    for (int b = 7; b >= 0; --b) {
      if ((v >> b) & 1) GPOS = (1UL << 13);
      else              GPOC = (1UL << 13);
      delayMicroseconds(1);
      GPOS = (1UL << 14);
      delayMicroseconds(1);
      GPOC = (1UL << 14);
    }
  }

  static inline void il3820Cmd(uint8_t c) {
    GPOC = (1UL << EPD_DC);
    GPOC = (1UL << EPD_CS);
    swSpiByte(c);
    GPOS = (1UL << EPD_CS);
    GPOS = (1UL << EPD_DC);
    delayMicroseconds(2);
  }

  static inline void il3820Data(uint8_t d) {
    GPOS = (1UL << EPD_DC);
    GPOC = (1UL << EPD_CS);
    swSpiByte(d);
    GPOS = (1UL << EPD_CS);
    delayMicroseconds(1);
  }

  static bool il3820WaitBusy(uint32_t timeoutMs = 5500UL) {
    delay(2);
    uint32_t t0 = millis();
    while (digitalRead(EPD_BUSY) == HIGH) {
      if (millis() - t0 >= timeoutMs) return false;
      delay(2);
      ESP.wdtFeed();
    }
    return true;
  }

  // 在 ±15V 升压泵完全关闭状态下初始化 IL3820 寄存器与波形表
  void il3820InitRegs(bool fullLut) {
    static const uint8_t LUT_FULL[30] PROGMEM = {
      0x50, 0xAA, 0x55, 0xAA, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0x1F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    static const uint8_t TURBO_PART_LUT[30] PROGMEM = {
      0x10, 0x18, 0x18, 0x08, 0x18, 0x18, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x12, 0x13, 0x33, 0x11, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    il3820Cmd(0x01); il3820Data(0x27); il3820Data(0x01); il3820Data(0x00); // Gate 296, TB=0
    il3820Cmd(0x0C); il3820Data(0xD7); il3820Data(0xD6); il3820Data(0x9D); // Softstart
    il3820Cmd(0x2C); il3820Data(0xA8); // VCOM
    il3820Cmd(0x3A); il3820Data(0x1A); // Dummy line
    il3820Cmd(0x3B); il3820Data(0x08); // Gate line width
    il3820Cmd(0x3C); il3820Data(0x33); // 消除四周黑框
    il3820Cmd(0x32);
    const uint8_t* lut = fullLut ? LUT_FULL : TURBO_PART_LUT;
    for (int i = 0; i < 30; ++i) {
      il3820Data(pgm_read_byte(&lut[i]));
    }
    turboLutSet = !fullLut;
  }

  // 在 ±15V 升压泵完全关闭状态下，使用原厂单次 0x4E/0x4F/0x24 + 连续 4736 字节纯净软 SPI 写显存:
  // 相比逐行重复发 0x4E/0x4F/0x24 (每帧 1776 次指令切换，实测在断网画面第 142 行会触发 IL3820 BUSY 锁死变白屏)，
  // 单次 0x24 连续软 SPI 写显存既完全保持零高压串扰，又彻底杜绝指令状态机异常，且每帧提速约 40ms!
  void il3820WriteRam(const uint8_t* frame) {
    il3820Cmd(0x11); il3820Data(0x03); // X inc, Y inc
    il3820Cmd(0x44); il3820Data(0x00); il3820Data(0x0F);
    il3820Cmd(0x45); il3820Data(0x00); il3820Data(0x00); il3820Data(0x27); il3820Data(0x01);
    il3820Cmd(0x4E); il3820Data(0x00);
    il3820Cmd(0x4F); il3820Data(0x00); il3820Data(0x00);
    il3820Cmd(0x24);
    GPOS = (1UL << EPD_DC);
    GPOC = (1UL << EPD_CS);
    for (int r = 0; r < 296; ++r) {
      const uint8_t* row = frame + (r * 16);
      for (int c = 0; c < 16; ++c) {
        swSpiByte(row[c]);
      }
      if ((r & 31) == 0) ESP.wdtFeed();
    }
    GPOS = (1UL << EPD_CS);
  }

  bool il3820PushFrame(bool doFull, bool hibernateAfter) {
    if (doFull || !epdReady) {
      epdHardwareReset();
      il3820WaitBusy(300UL);
      il3820Cmd(0x12); // 软复位，确保全刷每次都从干净寄存器状态开始
      il3820WaitBusy(300UL);
      epdReady = true;
    }

    // 1. 升压泵关闭状态：写寄存器、加载波形表、纯净连续软 SPI 写显存 (零高压串扰!)
    il3820InitRegs(doFull);
    il3820WriteRam(display.buf);

    // 2. 写完全部 4736 字节后，短时开启升压泵 -> 刷新 -> 立刻关闭升压泵!
    il3820Cmd(0x22); il3820Data(0xC0); il3820Cmd(0x20);
    if (!il3820WaitBusy(1200UL)) return false;

    il3820Cmd(0x22); il3820Data(doFull ? 0xC4 : 0x04); il3820Cmd(0x20);
    bool ok = il3820WaitBusy(doFull ? 6000UL : 2500UL);
    il3820Cmd(0xFF);

    il3820Cmd(0x22); il3820Data(0xC3); il3820Cmd(0x20);
    il3820WaitBusy(1200UL);
    epdWarm = false;

    if (!ok) return false;

    if (hibernateAfter) {
      il3820Cmd(0x10); il3820Data(0x01); // 屏控深度休眠
      epdReady = false;
    } else {
      // 3. 升压泵完全关断后再同步第二帧乒乓显存，彻底杜绝切页局刷产生高压串扰细线!
      il3820WriteRam(display.buf);
    }
    return true;
  }

  void begin(uint8_t rotation) {
    if (beforeSpi) beforeSpi();
    pinMode(EPD_BUSY, INPUT);
    // 仅在屏控处于就绪态时才把 BUSY=HIGH 判为卡死; 未就绪态 (如深睡醒来 0x10) BUSY 常高属正常，交由 il3820PushFrame 统一复位一次
    if (epdReady && digitalRead(EPD_BUSY) == HIGH) {
      Serial.println("[UI] EPD BUSY stuck HIGH before draw -> hardware reset!");
      epdHardwareReset();
      epdReady    = false;
      epdWarm     = false;
      turboLutSet = false;
      epdResetCount++;
    }
    restoreSpiPinsForEpd();
    display.setRotation(rotation == 3 ? 3 : 1);
    u8g2.begin(display);
    u8g2.setFontDirection(0);
    u8g2.setForegroundColor(GxEPD_BLACK);
    u8g2.setBackgroundColor(GxEPD_WHITE);
    u8g2.setFontMode(1);
    lastDrawMs = millis();
  }

  // 仅发 0x10 0x01 让屏控进入深度休眠 (<2ms，不重刷玻璃)，避免深睡前对已干净的画面多余全刷 2 秒!
  void hibernateOnly() {
    if (!epdReady) return;
    if (beforeSpi) beforeSpi();
    restoreSpiPinsForEpd();
    il3820Cmd(0x10); il3820Data(0x01);
    epdReady = false;
    epdWarm  = false;
    if (afterSpi) afterSpi();
  }

  void finish() {
    lastDrawMs = millis();
    if (afterSpi) afterSpi();
  }

  // 每帧刷完已立刻安全关断升压泵，此处保持空操作兼容主循环调用
  void checkIdlePowerOff(uint32_t idleMs = 15000UL) {
    (void)idleMs;
  }

  // 每次调用 setFont 后强制恢复透明模式与背景色，彻底杜绝黑斑/黑块
  void selectFont(const uint8_t* font, uint16_t fg = GxEPD_BLACK, uint16_t bg = GxEPD_WHITE) {
    u8g2.setFont(font);
    u8g2.setFontMode(1);
    u8g2.setForegroundColor(fg);
    u8g2.setBackgroundColor(bg);
  }

  void drawZh(int16_t x, int16_t y, const ZhBitmap& bmp, uint16_t color = GxEPD_BLACK) {
    display.drawBitmap(x, y, bmp.data, bmp.w, bmp.h, color);
  }

  static void formatCommaInt(long val, char* out, size_t outSize) {
    char raw[20];
    bool neg = (val < 0);
    unsigned long u = neg ? (unsigned long)(-val) : (unsigned long)val;
    snprintf(raw, sizeof(raw), "%lu", u);
    int len = strlen(raw);
    char rev[28];
    int ri = 0, count = 0;
    for (int i = len - 1; i >= 0; --i) {
      if (count > 0 && (count % 3) == 0) rev[ri++] = ',';
      rev[ri++] = raw[i];
      count++;
    }
    if (neg) rev[ri++] = '-';
    int oi = 0;
    for (int i = ri - 1; i >= 0 && oi < (int)outSize - 1; --i) {
      out[oi++] = rev[i];
    }
    out[oi] = '\0';
  }

  static void formatPriceFull(float price, char* outWhole, size_t wSize, char* outCents, size_t cSize) {
    if (!isfinite(price) || price < 0.0f || price > 1e8f) {
      snprintf(outWhole, wSize, "$--");
      snprintf(outCents, cSize, ".--");
      return;
    }
    long whole = (long)price;
    int cents = (int)((price - (float)whole) * 100.0f + 0.5f);
    if (cents >= 100) { whole += 1; cents -= 100; }
    if (cents < 0) cents = 0;
    char comma[20];
    formatCommaInt(whole, comma, sizeof(comma));
    snprintf(outWhole, wSize, "$%s", comma);
    snprintf(outCents, cSize, ".%02d", cents);
  }

  static void formatTickrDateTime(time_t utcNow, int8_t tzHours, uint32_t fallbackUtc, char* out, size_t outSize) {
    static const char* MONTHS[12] = {
      "Jan", "Feb", "Mar", "Apr", "May", "Jun",
      "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"
    };
    time_t eff = (utcNow > 1700000000) ? utcNow : (time_t)fallbackUtc;
    if (eff < 1700000000) {
      snprintf(out, outSize, "LIVE SYNC");
      return;
    }
    time_t loc = eff + (time_t)tzHours * 3600;
    struct tm* lt = gmtime(&loc);
    if (!lt) {
      snprintf(out, outSize, "LIVE");
      return;
    }
    int h24 = lt->tm_hour;
    const char* ampm = (h24 >= 12) ? "PM" : "AM";
    int h12 = h24 % 12;
    if (h12 == 0) h12 = 12;
    int monIdx = (lt->tm_mon >= 0 && lt->tm_mon < 12) ? lt->tm_mon : 0;
    snprintf(out, outSize, "%02d:%02d%s %02d %s %04d",
             h12, lt->tm_min, ampm, lt->tm_mday, MONTHS[monIdx], lt->tm_year + 1900);
  }

  void drawBatteryIcon(int16_t x, int16_t y, int pct, uint16_t fg) {
    display.drawRect(x, y, 15, 8, fg);
    display.fillRect(x + 15, y + 2, 2, 4, fg);
    int fillW = (pct * 11 + 50) / 100;
    if (fillW < 1 && pct > 0) fillW = 1;
    if (fillW > 11) fillW = 11;
    if (fillW > 0) display.fillRect(x + 2, y + 2, fillW, 4, fg);
  }

  // 右上角显示具体电量百分比 + 电池图标 (如 "99% [████]")
  void drawBatteryWithPct(int16_t rightEdgeX, int16_t iconY, int pct, uint16_t fg, uint16_t bg) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int16_t iconX = rightEdgeX - 17;
    drawBatteryIcon(iconX, iconY, pct, fg);
    char pctStr[8];
    snprintf(pctStr, sizeof(pctStr), "%d%%", pct);
    selectFont(u8g2_font_5x8_tr, fg, bg);
    int16_t tw = u8g2.getUTF8Width(pctStr);
    u8g2.setCursor(iconX - tw - 3, iconY + 7);
    u8g2.print(pctStr);
  }

  // 顶部时间: 正常显示当前时间; 断网/拉取失败时显示 "LAST + 最后一次成功更新时间"
  void formatHeaderTime(const AppConfig& cfg, const MarketSnapshot& snap, time_t utcNow,
                        char* out, size_t outSize) {
    if (staleReason != 0) {
      char t[32];
      uint32_t ok = (lastOkEpoch > 1700000000) ? lastOkEpoch : snap.latestSec;
      formatTickrDateTime((time_t)ok, cfg.tzOffsetHours, snap.latestSec, t, sizeof(t));
      snprintf(out, outSize, "LAST %s", t);
    } else {
      formatTickrDateTime(utcNow, cfg.tzOffsetHours, snap.latestSec, out, outSize);
    }
  }

  const ZhBitmap* staleBitmap() const {
    if (loadingStep == 1) return &ZH_LOADING;
    if (loadingStep >= 2) return &ZH_SYNCING;
    if (staleReason == 1) return &ZH_NET_DOWN;
    if (staleReason == 2) return &ZH_FETCH_FAIL;
    return nullptr;
  }

  // 分隔线 / 加载进度条二合一: 正常画 1px 细黑线，加载中自动变成 3px 阶梯进度条 (30% -> 72%)
  void drawDividerOrProgress(int16_t x, int16_t y, int16_t w) {
    if (loadingStep == 0) {
      display.drawFastHLine(x, y, w, GxEPD_BLACK);
      return;
    }
    int16_t fillW = (loadingStep == 1) ? ((w * 30) / 100) : ((w * 72) / 100);
    // 虚线底轨 + 3px 实心黑进度块
    for (int16_t gx = x; gx < x + w; gx += 3) {
      display.drawPixel(gx, y, GxEPD_BLACK);
    }
    display.fillRect(x, y - 1, fillW, 3, GxEPD_BLACK);
  }

  // 绘制左侧 Tickrmeter 标志性全黑品种块:
  //   顶部 (原 NASDAQ/CRYPTO 位置): 涨跌幅 (+2.70% / -0.25%)，纯白字无底色框，仅以 +/- 区分；断网时切换为「网络已断开」提示
  //   中部: 主品种代码 (BTC / ETH / SOL / NVDA / QQQ)
  //   下部 (原 USD 位置): 当前趋势周期 (15M / 1H / 4H / 1D)，按中键即时切换
  //   底部: 5 品种位置指示圆点
  void drawTickrSidebar(int16_t sideW, uint8_t assetIdx, const AssetInfo& asset,
                        const MarketSnapshot* pctSnap = nullptr, uint8_t tfIdx = 1) {
    display.fillRect(0, 0, sideW, 128, GxEPD_BLACK);

    const ZhBitmap* stale = staleBitmap();
    if (stale) {
      // 断网 / 拉取失败: 侧栏顶部白底黑字醒目提示 (侧栏所在屏幕列无走势图，不会触发面板竖线)
      int16_t bw = (int16_t)stale->w + 6;
      int16_t bx = (sideW - bw) / 2;
      display.fillRoundRect(bx, 6, bw, 17, 3, GxEPD_WHITE);
      drawZh(bx + 3, 9, *stale, GxEPD_BLACK);
    } else if (pctSnap && pctSnap->valid) {
      // 顶部涨跌幅: 纯白字 + / -，无反色框与底色，简洁直观
      char pctBuf[16];
      snprintf(pctBuf, sizeof(pctBuf), "%+.2f%%", pctSnap->changePct);
      selectFont(u8g2_font_helvB10_tr, GxEPD_WHITE, GxEPD_BLACK);
      int16_t pW = u8g2.getUTF8Width(pctBuf);
      if (pW > sideW - 6) {
        snprintf(pctBuf, sizeof(pctBuf), "%+.1f%%", pctSnap->changePct);
        pW = u8g2.getUTF8Width(pctBuf);
      }
      u8g2.setCursor((sideW - pW) / 2, 21);
      u8g2.print(pctBuf);
      display.drawFastHLine((sideW - 44) / 2, 28, 44, GxEPD_WHITE);
    } else {
      selectFont(u8g2_font_helvR08_tr, GxEPD_WHITE, GxEPD_BLACK);
      const char* ph = "--.--%";
      int16_t pW = u8g2.getUTF8Width(ph);
      u8g2.setCursor((sideW - pW) / 2, 20);
      u8g2.print(ph);
      display.drawFastHLine((sideW - 44) / 2, 28, 44, GxEPD_WHITE);
    }

    // 主品种代码 (BTC / ETH / SOL / NVDA / QQQ)
    selectFont(u8g2_font_helvB14_tr, GxEPD_WHITE, GxEPD_BLACK);
    int16_t symW = u8g2.getUTF8Width(asset.symbol);
    u8g2.setCursor((sideW - symW) / 2, 60);
    u8g2.print(asset.symbol);

    // 趋势周期 (15M / 1H / 4H / 1D，原 USD 位置，中键切换即时反映)
    const char* tfBadge = TIMEFRAMES[tfIdx % 4].badge;
    selectFont(u8g2_font_helvB12_tr, GxEPD_WHITE, GxEPD_BLACK);
    int16_t tfW = u8g2.getUTF8Width(tfBadge);
    u8g2.setCursor((sideW - tfW) / 2, 86);
    u8g2.print(tfBadge);

    // 底部 5 颗品种指示点 (当前品种实心白圆，其余空心小点)
    int16_t startX = (sideW - (ASSET_COUNT - 1) * 11) / 2;
    for (int i = 0; i < ASSET_COUNT; ++i) {
      int16_t dx = startX + i * 11;
      if (i == assetIdx) {
        display.fillCircle(dx, 115, 2, GxEPD_WHITE);
      } else {
        display.drawCircle(dx, 115, 1, GxEPD_WHITE);
      }
    }
  }

  // ==================== UI 0: Tickrmeter 经典巨字牌 (视觉居中精修版) ====================
  void renderThemeTickrmeter(const AppConfig& cfg,
                             const AssetInfo& asset,
                             const MarketSnapshot& snap,
                             const EnvReading& env,
                             time_t utcNow) {
    const int16_t sideW = 84;
    const int16_t rightW = 296 - sideW; // 212px
    uint8_t dispTf = (loadingStep > 0 || !snap.valid) ? cfg.timeframeIdx : snap.timeframeIdx;
    drawTickrSidebar(sideW, cfg.assetIdx, asset, &snap, dispTf);

    // 右上角: 时间日期 (08:12PM 01 Dec 2026) + 电量小图标
    char dtBuf[32];
    formatHeaderTime(cfg, snap, utcNow, dtBuf, sizeof(dtBuf));
    selectFont(u8g2_font_helvB08_tr, GxEPD_BLACK, GxEPD_WHITE);
    if (u8g2.getUTF8Width(dtBuf) > 152) {
      selectFont(u8g2_font_5x8_tr, GxEPD_BLACK, GxEPD_WHITE);
    }
    u8g2.setCursor(sideW + 10, 18);
    u8g2.print(dtBuf);
    drawBatteryWithPct(292, 9, env.batteryPct, GxEPD_BLACK, GxEPD_WHITE);
    drawDividerOrProgress(sideW + 10, 24, rightW - 20);

    if (!snap.valid) {
      selectFont(u8g2_font_helvB14_tr, GxEPD_BLACK, GxEPD_WHITE);
      u8g2.setCursor(sideW + 46, 72);
      u8g2.print(staleReason ? "No data" : "Syncing...");
      return;
    }

    // 中央: 超大号粗体价格，在右侧纯白画布内水平视觉居中
    char wholeStr[24], centStr[8], fullStr[32];
    formatPriceFull(snap.price, wholeStr, sizeof(wholeStr), centStr, sizeof(centStr));
    snprintf(fullStr, sizeof(fullStr), "%s%s", wholeStr, centStr);

    const int16_t maxRightW = rightW - 14;
    selectFont(u8g2_font_logisoso32_tf, GxEPD_BLACK, GxEPD_WHITE);
    int16_t fullW = u8g2.getUTF8Width(fullStr);

    if (fullW <= maxRightW) {
      int16_t px = sideW + (rightW - fullW) / 2;
      u8g2.setCursor(px, 76);
      u8g2.print(fullStr);
    } else {
      int16_t wW = u8g2.getUTF8Width(wholeStr);
      selectFont(u8g2_font_helvB12_tr, GxEPD_BLACK, GxEPD_WHITE);
      int16_t cW = u8g2.getUTF8Width(centStr);
      if (wW + cW + 2 <= maxRightW) {
        int16_t px = sideW + (rightW - (wW + cW + 2)) / 2;
        selectFont(u8g2_font_logisoso32_tf, GxEPD_BLACK, GxEPD_WHITE);
        u8g2.setCursor(px, 76);
        u8g2.print(wholeStr);
        selectFont(u8g2_font_helvB12_tr, GxEPD_BLACK, GxEPD_WHITE);
        u8g2.setCursor(px + wW + 2, 76);
        u8g2.print(centStr);
      } else {
        selectFont(u8g2_font_logisoso24_tf, GxEPD_BLACK, GxEPD_WHITE);
        int16_t smW = u8g2.getUTF8Width(fullStr);
        u8g2.setCursor(sideW + (rightW - smW) / 2, 74);
        u8g2.print(fullStr);
      }
    }

    // 底部: 周期涨跌幅 + 绝对涨跌额 (视觉居中)
    const char* tfLbl = TIMEFRAMES[(snap.valid ? snap.timeframeIdx : cfg.timeframeIdx) % 4].tickrLabel;
    bool isUp = (snap.changePct >= 0.0f);
    char chgText[44];
    if (fabs(snap.changeUsd) >= 100.0f) {
      snprintf(chgText, sizeof(chgText), "%s %c%.2f%% (%c$%.0f)",
               tfLbl, isUp ? '+' : '-', fabs(snap.changePct),
               isUp ? '+' : '-', fabs(snap.changeUsd));
    } else {
      snprintf(chgText, sizeof(chgText), "%s %c%.2f%% (%c$%.2f)",
               tfLbl, isUp ? '+' : '-', fabs(snap.changePct),
               isUp ? '+' : '-', fabs(snap.changeUsd));
    }

    selectFont(u8g2_font_helvB08_tr, isUp ? GxEPD_BLACK : GxEPD_WHITE, isUp ? GxEPD_WHITE : GxEPD_BLACK);
    int16_t cw = u8g2.getUTF8Width(chgText);
    if (cw > rightW - 26) {
      // 超宽时自动精简为标准 Tickrmeter 短文案
      snprintf(chgText, sizeof(chgText), "%s %c %.2f%%",
               tfLbl, isUp ? '+' : '-', fabs(snap.changePct));
      selectFont(u8g2_font_helvB10_tr, isUp ? GxEPD_BLACK : GxEPD_WHITE, isUp ? GxEPD_WHITE : GxEPD_BLACK);
      cw = u8g2.getUTF8Width(chgText);
    }

    int16_t totalPillW = cw + 16;
    int16_t bx = sideW + (rightW - totalPillW) / 2;
    if (isUp) {
      display.drawRoundRect(bx - 5, 99, totalPillW + 10, 19, 3, GxEPD_BLACK);
      u8g2.setCursor(bx, 112);
      u8g2.print(chgText);
      int16_t tx = bx + cw + 5;
      display.fillTriangle(tx, 111, tx + 7, 111, tx + 3, 104, GxEPD_BLACK);
    } else {
      display.fillRoundRect(bx - 5, 99, totalPillW + 10, 19, 3, GxEPD_BLACK);
      u8g2.setCursor(bx, 112);
      u8g2.print(chgText);
      int16_t tx = bx + cw + 5;
      display.fillTriangle(tx, 105, tx + 7, 105, tx + 3, 112, GxEPD_WHITE);
    }
  }

  // ==================== UI 1: Tickrmeter + K 线蜡烛图 (左黑品种牌 + 右上报价 + 右下24根K线) ====================
  void renderThemeTickrKline(const AppConfig& cfg,
                             const AssetInfo& asset,
                             const MarketSnapshot& snap,
                             const EnvReading& env,
                             time_t utcNow) {
    const int16_t sideW = 78;
    uint8_t dispTf = (loadingStep > 0 || !snap.valid) ? cfg.timeframeIdx : snap.timeframeIdx;
    drawTickrSidebar(sideW, cfg.assetIdx, asset, &snap, dispTf);

    char dtBuf[32];
    formatHeaderTime(cfg, snap, utcNow, dtBuf, sizeof(dtBuf));
    selectFont(u8g2_font_5x8_tr, GxEPD_BLACK, GxEPD_WHITE);
    u8g2.setCursor(sideW + 8, 12);
    u8g2.print(dtBuf);
    drawBatteryWithPct(292, 4, env.batteryPct, GxEPD_BLACK, GxEPD_WHITE);

    if (!snap.valid) {
      selectFont(u8g2_font_helvB12_tr, GxEPD_BLACK, GxEPD_WHITE);
      u8g2.setCursor(sideW + 12, 68);
      u8g2.print(staleReason ? "No data" : "Syncing...");
      return;
    }

    char wholeStr[24], centStr[8], fullStr[32];
    formatPriceFull(snap.price, wholeStr, sizeof(wholeStr), centStr, sizeof(centStr));
    snprintf(fullStr, sizeof(fullStr), "%s%s", wholeStr, centStr);

    selectFont(u8g2_font_logisoso24_tf, GxEPD_BLACK, GxEPD_WHITE);
    int16_t pw = u8g2.getUTF8Width(fullStr);
    if (pw <= 204) {
      u8g2.setCursor(sideW + 8, 44);
      u8g2.print(fullStr);
    } else {
      selectFont(u8g2_font_logisoso22_tf, GxEPD_BLACK, GxEPD_WHITE);
      pw = u8g2.getUTF8Width(fullStr);
      u8g2.setCursor(sideW + 8, 44);
      u8g2.print((pw <= 204) ? fullStr : wholeStr);
    }

    drawDividerOrProgress(sideW + 8, 50, 204);

    // 下半区: 24 根空/实心 OHLC 蜡烛图 (x = 85..291, y = 55..113)
    int count = (snap.candleCount > 25) ? 25 : (int)snap.candleCount;
    int startIdx = (count > 24) ? (count - 24) : 0;
    int nBars = count - startIdx;
    if (nBars >= 2) {
      const int16_t kx = sideW + 8;
      const int16_t ky = 55;
      const int16_t kw = 204;
      const int16_t kh = 58;

      float minP = snap.candles[startIdx].l, maxP = snap.candles[startIdx].h;
      int idxMax = 0, idxMin = 0;
      for (int i = 0; i < nBars; ++i) {
        const CandleBar& c = snap.candles[startIdx + i];
        if (c.h > maxP) { maxP = c.h; idxMax = i; }
        if (c.l < minP) { minP = c.l; idxMin = i; }
      }
      float span = maxP - minP;
      if (span < 0.05f) span = 1.0f;
      float pad = span * 0.07f;
      float sMin = minP - pad, sSpan = (maxP + pad) - sMin;

      auto p2y = [&](float v) -> int16_t {
        int16_t y = ky + kh - 1 - (int16_t)(((v - sMin) / sSpan) * (kh - 1) + 0.5f);
        if (y < ky) y = ky;
        if (y > ky + kh - 1) y = ky + kh - 1;
        return y;
      };

      // 水平虚线网格 (中线 + 基准价线)
      int16_t midY = ky + kh / 2;
      for (int16_t gx = kx; gx < kx + kw; gx += 5) display.drawPixel(gx, midY, GxEPD_BLACK);
      if (snap.refPrice >= minP && snap.refPrice <= maxP) {
        int16_t refY = p2y(snap.refPrice);
        for (int16_t gx = kx; gx < kx + kw; gx += 3) display.drawPixel(gx, refY, GxEPD_BLACK);
      }

      int16_t pitch = kw / nBars; // 24根时为 8px
      int16_t xOff  = kx + (kw - pitch * nBars) / 2;
      int16_t bodyW = (pitch >= 8) ? 5 : ((pitch >= 6) ? 4 : 3);

      for (int i = 0; i < nBars; ++i) {
        const CandleBar& c = snap.candles[startIdx + i];
        int16_t cx = xOff + i * pitch + pitch / 2;
        int16_t yH = p2y(c.h), yL = p2y(c.l);
        int16_t yO = p2y(c.o), yC = p2y(c.c);
        display.drawFastVLine(cx, yH, yL - yH + 1, GxEPD_BLACK);
        int16_t topY = (yO < yC) ? yO : yC;
        int16_t bh = abs(yC - yO);
        if (bh < 2) bh = 2;
        int16_t bx = cx - bodyW / 2;
        if (c.c >= c.o) {
          display.fillRect(bx, topY, bodyW, bh, GxEPD_WHITE);
          display.drawRect(bx, topY, bodyW, bh, GxEPD_BLACK);
        } else {
          display.fillRect(bx, topY, bodyW, bh, GxEPD_BLACK);
        }
      }

      // 最高 / 最低点微标
      int16_t maxCx = xOff + idxMax * pitch + pitch / 2;
      int16_t minCx = xOff + idxMin * pitch + pitch / 2;
      int16_t maxPy = p2y(maxP), minPy = p2y(minP);
      if (maxPy >= ky + 3) display.fillTriangle(maxCx - 2, maxPy - 3, maxCx + 2, maxPy - 3, maxCx, maxPy - 1, GxEPD_BLACK);
      if (minPy <= ky + kh - 4) display.fillTriangle(minCx - 2, minPy + 3, minCx + 2, minPy + 3, minCx, minPy + 1, GxEPD_BLACK);

      // 底部高低区间与数据源信息条 (周期已升格至左侧栏)
      display.drawFastHLine(kx, ky + kh, kw, GxEPD_BLACK);
      selectFont(u8g2_font_5x8_tr, GxEPD_BLACK, GxEPD_WHITE);
      char rangeInfo[44];
      if (maxP >= 1000.0f) {
        snprintf(rangeInfo, sizeof(rangeInfo), "L:%.0f  H:%.0f", minP, maxP);
      } else {
        snprintf(rangeInfo, sizeof(rangeInfo), "L:%.2f  H:%.2f", minP, maxP);
      }
      u8g2.setCursor(kx, 124);
      u8g2.print(rangeInfo);
      char srcTag[20];
      if (snap.timeframeIdx != cfg.timeframeIdx) {
        snprintf(srcTag, sizeof(srcTag), "%s by Rick", TIMEFRAMES[snap.timeframeIdx % 4].badge);
      } else {
        strlcpy(srcTag, "by Rick", sizeof(srcTag));
      }
      int16_t swTag = u8g2.getUTF8Width(srcTag);
      u8g2.setCursor(kx + kw - swTag, 124);
      u8g2.print(srcTag);
    }
  }

  // ==================== UI 2: Tickrmeter + 迷你走势混合牌 ====================
  void renderThemeTickrSpark(const AppConfig& cfg,
                             const AssetInfo& asset,
                             const MarketSnapshot& snap,
                             const EnvReading& env,
                             time_t utcNow) {
    const int16_t sideW = 78;
    uint8_t dispTf = (loadingStep > 0 || !snap.valid) ? cfg.timeframeIdx : snap.timeframeIdx;
    drawTickrSidebar(sideW, cfg.assetIdx, asset, &snap, dispTf);

    char dtBuf[32];
    formatHeaderTime(cfg, snap, utcNow, dtBuf, sizeof(dtBuf));
    selectFont(u8g2_font_5x8_tr, GxEPD_BLACK, GxEPD_WHITE);
    u8g2.setCursor(sideW + 8, 12);
    u8g2.print(dtBuf);
    drawBatteryWithPct(292, 4, env.batteryPct, GxEPD_BLACK, GxEPD_WHITE);

    if (!snap.valid) {
      selectFont(u8g2_font_helvB12_tr, GxEPD_BLACK, GxEPD_WHITE);
      u8g2.setCursor(sideW + 12, 68);
      u8g2.print(staleReason ? "No data" : "Syncing...");
      return;
    }

    char wholeStr[24], centStr[8], fullStr[32];
    formatPriceFull(snap.price, wholeStr, sizeof(wholeStr), centStr, sizeof(centStr));
    snprintf(fullStr, sizeof(fullStr), "%s%s", wholeStr, centStr);

    selectFont(u8g2_font_logisoso24_tf, GxEPD_BLACK, GxEPD_WHITE);
    int16_t pw = u8g2.getUTF8Width(fullStr);
    if (pw <= 204) {
      u8g2.setCursor(sideW + 8, 44);
      u8g2.print(fullStr);
    } else {
      selectFont(u8g2_font_logisoso22_tf, GxEPD_BLACK, GxEPD_WHITE);
      pw = u8g2.getUTF8Width(fullStr);
      u8g2.setCursor(sideW + 8, 44);
      u8g2.print((pw <= 204) ? fullStr : wholeStr);
    }

    drawDividerOrProgress(sideW + 8, 50, 204);

    // 下半区: 无框流线走势曲线 + 低串扰斜向半色调网点阴影 (x = 86..290, y = 55..113)
    // 避开单列 1/3 高频方波 (0xB6/0xDB/0x6D)，改用 2px 水平间距 + 1/6 纵向交错微点，彻底根治 IL3820 栅极列串扰竖线!
    int count = (snap.candleCount > 25) ? 25 : (int)snap.candleCount;
    int startIdx = (count > 24) ? (count - 24) : 0;
    int nBars = count - startIdx;
    if (nBars >= 2) {
      const int16_t sx = sideW + 8;
      const int16_t sy = 55;
      const int16_t sw = 204;
      const int16_t sh = 58;

      float minC = snap.candles[startIdx].c, maxC = snap.candles[startIdx].c;
      for (int i = 0; i < nBars; ++i) {
        float c = snap.candles[startIdx + i].c;
        if (c < minC) minC = c;
        if (c > maxC) maxC = c;
      }
      float span = maxC - minC;
      if (span < 0.01f) span = 1.0f;

      auto c2y = [&](float v) -> int16_t {
        float norm = (v - minC) / span;
        return sy + sh - 3 - (int16_t)(norm * (sh - 6) + 0.5f);
      };

      // 若昨收/区间基准价在画面内，绘一条精致水平参考点划线 (一眼看清在水上还是水下!)
      if (snap.refPrice >= minC && snap.refPrice <= maxC) {
        int16_t refY = c2y(snap.refPrice);
        for (int16_t gx = sx; gx <= sx + sw; gx += 4) {
          display.drawPixel(gx, refY, GxEPD_BLACK);
        }
      }

      for (int i = 0; i < nBars - 1; ++i) {
        int16_t x0 = sx + (i * sw) / (nBars - 1);
        int16_t x1 = sx + ((i + 1) * sw) / (nBars - 1);
        int16_t y0 = c2y(snap.candles[startIdx + i].c);
        int16_t y1 = c2y(snap.candles[startIdx + i + 1].c);

        for (int16_t px = x0; px <= x1; ++px) {
          if ((px & 1) != 0) continue;
          float t = (x1 > x0) ? (float)(px - x0) / (float)(x1 - x0) : 0.0f;
          int16_t cy = (int16_t)(y0 + t * (y1 - y0) + 0.5f);
          int16_t phase = ((px >> 1) * 2) % 6;
          for (int16_t py = cy + 2; py <= sy + sh; ++py) {
            if (((py + phase) % 6) == 0) {
              display.drawPixel(px, py, GxEPD_BLACK);
            }
          }
        }
        display.drawLine(x0, y0, x1, y1, GxEPD_BLACK);
        display.drawLine(x0, y0 + 1, x1, y1 + 1, GxEPD_BLACK);
      }
      int16_t lastY = c2y(snap.candles[count - 1].c);
      display.fillCircle(sx + sw, lastY, 3, GxEPD_BLACK);

      // 底部左右显示区间高低点与数据源 (周期已移至左侧栏)
      selectFont(u8g2_font_5x8_tr, GxEPD_BLACK, GxEPD_WHITE);
      char rangeInfo[44];
      if (snap.high >= 1000.0f) {
        snprintf(rangeInfo, sizeof(rangeInfo), "L:%.0f  H:%.0f", snap.low, snap.high);
      } else {
        snprintf(rangeInfo, sizeof(rangeInfo), "L:%.2f  H:%.2f", snap.low, snap.high);
      }
      u8g2.setCursor(sx, 124);
      u8g2.print(rangeInfo);
      char srcTag[20];
      if (snap.timeframeIdx != cfg.timeframeIdx) {
        snprintf(srcTag, sizeof(srcTag), "%s by Rick", TIMEFRAMES[snap.timeframeIdx % 4].badge);
      } else {
        strlcpy(srcTag, "by Rick", sizeof(srcTag));
      }
      int16_t swTag = u8g2.getUTF8Width(srcTag);
      u8g2.setCursor(sx + sw - swTag, 124);
      u8g2.print(srcTag);
    }
  }

  // ==================== UI 2 & UI 3: Pro K线蜡烛图 / Swiss 面积走势全景看板 ====================
  void renderThemeFullChart(const AppConfig& cfg,
                            const AssetInfo& asset,
                            const MarketSnapshot& snap,
                            const EnvReading& env,
                            time_t utcNow,
                            bool isCandlestick) {
    time_t eff = (utcNow > 1700000000) ? utcNow : (time_t)snap.latestSec;
    if (staleReason != 0) eff = (lastOkEpoch > 1700000000) ? (time_t)lastOkEpoch : (time_t)snap.latestSec;
    time_t loc = eff + (time_t)cfg.tzOffsetHours * 3600;
    struct tm* lt = gmtime(&loc);
    int curHour = lt ? lt->tm_hour : 0;
    int curMin  = lt ? lt->tm_min  : 0;

    // [A] 顶部状态栏 (y = 0..14)
    display.fillRect(0, 0, 96, 14, GxEPD_BLACK);
    char hdrTag[20];
    snprintf(hdrTag, sizeof(hdrTag), "%s·%s", asset.symbol, TIMEFRAMES[(snap.valid ? snap.timeframeIdx : cfg.timeframeIdx) % 4].badge);
    selectFont(u8g2_font_helvB08_tr, GxEPD_WHITE, GxEPD_BLACK);
    u8g2.setCursor(5, 11);
    // 用纯 ASCII 空格连接保证 _tr 字体完美显示
    snprintf(hdrTag, sizeof(hdrTag), "%s %s", asset.symbol, TIMEFRAMES[(snap.valid ? snap.timeframeIdx : cfg.timeframeIdx) % 4].badge);
    if (const ZhBitmap* stale = staleBitmap()) {
      drawZh((96 - (int16_t)stale->w) / 2, 1, *stale, GxEPD_WHITE);
    } else {
      u8g2.print(hdrTag);
      int16_t tw = u8g2.getUTF8Width(hdrTag);
      drawZh(9 + tw, 1, isCandlestick ? ZH_KLINE : ZH_TREND, GxEPD_WHITE);
    }

    // 顶部中间显示 5 品种导航栏 (当前品种反白小块!)
    int16_t navX = 102;
    selectFont(u8g2_font_5x8_tr, GxEPD_BLACK, GxEPD_WHITE);
    for (int i = 0; i < ASSET_COUNT; ++i) {
      int16_t w = strlen(ASSETS[i].symbol) * 5 + 4;
      if (i == cfg.assetIdx) {
        display.fillRect(navX, 2, w, 10, GxEPD_BLACK);
        selectFont(u8g2_font_5x8_tr, GxEPD_WHITE, GxEPD_BLACK);
        u8g2.setCursor(navX + 2, 10);
        u8g2.print(ASSETS[i].symbol);
      } else {
        selectFont(u8g2_font_5x8_tr, GxEPD_BLACK, GxEPD_WHITE);
        u8g2.setCursor(navX + 2, 10);
        u8g2.print(ASSETS[i].symbol);
      }
      navX += w + 2;
    }

    char timeStr[10];
    snprintf(timeStr, sizeof(timeStr), "%02d:%02d", curHour, curMin);
    selectFont(u8g2_font_5x8_tr, GxEPD_BLACK, GxEPD_WHITE);
    u8g2.setCursor(220, 10);
    u8g2.print(timeStr);
    drawBatteryWithPct(293, 3, env.batteryPct, GxEPD_BLACK, GxEPD_WHITE);

    drawDividerOrProgress(0, 14, 296);

    if (!snap.valid) {
      selectFont(u8g2_font_helvB12_tr, GxEPD_BLACK, GxEPD_WHITE);
      u8g2.setCursor(86, 76);
      u8g2.print(staleReason ? "No data" : "Loading data...");
      return;
    }

    // [B] 核心价格与高低指标区 (y = 16..46)
    char wholeStr[24], centStr[8];
    formatPriceFull(snap.price, wholeStr, sizeof(wholeStr), centStr, sizeof(centStr));

    selectFont(u8g2_font_logisoso22_tf, GxEPD_BLACK, GxEPD_WHITE);
    u8g2.setCursor(2, 42);
    u8g2.print(wholeStr);
    int16_t pw = u8g2.getUTF8Width(wholeStr);
    if (2 + pw + 22 < 136) {
      selectFont(u8g2_font_helvB08_tr, GxEPD_BLACK, GxEPD_WHITE);
      u8g2.setCursor(3 + pw, 42);
      u8g2.print(centStr);
    }

    int16_t badgeX = 138, badgeY = 18, badgeW = 68, badgeH = 15;
    bool isUp = (snap.changePct >= 0.0f);
    char pctStr[16];
    snprintf(pctStr, sizeof(pctStr), "%+.2f%%", snap.changePct);

    if (isUp) {
      display.drawRect(badgeX, badgeY, badgeW, badgeH, GxEPD_BLACK);
      display.drawFastHLine(badgeX + 1, badgeY + badgeH, badgeW, GxEPD_BLACK);
      selectFont(u8g2_font_helvB08_tr, GxEPD_BLACK, GxEPD_WHITE);
      u8g2.setCursor(badgeX + 5, badgeY + 11);
      u8g2.print(pctStr);
      display.fillTriangle(badgeX + badgeW - 9, badgeY + 10,
                           badgeX + badgeW - 3, badgeY + 10,
                           badgeX + badgeW - 6, badgeY + 4, GxEPD_BLACK);
    } else {
      display.fillRoundRect(badgeX, badgeY, badgeW, badgeH, 2, GxEPD_BLACK);
      selectFont(u8g2_font_helvB08_tr, GxEPD_WHITE, GxEPD_BLACK);
      u8g2.setCursor(badgeX + 5, badgeY + 11);
      u8g2.print(pctStr);
      display.fillTriangle(badgeX + badgeW - 9, badgeY + 5,
                           badgeX + badgeW - 3, badgeY + 5,
                           badgeX + badgeW - 6, badgeY + 11, GxEPD_WHITE);
    }

    char deltaStr[24];
    if (fabs(snap.changeUsd) >= 100.0f) {
      snprintf(deltaStr, sizeof(deltaStr), "%c$%.0f", snap.changeUsd >= 0 ? '+' : '-', fabs(snap.changeUsd));
    } else {
      snprintf(deltaStr, sizeof(deltaStr), "%c$%.2f", snap.changeUsd >= 0 ? '+' : '-', fabs(snap.changeUsd));
    }
    selectFont(u8g2_font_5x8_tr, GxEPD_BLACK, GxEPD_WHITE);
    int16_t dw = strlen(deltaStr) * 5;
    u8g2.setCursor(badgeX + (badgeW - dw) / 2, 43);
    u8g2.print(deltaStr);

    for (int16_t vy = 18; vy <= 44; vy += 2) display.drawPixel(210, vy, GxEPD_BLACK);

    drawZh(214, 17, ZH_HIGH, GxEPD_BLACK);
    drawZh(214, 32, ZH_LOW,  GxEPD_BLACK);

    char hiStr[16], loStr[16];
    if (snap.high >= 1000.0f) {
      formatCommaInt((long)(snap.high + 0.5f), hiStr, sizeof(hiStr));
      formatCommaInt((long)(snap.low + 0.5f),  loStr, sizeof(loStr));
    } else {
      snprintf(hiStr, sizeof(hiStr), "%.2f", snap.high);
      snprintf(loStr, sizeof(loStr), "%.2f", snap.low);
    }
    selectFont(u8g2_font_6x12_tf, GxEPD_BLACK, GxEPD_WHITE);
    u8g2.setCursor(294 - strlen(hiStr) * 6, 27);
    u8g2.print(hiStr);
    u8g2.setCursor(294 - strlen(loStr) * 6, 42);
    u8g2.print(loStr);

    display.drawFastHLine(0, 47, 296, GxEPD_BLACK);

    // [C] 24 根 K线 / 面积图 (y = 51..127)
    const int16_t plotX = 3, plotY = 51, plotW = 246, plotH = 64;
    int count = (snap.candleCount > 25) ? 25 : (int)snap.candleCount;
    int startIdx = (count > 24) ? (count - 24) : 0;
    int nBars = count - startIdx;
    if (nBars < 2) return;

    float minP = snap.candles[startIdx].l, maxP = snap.candles[startIdx].h;
    int idxMax = 0, idxMin = 0;
    for (int i = 0; i < nBars; ++i) {
      const CandleBar& c = snap.candles[startIdx + i];
      if (c.h > maxP) { maxP = c.h; idxMax = i; }
      if (c.l < minP) { minP = c.l; idxMin = i; }
    }
    float span = maxP - minP;
    if (span < 0.05f) span = 1.0f;
    float pad = span * 0.07f;
    float scaleMin = minP - pad, scaleSpan = (maxP + pad) - scaleMin;

    auto priceToY = [&](float p) -> int16_t {
      int16_t y = plotY + plotH - 1 - (int16_t)(((p - scaleMin) / scaleSpan) * (plotH - 1) + 0.5f);
      if (y < plotY) y = plotY;
      if (y > plotY + plotH - 1) y = plotY + plotH - 1;
      return y;
    };

    for (int g = 1; g <= 3; ++g) {
      int16_t gy = plotY + (plotH * g) / 4;
      for (int16_t gx = plotX; gx < plotX + plotW; gx += 4) display.drawPixel(gx, gy, GxEPD_BLACK);
    }
    display.drawFastHLine(plotX, plotY + plotH, plotW + 2, GxEPD_BLACK);
    display.drawFastVLine(plotX + plotW + 1, plotY, plotH + 1, GxEPD_BLACK);

    int16_t slotPitch = plotW / nBars;
    int16_t xOffset = plotX + (plotW - slotPitch * nBars) / 2;

    // X 轴均匀时间刻度 (每 6 根标一处)
    selectFont(u8g2_font_5x8_tr, GxEPD_BLACK, GxEPD_WHITE);
    for (int i = 2; i < nBars; i += 6) {
      const CandleBar& c = snap.candles[startIdx + i];
      int16_t cx = xOffset + i * slotPitch + slotPitch / 2;
      for (int16_t vy = plotY; vy < plotY + plotH; vy += 4) display.drawPixel(cx, vy, GxEPD_BLACK);
      display.drawFastVLine(cx, plotY + plotH, 3, GxEPD_BLACK);
      if (c.t > 1700000000) {
        time_t btSec = (time_t)c.t + (time_t)cfg.tzOffsetHours * 3600;
        struct tm* bt = gmtime(&btSec);
        if (bt) {
          char xLbl[16];
          if (cfg.timeframeIdx == 3) {
            snprintf(xLbl, sizeof(xLbl), "%02d/%02d", (bt->tm_mon + 1) % 100, bt->tm_mday % 100);
          } else {
            snprintf(xLbl, sizeof(xLbl), "%02d:%02d", bt->tm_hour % 100, bt->tm_min % 100);
          }
          int16_t lx = cx - 12;
          if (lx >= 1 && lx + 25 <= plotX + plotW - 6) {
            u8g2.setCursor(lx, 126);
            u8g2.print(xLbl);
          }
        }
      }
    }

    int16_t latestY = priceToY(snap.price);
    for (int16_t gx = plotX; gx <= plotX + plotW; gx += 3) display.drawPixel(gx, latestY, GxEPD_BLACK);

    if (isCandlestick) {
      int16_t bodyW = (slotPitch >= 9) ? 6 : ((slotPitch >= 6) ? 4 : 3);
      for (int i = 0; i < nBars; ++i) {
        const CandleBar& c = snap.candles[startIdx + i];
        int16_t cx = xOffset + i * slotPitch + slotPitch / 2;
        int16_t yH = priceToY(c.h), yL = priceToY(c.l);
        int16_t yO = priceToY(c.o), yC = priceToY(c.c);
        display.drawFastVLine(cx, yH, yL - yH + 1, GxEPD_BLACK);
        int16_t topY = (yO < yC) ? yO : yC;
        int16_t bh = abs(yC - yO);
        if (bh < 2) bh = 2;
        int16_t bx = cx - bodyW / 2;
        if (c.c >= c.o) {
          display.fillRect(bx, topY, bodyW, bh, GxEPD_WHITE);
          display.drawRect(bx, topY, bodyW, bh, GxEPD_BLACK);
        } else {
          display.fillRect(bx, topY, bodyW, bh, GxEPD_BLACK);
        }
      }
      int16_t maxCx = xOffset + idxMax * slotPitch + slotPitch / 2;
      int16_t minCx = xOffset + idxMin * slotPitch + slotPitch / 2;
      int16_t maxPy = priceToY(maxP), minPy = priceToY(minP);
      if (maxPy >= plotY + 3) display.fillTriangle(maxCx - 2, maxPy - 3, maxCx + 2, maxPy - 3, maxCx, maxPy - 1, GxEPD_BLACK);
      if (minPy <= plotY + plotH - 4) display.fillTriangle(minCx - 2, minPy + 3, minCx + 2, minPy + 3, minCx, minPy + 1, GxEPD_BLACK);
    } else {
      for (int i = 0; i < nBars - 1; ++i) {
        int16_t x0 = xOffset + i * slotPitch + slotPitch / 2;
        int16_t x1 = xOffset + (i + 1) * slotPitch + slotPitch / 2;
        int16_t y0 = priceToY(snap.candles[startIdx + i].c);
        int16_t y1 = priceToY(snap.candles[startIdx + i + 1].c);
        for (int16_t px = x0; px <= x1; ++px) {
          if ((px & 1) != 0) continue;
          float t = (x1 > x0) ? (float)(px - x0) / (float)(x1 - x0) : 0.0f;
          int16_t cy = (int16_t)(y0 + t * (y1 - y0) + 0.5f);
          int16_t phase = ((px >> 1) * 2) % 6;
          for (int16_t py = cy + 2; py < plotY + plotH; ++py) {
            if (((py + phase) % 6) == 0) display.drawPixel(px, py, GxEPD_BLACK);
          }
        }
        display.drawLine(x0, y0, x1, y1, GxEPD_BLACK);
        if (y0 + 1 < plotY + plotH && y1 + 1 < plotY + plotH) display.drawLine(x0, y0 + 1, x1, y1 + 1, GxEPD_BLACK);
      }
      int16_t lastX = xOffset + (nBars - 1) * slotPitch + slotPitch / 2;
      display.fillCircle(lastX, latestY, 3, GxEPD_BLACK);
      display.drawCircle(lastX, latestY, 4, GxEPD_WHITE);
    }

    selectFont(u8g2_font_5x8_tr, GxEPD_BLACK, GxEPD_WHITE);
    char yTop[12], yMid[12], yBot[12];
    const char* fmt = (maxP >= 1000.0f) ? "%.0f" : "%.1f";
    snprintf(yTop, sizeof(yTop), fmt, maxP);
    snprintf(yMid, sizeof(yMid), fmt, (maxP + minP) * 0.5f);
    snprintf(yBot, sizeof(yBot), fmt, minP);
    u8g2.setCursor(253, plotY + 6);            u8g2.print(yTop);
    u8g2.setCursor(253, plotY + plotH / 2 + 3); u8g2.print(yMid);
    u8g2.setCursor(253, plotY + plotH - 1);    u8g2.print(yBot);

    u8g2.setCursor(253, 126);
    u8g2.print("by Rick");
  }

  // 纯内存绘制 296x128 帧缓冲 (不碰任何 SPI/GPIO)，供哈希比对与刷屏复用
  void composeFrame(const AppConfig& cfg,
                    const AssetInfo& asset,
                    const MarketSnapshot& snap,
                    const EnvReading& env,
                    time_t utcNow) {
    display.setRotation(cfg.rotation == 3 ? 3 : 1);
    u8g2.begin(display);
    u8g2.setFontDirection(0);
    u8g2.setForegroundColor(GxEPD_BLACK);
    u8g2.setBackgroundColor(GxEPD_WHITE);
    u8g2.setFontMode(1);
    display.fillScreen(GxEPD_WHITE);
    switch (cfg.uiTheme % 5) {
      case 0: renderThemeTickrmeter(cfg, asset, snap, env, utcNow); break;
      case 1: renderThemeTickrKline(cfg, asset, snap, env, utcNow); break;
      case 2: renderThemeTickrSpark(cfg, asset, snap, env, utcNow); break;
      case 3: renderThemeFullChart(cfg, asset, snap, env, utcNow, true);  break;
      case 4: renderThemeFullChart(cfg, asset, snap, env, utcNow, false); break;
    }
  }

  // ==================== 统一渲染入口 (零干扰软 SPI + 同帧省电跳过 + 异常自愈) ====================
  // 返回 true 表示实际刷新了墨水屏，false 表示帧像素完全一致已省电跳过
  bool renderActiveScreen(const AppConfig& cfg,
                          const MarketSnapshot& snap,
                          const EnvReading& env,
                          time_t utcNow,
                          bool fullRefresh,
                          bool hibernateAfter = false,
                          bool skipIfUnchanged = false,
                          uint32_t prevFrameHash = 0,
                          uint32_t* outFrameHash = nullptr) {
    const AssetInfo& asset = ASSETS[cfg.assetIdx % ASSET_COUNT];
    uint32_t t0 = millis();

    // 1. 纯内存绘制 296x128 帧缓冲并算哈希 (~12ms，不唤醒屏控!)
    composeFrame(cfg, asset, snap, env, utcNow);
    uint32_t curHash = fnv1a32(display.buf, FRAME_BUF_BYTES);
    if (outFrameHash) *outFrameHash = curHash;

    // 2. 深睡定时唤醒且画面 100% 像素一致 (如持续断网) -> 直接跳过 2 秒全刷，零墨水屏耗电!
    if (skipIfUnchanged && prevFrameHash != 0 && curHash == prevFrameHash) {
      if (hibernateAfter && epdReady) {
        hibernateOnly();
      }
      lastDrawDurationMs = millis() - t0;
      Serial.printf("[UI] Frame unchanged (hash=%08lX) -> skipped EPD draw (%lu ms)!\n",
                    (unsigned long)curHash, (unsigned long)lastDrawDurationMs);
      return false;
    }

    bool doFull = fullRefresh || !epdReady;

    for (int attempt = 0; attempt < 2; ++attempt) {
      uint32_t tAttempt = millis();
      begin(cfg.rotation);
      if (attempt > 0) {
        composeFrame(cfg, asset, snap, env, utcNow);
      }

      // 3. 关升压连续软 SPI 写入 + 极速刷新 + 立刻关升压 + 关升压后再写第二遍乒乓显存
      uint32_t tDisp = millis();
      bool pushOk = il3820PushFrame(doFull, hibernateAfter);
      uint32_t dispMs = millis() - tDisp;
      // 屏控进入深度休眠 (0x10) 后 BUSY 会一直保持高电平，属正常现象，不能当作卡死
      bool busyStuck = false;
      if (!hibernateAfter && digitalRead(EPD_BUSY) == HIGH) {
        uint32_t tb = millis();
        while (digitalRead(EPD_BUSY) == HIGH && millis() - tb < 400UL) {
          delay(5);
          ESP.wdtFeed();
        }
        busyStuck = (digitalRead(EPD_BUSY) == HIGH);
      }

      if ((!pushOk || busyStuck) && attempt == 0) {
        Serial.printf("[UI] Abnormal EPD refresh (%lums, ok=%d, busy=%d) -> self-heal!\n",
                      (unsigned long)dispMs, (int)pushOk, (int)busyStuck);
        epdHardwareReset();
        epdReady    = false;
        epdWarm     = false;
        turboLutSet = false;
        epdResetCount++;
        finish();
        delay(20);
        doFull = true;
        continue;
      }

      finish();
      lastDrawDurationMs = millis() - tAttempt;
      Serial.printf("[UI] %s SW-SPI draw (%s, theme=%u) took %lu ms (disp=%lu ms)\n",
                    doFull ? "FULL" : "TURBO",
                    asset.symbol, cfg.uiTheme,
                    (unsigned long)lastDrawDurationMs, (unsigned long)dispMs);
      break;
    }
    return true;
  }

  // 深度强效双循环洗屏 (全黑 -> 全白 -> 全黑 -> 全白)，全程关升压软 SPI 零串扰!
  void deepWashPanel(uint8_t rotation) {
    begin(rotation);
    epdHardwareReset();
    epdReady = true;
    for (int cycle = 0; cycle < 2; ++cycle) {
      display.fillScreen(GxEPD_BLACK);
      il3820PushFrame(true, false);
      display.fillScreen(GxEPD_WHITE);
      il3820PushFrame(true, false);
    }
    finish();
  }

  void drawLowBatteryScreen(const AppConfig& cfg, float volts) {
    begin(cfg.rotation);
    display.fillScreen(GxEPD_WHITE);
    display.drawRoundRect(38, 28, 220, 72, 4, GxEPD_BLACK);
    drawZh(82, 46, ZH_LOW_BAT, GxEPD_BLACK);
    selectFont(u8g2_font_helvB10_tr, GxEPD_BLACK, GxEPD_WHITE);
    char buf[32];
    snprintf(buf, sizeof(buf), "Battery: %.2fV", volts);
    u8g2.setCursor(96, 78);
    u8g2.print(buf);
    il3820PushFrame(true, true);
    finish();
  }
};
