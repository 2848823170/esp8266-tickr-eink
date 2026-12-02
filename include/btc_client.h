#pragma once
#include <Arduino.h>
#include <LittleFS.h>
#include <ESP8266WiFi.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecureBearSSL.h>
#include <ArduinoJson.h>
#include <math.h>
#include <sys/time.h>
#include <type_traits>

static const int ASSET_COUNT = 4;

struct AssetInfo {
  const char* symbol;     // 显示主代码: BTC / ETH / NVDA / QQQ
  const char* quote;      // 副标题单位: USD
  const char* category;   // 顶部类别微标: CRYPTO / NASDAQ / US ETF
  const char* bnPair;     // Binance 交易对 (美股为 nullptr)
  const char* gtPair;     // Gate.io 交易对 (美股为 nullptr)
  bool        isStock;    // true = 美股/ETF
};

static const AssetInfo ASSETS[ASSET_COUNT] = {
  { "BTC",  "USD", "CRYPTO", "BTCUSDT", "BTC_USDT", false },
  { "ETH",  "USD", "CRYPTO", "ETHUSDT", "ETH_USDT", false },
  { "NVDA", "USD", "NASDAQ", nullptr,   nullptr,    true  },
  { "QQQ",  "USD", "US ETF", nullptr,   nullptr,    true  },
};

struct TimeframeInfo {
  const char* code;       // "15m", "1h", "4h", "1d"
  const char* badge;      // 顶部短标签: "15M", "1H", "4H", "1D"
  const char* tickrLabel; // Tickrmeter 风格底栏周期名
};

static const TimeframeInfo TIMEFRAMES[4] = {
  { "15m", "15M", "6 hour" },
  { "1h",  "1H",  "1 day"  },
  { "4h",  "4H",  "4 day"  },
  { "1d",  "1D",  "1 day"  },
};

struct CandleBar {
  uint32_t t;
  float    o;
  float    h;
  float    l;
  float    c;
};

struct MarketSnapshot {
  bool      valid        = false;
  uint8_t   timeframeIdx = 1;
  float     price        = 0.0f;
  float     refPrice     = 0.0f; // 昨收/区间基准价，供走势图画水平基准点划线
  float     changePct    = 0.0f;
  float     changeUsd    = 0.0f;
  float     high         = 0.0f;
  float     low          = 0.0f;
  uint8_t   candleCount  = 0;
  CandleBar candles[25];
  uint32_t  latestSec    = 0;
  uint32_t  fetchedMs    = 0;
  char      source[10]   = {0};
};

// 零栈清零 MarketSnapshot (绝不使用 snap = MarketSnapshot()，避免在 4KB 主栈上生成 548B 临时副本触发栈溢出!)
inline void clearMarketSnapshot(MarketSnapshot& s) {
  static_assert(std::is_trivially_copyable<MarketSnapshot>::value, "MarketSnapshot must be trivially copyable");
  memset(static_cast<void*>(&s), 0, sizeof(MarketSnapshot));
  s.timeframeIdx = 1;
}

// ==================== 静态 BSS 零堆缓冲区 (彻底杜绝 BearSSL+String 33KB OOM 崩溃!) ====================
// 墨水屏帧缓冲 (296x128/8 = 4736 B) 与 HTTP 接收缓冲共用同一块静态内存:
// 每次刷屏都会先整屏重画，联网拉取期间帧缓冲内容不再需要，复用可为 BearSSL 腾出 4.2KB 堆，避免 OOM 崩溃。
static const size_t FRAME_BUF_BYTES = 4736;
static uint8_t gSharedFrameBuf[FRAME_BUF_BYTES] __attribute__((aligned(4)));
static char (&gHttpBuf)[4200] = *reinterpret_cast<char(*)[4200]>(gSharedFrameBuf); // 存放 Gate.io(2.4KB) / 腾讯日线(3.4KB)

// BearSSL 握手约需 16.7KB 连续块 + 合计约 26KB 堆; 不够时直接放弃本次拉取，绝不因 OOM 崩溃重启
inline bool tlsHeapAvailable(const char* tag) {
  uint32_t freeHeap = ESP.getFreeHeap();
  uint32_t maxBlk   = ESP.getMaxFreeBlockSize();
  if (freeHeap < 26500 || maxBlk < 17200) {
    Serial.printf("[MKT] %s skipped: low heap (free=%u maxBlk=%u)\n", tag, freeHeap, maxBlk);
    return false;
  }
  return true;
}
static float gMinPts[420];     // 流式直解腾讯美股分时(9~12KB)，全程 0 字节堆分配!
static char  gUrlBuf[160];     // 复用单线程请求 URL 缓冲，减少 BearSSL 握手期间 4KB 主栈占用

// 突破 ESP8266 Core 3.1.2 的 BearSSL::WiFiClientSecure 包装类缺陷:
// 原版 setTimeout() 不会透传到内部 _ctx，导致握手超时永远死锁在 15000ms (0x3a98)!
class FastSecureClient : public BearSSL::WiFiClientSecure {
public:
  void setRealTimeout(unsigned long ms) {
    setTimeout(ms);
    if (_owned) _owned->setTimeout(ms);
  }
};

static BearSSL::Session gGateSession;
static BearSSL::Session gTencentSession;
static BearSSL::Session gBinanceSession;

// 49.7 天 millis() 溢出安全的截止时间比较
inline bool beforeDeadline(uint32_t deadlineMs) {
  return (int32_t)(millis() - deadlineMs) < 0;
}

inline bool isValidPrice(float v) {
  return isfinite(v) && v > 0.0f && v < 1e8f;
}

inline uint32_t fnv1a32(const void* data, size_t len, uint32_t seed = 2166136261UL) {
  const uint8_t* p = (const uint8_t*)data;
  uint32_t h = seed;
  for (size_t i = 0; i < len; ++i) {
    h ^= p[i];
    h *= 16777619UL;
  }
  return h;
}

// 零堆解析标准 HTTP Date 头 ("Tue, 01 Dec 2026 23:46:05 GMT") -> UTC Unix 秒
// 顺手利用行情接口自带的 HTTP Date 头同步系统时钟，每次深睡醒来省去 0.5~2.2 秒 NTP 等待耗电!
inline uint32_t parseHttpDateToEpoch(const char* s) {
  if (!s || strlen(s) < 25) return 0;
  const char* comma = strchr(s, ',');
  const char* p = comma ? (comma + 1) : s;
  while (*p == ' ') p++;
  int d = atoi(p);
  while (*p && *p != ' ') p++;
  while (*p == ' ') p++;
  if (strlen(p) < 17) return 0;
  static const char* MONS[12] = {"Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"};
  int m = 0;
  for (int i = 0; i < 12; ++i) {
    if (strncmp(p, MONS[i], 3) == 0) { m = i + 1; break; }
  }
  if (m == 0) return 0;
  p += 3;
  while (*p == ' ') p++;
  int y = atoi(p);
  while (*p && *p != ' ') p++;
  while (*p == ' ') p++;
  int hh = atoi(p);
  const char* c1 = strchr(p, ':');
  if (!c1) return 0;
  int mm = atoi(c1 + 1);
  const char* c2 = strchr(c1 + 1, ':');
  if (!c2) return 0;
  int ss = atoi(c2 + 1);
  if (y < 2024 || y > 2099 || d < 1 || d > 31 || hh < 0 || hh > 23 || mm < 0 || mm > 59 || ss < 0 || ss > 60) {
    return 0;
  }
  // Howard Hinnant 纯整数 UTC 民历转 Epoch 天数算法 (零时区依赖)
  int yAdj = y - (m <= 2 ? 1 : 0);
  int era  = (yAdj >= 0 ? yAdj : yAdj - 399) / 400;
  int yoe  = yAdj - era * 400;
  int doy  = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  int doe  = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  int64_t days = (int64_t)era * 146097LL + (int64_t)doe - 719468LL;
  int64_t sec  = days * 86400LL + hh * 3600LL + mm * 60LL + ss;
  return (sec > 1700000000LL) ? (uint32_t)sec : 0;
}

inline void trySyncClockFromHttp(HTTPClient& http) {
  if (!http.hasHeader("Date")) return;
  String dh = http.header("Date");
  uint32_t ep = parseHttpDateToEpoch(dh.c_str());
  if (ep > 1700000000) {
    time_t cur = time(nullptr);
    if (cur < 1700000000 || llabs((long long)ep - (long long)cur) >= 2) {
      struct timeval tv = { (time_t)ep, 0 };
      settimeofday(&tv, nullptr);
    }
  }
}

// 带硬超时 + 溢出安全 + 自动喂狗的流读取辅助，绝不会在半断开 TCP 连接上卡死
inline int streamReadByte(WiFiClient& st, uint32_t deadlineMs) {
  while (beforeDeadline(deadlineMs)) {
    int avail = st.available();
    if (avail > 0) return st.read();
    if (!st.connected()) return -1;
    ESP.wdtFeed();
    delay(1);
  }
  return -1;
}

inline bool streamSkipUntil(WiFiClient& st, const char* needle, uint32_t deadlineMs) {
  size_t len = strlen(needle);
  if (len == 0) return true;
  size_t matched = 0;
  while (beforeDeadline(deadlineMs)) {
    int ch = streamReadByte(st, deadlineMs);
    if (ch < 0) return false;
    if ((char)ch == needle[matched]) {
      matched++;
      if (matched == len) return true;
    } else {
      matched = ((char)ch == needle[0]) ? 1 : 0;
    }
  }
  return false;
}

inline bool streamReadQuotedToken(WiFiClient& st, char* out, size_t outSize, uint32_t deadlineMs, bool& hitArrayEnd) {
  hitArrayEnd = false;
  while (beforeDeadline(deadlineMs)) {
    int ch = streamReadByte(st, deadlineMs);
    if (ch < 0) return false;
    if (ch == ']') { hitArrayEnd = true; return false; }
    if (ch == '"') break;
  }
  size_t pos = 0;
  while (beforeDeadline(deadlineMs)) {
    int ch = streamReadByte(st, deadlineMs);
    if (ch < 0) return false;
    if (ch == '"') {
      out[pos] = '\0';
      return true;
    }
    if (pos + 1 < outSize) out[pos++] = (char)ch;
  }
  return false;
}

inline size_t readStreamIntoBuf(WiFiClient& st, char* buf, size_t maxLen, uint32_t timeoutMs) {
  size_t total = 0;
  uint32_t deadline = millis() + timeoutMs;
  while (beforeDeadline(deadline) && total + 1 < maxLen) {
    int avail = st.available();
    if (avail > 0) {
      size_t toRead = (size_t)avail;
      if (toRead > (maxLen - 1 - total)) toRead = maxLen - 1 - total;
      int n = st.readBytes(buf + total, toRead);
      if (n > 0) total += (size_t)n;
      ESP.wdtFeed();
    } else if (!st.connected()) {
      break;
    } else {
      ESP.wdtFeed();
      delay(1);
    }
  }
  buf[total] = '\0';
  return total;
}

// 零堆 HTTPS GET -> 写入静态 gHttpBuf 后立即销毁 BearSSL (瞬间释放 22.5KB 堆!)
inline __attribute__((noinline)) bool httpsGetToStaticBuf(const char* url, size_t& outLen, int& outCode, BearSSL::Session* sess = nullptr) {
  outLen = 0;
  outCode = -1;
  ESP.wdtFeed();
  if (WiFi.status() != WL_CONNECTED) return false;
  if (!tlsHeapAvailable("HTTPS")) return false;
  std::unique_ptr<FastSecureClient> client(new FastSecureClient);
  client->setInsecure();
  if (sess) client->setSession(sess);
  client->setBufferSizes(16384, 512);
  client->setRealTimeout(3200);

  HTTPClient https;
  https.useHTTP10(true); // 禁用 chunked 编码，让流字节 100% 纯净直读!
  https.setTimeout(3200);
  https.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  static const char* DATE_HDRS[] = {"Date"};
  https.collectHeaders(DATE_HDRS, 1);
  if (!https.begin(*client, url)) {
    outCode = -1;
    return false;
  }
  https.addHeader("User-Agent", "Mozilla/5.0 (ESP8266-Ticker)");
  outCode = https.GET();
  ESP.wdtFeed();
  if (outCode == HTTP_CODE_OK) {
    trySyncClockFromHttp(https);
    outLen = readStreamIntoBuf(https.getStream(), gHttpBuf, sizeof(gHttpBuf), 3200);
  }
  https.end();
  client.reset(); // 立刻回收 BearSSL 全部 22.5KB RAM!
  ESP.wdtFeed();
  return (outCode == HTTP_CODE_OK && outLen > 16);
}

// 零堆明文 HTTP GET -> 写入静态 gHttpBuf (完全不经过 BearSSL，仅占 <1KB RAM!)
inline __attribute__((noinline)) bool httpGetToStaticBuf(const char* url, size_t& outLen, int& outCode) {
  outLen = 0;
  outCode = -1;
  ESP.wdtFeed();
  if (WiFi.status() != WL_CONNECTED) return false;
  WiFiClient client;
  client.setTimeout(3200);
  HTTPClient http;
  http.useHTTP10(true);
  http.setTimeout(3200);
  static const char* DATE_HDRS[] = {"Date"};
  http.collectHeaders(DATE_HDRS, 1);
  if (!http.begin(client, url)) {
    outCode = -1;
    return false;
  }
  http.addHeader("User-Agent", "Mozilla/5.0");
  outCode = http.GET();
  ESP.wdtFeed();
  if (outCode == HTTP_CODE_OK) {
    trySyncClockFromHttp(http);
    outLen = readStreamIntoBuf(http.getStream(), gHttpBuf, sizeof(gHttpBuf), 3200);
  }
  http.end();
  ESP.wdtFeed();
  return (outCode == HTTP_CODE_OK && outLen > 16);
}

inline bool sanitizeSnapshot(MarketSnapshot& snap) {
  if (!snap.valid || snap.candleCount < 2 || snap.candleCount > 25) {
    snap.valid = false;
    return false;
  }
  snap.timeframeIdx %= 4;
  snap.source[sizeof(snap.source) - 1] = '\0';
  if (!isValidPrice(snap.price) || !isValidPrice(snap.high) || !isValidPrice(snap.low) ||
      !isfinite(snap.changePct) || !isfinite(snap.changeUsd)) {
    snap.valid = false;
    return false;
  }
  for (int i = 0; i < snap.candleCount; ++i) {
    if (!isValidPrice(snap.candles[i].c) || !isValidPrice(snap.candles[i].h) ||
        !isValidPrice(snap.candles[i].l) || !isValidPrice(snap.candles[i].o)) {
      snap.valid = false;
      return false;
    }
  }
  return true;
}

inline void computeSnapshotStats(MarketSnapshot& snap, float explicitPrevClose = 0.0f) {
  if (snap.candleCount < 2 || snap.candleCount > 25) { snap.valid = false; return; }
  const CandleBar& last = snap.candles[snap.candleCount - 1];
  if (!isValidPrice(snap.price)) snap.price = last.c;
  if (!isValidPrice(snap.price)) { snap.valid = false; return; }
  snap.latestSec = last.t;

  int startIdx = (snap.candleCount > 24) ? (snap.candleCount - 24) : 0;
  float ref = 0.0f;
  if (isValidPrice(explicitPrevClose)) {
    ref = explicitPrevClose;
  } else if (snap.timeframeIdx == 3 && snap.candleCount >= 2) {
    ref = snap.candles[snap.candleCount - 2].c;
  } else {
    ref = (snap.candleCount > 24) ? snap.candles[0].c : snap.candles[0].o;
  }

  snap.refPrice = isValidPrice(ref) ? ref : snap.price;
  if (snap.refPrice > 0.0f) {
    snap.changeUsd = snap.price - snap.refPrice;
    snap.changePct = (snap.changeUsd / snap.refPrice) * 100.0f;
  } else {
    snap.changeUsd = 0.0f;
    snap.changePct = 0.0f;
  }

  float hi = snap.candles[startIdx].h;
  float lo = snap.candles[startIdx].l;
  for (int i = startIdx; i < snap.candleCount; ++i) {
    if (snap.candles[i].h > hi) hi = snap.candles[i].h;
    if (snap.candles[i].l < lo) lo = snap.candles[i].l;
  }
  if (snap.price > hi) hi = snap.price;
  if (snap.price < lo) lo = snap.price;
  snap.high      = hi;
  snap.low       = lo;
  snap.fetchedMs = millis();
  snap.valid     = true;
  sanitizeSnapshot(snap);
}

// ==================== 加密货币行情 (BTC / ETH) ====================
inline __attribute__((noinline)) bool parseCryptoBinanceJson(size_t len, uint8_t tfIdx, MarketSnapshot& snap) {
  JsonDocument doc;
  if (deserializeJson(doc, gHttpBuf, len) || !doc.is<JsonArray>()) return false;

  JsonArray arr = doc.as<JsonArray>();
  int n = 0;
  for (JsonVariant v : arr) {
    if (n >= 25) break;
    JsonArray r = v.as<JsonArray>();
    if (r.size() < 5) continue;
    snap.candles[n].t = (uint32_t)(r[0].as<uint64_t>() / 1000ULL);
    snap.candles[n].o = atof(r[1].as<const char*>());
    snap.candles[n].h = atof(r[2].as<const char*>());
    snap.candles[n].l = atof(r[3].as<const char*>());
    snap.candles[n].c = atof(r[4].as<const char*>());
    if (snap.candles[n].c > 0.0f) n++;
  }
  if (n < 4) return false;
  snap.candleCount  = n;
  snap.timeframeIdx = tfIdx;
  snap.price        = snap.candles[n - 1].c;
  strlcpy(snap.source, "BN", sizeof(snap.source));
  computeSnapshotStats(snap);
  return snap.valid;
}

inline __attribute__((noinline)) bool fetchCryptoBinance(const AssetInfo& asset, uint8_t tfIdx, MarketSnapshot& snap) {
  snprintf(gUrlBuf, sizeof(gUrlBuf),
           "https://data-api.binance.vision/api/v3/klines?symbol=%s&interval=%s&limit=25",
           asset.bnPair, TIMEFRAMES[tfIdx].code);
  size_t len = 0;
  int code = 0;
  if (!httpsGetToStaticBuf(gUrlBuf, len, code, &gBinanceSession)) return false;
  return parseCryptoBinanceJson(len, tfIdx, snap);
}

inline __attribute__((noinline)) bool parseCryptoGateJson(size_t len, uint8_t tfIdx, MarketSnapshot& snap) {
  JsonDocument doc;
  if (deserializeJson(doc, gHttpBuf, len) || !doc.is<JsonArray>()) return false;

  JsonArray arr = doc.as<JsonArray>();
  int n = 0;
  for (JsonVariant v : arr) {
    if (n >= 25) break;
    JsonArray r = v.as<JsonArray>();
    if (r.size() < 6) continue;
    snap.candles[n].t = (uint32_t)strtoul(r[0].as<const char*>(), nullptr, 10);
    snap.candles[n].c = atof(r[2].as<const char*>());
    snap.candles[n].h = atof(r[3].as<const char*>());
    snap.candles[n].l = atof(r[4].as<const char*>());
    snap.candles[n].o = atof(r[5].as<const char*>());
    if (snap.candles[n].c > 0.0f) n++;
  }
  if (n < 4) return false;
  snap.candleCount  = n;
  snap.timeframeIdx = tfIdx;
  snap.price        = snap.candles[n - 1].c;
  strlcpy(snap.source, "GT", sizeof(snap.source));
  computeSnapshotStats(snap);
  return snap.valid;
}

inline __attribute__((noinline)) bool fetchCryptoGate(const AssetInfo& asset, uint8_t tfIdx, MarketSnapshot& snap) {
  snprintf(gUrlBuf, sizeof(gUrlBuf),
           "https://api.gateio.ws/api/v4/spot/candlesticks?currency_pair=%s&interval=%s&limit=25",
           asset.gtPair, TIMEFRAMES[tfIdx].code);
  size_t len = 0;
  int code = 0;
  if (!httpsGetToStaticBuf(gUrlBuf, len, code, &gGateSession)) return false;
  return parseCryptoGateJson(len, tfIdx, snap);
}

// ==================== 美股/ETF 行情 (NVDA / QQQ) ====================
// 零堆流式直解腾讯美股分时 JSON (9~12KB)，全程 0 字节 String/JsonDocument 堆分配!
inline __attribute__((noinline)) bool parseTencentIntradayStream(WiFiClient& st, const char* symKey, uint8_t tfIdx, MarketSnapshot& snap) {
  uint32_t deadline = millis() + 3500UL;
  if (!streamSkipUntil(st, "\"data\":[", deadline)) return false;

  int totalPts = 0;
  char tok[40];
  while (beforeDeadline(deadline)) {
    bool arrEnd = false;
    if (!streamReadQuotedToken(st, tok, sizeof(tok), deadline, arrEnd)) {
      if (arrEnd) break;
      return false;
    }
    const char* sp = strchr(tok, ' ');
    if (sp) {
      float p = atof(sp + 1);
      if (p > 0.0f && totalPts < 420) {
        gMinPts[totalPts++] = p;
      }
    }
  }
  if (totalPts < 6) return false;

  float livePrice = 0.0f;
  float prevClose = 0.0f;
  char qtKey[32];
  snprintf(qtKey, sizeof(qtKey), "\"%s\":[", symKey);
  if (streamSkipUntil(st, "\"qt\":{", deadline) && streamSkipUntil(st, qtKey, deadline)) {
    for (int idx = 0; idx < 5; ++idx) {
      bool arrEnd = false;
      if (!streamReadQuotedToken(st, tok, sizeof(tok), deadline, arrEnd)) break;
      if (idx == 3) livePrice = atof(tok);
      else if (idx == 4) prevClose = atof(tok);
    }
  }

  int targetBars = (totalPts >= 24) ? 24 : totalPts;
  int outCnt = 0;
  for (int b = 0; b < targetBars; ++b) {
    int i0 = (b * totalPts) / targetBars;
    int i1 = ((b + 1) * totalPts) / targetBars;
    if (i1 <= i0) i1 = i0 + 1;
    float o = gMinPts[i0], h = gMinPts[i0], l = gMinPts[i0], c = gMinPts[i0];
    for (int i = i0; i < i1 && i < totalPts; ++i) {
      float p = gMinPts[i];
      if (p > h) h = p;
      if (p < l) l = p;
      c = p;
    }
    snap.candles[outCnt++] = { 0, o, h, l, c };
  }
  if (outCnt < 4) return false;

  snap.candleCount  = outCnt;
  snap.timeframeIdx = tfIdx;
  snap.price        = (livePrice > 0.0f) ? livePrice : snap.candles[outCnt - 1].c;
  snap.candles[outCnt - 1].c = snap.price;
  strlcpy(snap.source, "TX", sizeof(snap.source));
  computeSnapshotStats(snap, prevClose);
  return snap.valid;
}

inline __attribute__((noinline)) bool fetchStockTencentIntradayHttp(const char* symKey, uint8_t tfIdx, MarketSnapshot& snap) {
  static const char* DATE_HDRS[] = {"Date"};
  snprintf(gUrlBuf, sizeof(gUrlBuf),
           "http://proxy.finance.qq.com/ifzqgtimg/appstock/app/usMinute/query?code=%s", symKey);
  WiFiClient client;
  client.setTimeout(3200);
  HTTPClient http;
  http.useHTTP10(true);
  http.setTimeout(3200);
  http.collectHeaders(DATE_HDRS, 1);
  if (!http.begin(client, gUrlBuf)) return false;
  http.addHeader("User-Agent", "Mozilla/5.0");
  int code = http.GET();
  ESP.wdtFeed();
  bool ok = false;
  if (code == HTTP_CODE_OK) {
    trySyncClockFromHttp(http);
    ok = parseTencentIntradayStream(http.getStream(), symKey, tfIdx, snap);
  }
  http.end();
  return ok;
}

inline __attribute__((noinline)) bool fetchStockTencentIntradayHttps(const char* symKey, uint8_t tfIdx, MarketSnapshot& snap) {
  if (WiFi.status() != WL_CONNECTED) return false;
  if (!tlsHeapAvailable("TX-HTTPS")) return false;
  static const char* DATE_HDRS[] = {"Date"};
  snprintf(gUrlBuf, sizeof(gUrlBuf),
           "https://web.ifzq.gtimg.cn/appstock/app/usMinute/query?code=%s", symKey);
  std::unique_ptr<FastSecureClient> sClient(new FastSecureClient);
  sClient->setInsecure();
  sClient->setSession(&gTencentSession);
  sClient->setBufferSizes(16384, 512);
  sClient->setRealTimeout(3200);
  HTTPClient https;
  https.useHTTP10(true);
  https.setTimeout(3200);
  https.collectHeaders(DATE_HDRS, 1);
  if (!https.begin(*sClient, gUrlBuf)) return false;
  https.addHeader("User-Agent", "Mozilla/5.0");
  int code = https.GET();
  ESP.wdtFeed();
  bool ok = false;
  if (code == HTTP_CODE_OK) {
    trySyncClockFromHttp(https);
    ok = parseTencentIntradayStream(https.getStream(), symKey, tfIdx, snap);
  }
  https.end();
  sClient.reset();
  return ok;
}

inline __attribute__((noinline)) bool fetchStockTencentIntraday(const AssetInfo& asset, uint8_t tfIdx, MarketSnapshot& snap) {
  if (WiFi.status() != WL_CONNECTED) return false;
  char symKey[20];
  snprintf(symKey, sizeof(symKey), "us%s.OQ", asset.symbol);
  // 优先走腾讯明文 HTTP 接口 (0 BearSSL 内存开销、无 TLS 握手延迟与栈占用!)
  if (fetchStockTencentIntradayHttp(symKey, tfIdx, snap)) return true;
  return fetchStockTencentIntradayHttps(symKey, tfIdx, snap);
}

// 将 "YYYY-MM-DD" 解析为 UTC 中午时间戳，供美股日线 X 轴精准显示月/日刻度
inline uint32_t parseIsoDateToEpoch(const char* dateStr) {
  if (!dateStr || strlen(dateStr) < 10) return 0;
  int y = atoi(dateStr);
  int m = atoi(dateStr + 5);
  int d = atoi(dateStr + 8);
  if (y < 2020 || m < 1 || m > 12 || d < 1 || d > 31) return 0;
  struct tm t = {};
  t.tm_year = y - 1900;
  t.tm_mon  = m - 1;
  t.tm_mday = d;
  t.tm_hour = 12;
  time_t ts = mktime(&t);
  return (ts > 1700000000) ? (uint32_t)ts : 0;
}

// 零堆流式直解腾讯美股日线 JSON (同时兼容 "day":[ 与 "qfqday":[，完全不占用 ArduinoJson 堆或 gHttpBuf 上限!)
inline __attribute__((noinline)) bool parseTencentDailyStream(WiFiClient& st, const char* symKey, uint8_t tfIdx, MarketSnapshot& snap) {
  uint32_t deadline = millis() + 3500UL;
  // "day":[ 同时匹配 "day":[ 和 "qfqday":[
  if (!streamSkipUntil(st, "day\":[", deadline)) return false;

  int n = 0;
  char tok[32];
  while (beforeDeadline(deadline)) {
    int ch = streamReadByte(st, deadline);
    if (ch < 0) return false;
    if (ch == ']') break; // 外层日线数组结束
    if (ch != '[') continue;

    CandleBar bar = {};
    int gotFields = 0;
    bool hitBarEnd = false;
    for (int f = 0; f < 5; ++f) {
      if (!streamReadQuotedToken(st, tok, sizeof(tok), deadline, hitBarEnd)) break;
      if (f == 0)      bar.t = parseIsoDateToEpoch(tok);
      else if (f == 1) bar.o = atof(tok);
      else if (f == 2) bar.c = atof(tok);
      else if (f == 3) bar.h = atof(tok);
      else if (f == 4) bar.l = atof(tok);
      gotFields++;
    }
    // 跳过该根 K 线剩余字段 (成交量 / 可选分红对象) 直到当前 ']' 闭合
    if (!hitBarEnd) {
      int braceDepth = 0;
      while (beforeDeadline(deadline)) {
        int c2 = streamReadByte(st, deadline);
        if (c2 < 0) return false;
        if (c2 == '{') braceDepth++;
        else if (c2 == '}' && braceDepth > 0) braceDepth--;
        else if (c2 == ']' && braceDepth == 0) break;
      }
    }
    if (gotFields >= 5 && bar.c > 0.0f) {
      if (n < 25) {
        snap.candles[n++] = bar;
      } else {
        memmove(&snap.candles[0], &snap.candles[1], sizeof(CandleBar) * 24);
        snap.candles[24] = bar;
      }
    }
  }
  if (n < 3) return false;

  float livePrice = 0.0f;
  float prevClose = 0.0f;
  char qtKey[32];
  snprintf(qtKey, sizeof(qtKey), "\"%s\":[", symKey);
  if (streamSkipUntil(st, "\"qt\":{", deadline) && streamSkipUntil(st, qtKey, deadline)) {
    for (int idx = 0; idx < 5; ++idx) {
      bool arrEnd = false;
      if (!streamReadQuotedToken(st, tok, sizeof(tok), deadline, arrEnd)) break;
      if (idx == 3) livePrice = atof(tok);
      else if (idx == 4) prevClose = atof(tok);
    }
  }

  snap.candleCount  = n;
  snap.timeframeIdx = tfIdx;
  snap.price        = (livePrice > 0.0f) ? livePrice : snap.candles[n - 1].c;
  snap.candles[n - 1].c = snap.price;
  strlcpy(snap.source, "TX", sizeof(snap.source));
  float ref = (prevClose > 0.0f) ? prevClose : ((n >= 2) ? snap.candles[n - 2].c : snap.candles[0].o);
  computeSnapshotStats(snap, ref);
  return snap.valid;
}

inline __attribute__((noinline)) bool fetchStockTencentDailyHttp(const char* symKey, uint8_t tfIdx, MarketSnapshot& snap) {
  static const char* DATE_HDRS[] = {"Date"};
  snprintf(gUrlBuf, sizeof(gUrlBuf),
           "http://proxy.finance.qq.com/ifzqgtimg/appstock/app/fqkline/get?param=%s,day,,,25,qfq", symKey);
  WiFiClient client;
  client.setTimeout(3200);
  HTTPClient http;
  http.useHTTP10(true);
  http.setTimeout(3200);
  http.collectHeaders(DATE_HDRS, 1);
  if (!http.begin(client, gUrlBuf)) return false;
  http.addHeader("User-Agent", "Mozilla/5.0");
  int code = http.GET();
  ESP.wdtFeed();
  bool ok = false;
  if (code == HTTP_CODE_OK) {
    trySyncClockFromHttp(http);
    ok = parseTencentDailyStream(http.getStream(), symKey, tfIdx, snap);
  }
  http.end();
  return ok;
}

inline __attribute__((noinline)) bool fetchStockTencentDailyHttps(const char* symKey, uint8_t tfIdx, MarketSnapshot& snap) {
  if (WiFi.status() != WL_CONNECTED) return false;
  if (!tlsHeapAvailable("TX-DAY-HTTPS")) return false;
  static const char* DATE_HDRS[] = {"Date"};
  snprintf(gUrlBuf, sizeof(gUrlBuf),
           "https://web.ifzq.gtimg.cn/appstock/app/fqkline/get?param=%s,day,,,25,qfq", symKey);
  std::unique_ptr<FastSecureClient> sClient(new FastSecureClient);
  sClient->setInsecure();
  sClient->setSession(&gTencentSession);
  sClient->setBufferSizes(16384, 512);
  sClient->setRealTimeout(3200);
  HTTPClient https;
  https.useHTTP10(true);
  https.setTimeout(3200);
  https.collectHeaders(DATE_HDRS, 1);
  if (!https.begin(*sClient, gUrlBuf)) return false;
  https.addHeader("User-Agent", "Mozilla/5.0");
  int code = https.GET();
  ESP.wdtFeed();
  bool ok = false;
  if (code == HTTP_CODE_OK) {
    trySyncClockFromHttp(https);
    ok = parseTencentDailyStream(https.getStream(), symKey, tfIdx, snap);
  }
  https.end();
  sClient.reset();
  return ok;
}

inline __attribute__((noinline)) bool fetchStockTencentDaily(const AssetInfo& asset, uint8_t tfIdx, MarketSnapshot& snap) {
  if (WiFi.status() != WL_CONNECTED) return false;
  char symKey[20];
  snprintf(symKey, sizeof(symKey), "us%s.OQ", asset.symbol);
  // 优先走腾讯明文 HTTP 接口 + 零堆流式直解 (0 BearSSL 内存开销!)
  if (fetchStockTencentDailyHttp(symKey, tfIdx, snap)) return true;
  return fetchStockTencentDailyHttps(symKey, tfIdx, snap);
}

static uint32_t gBinanceSkipUntilMs = 0;

inline __attribute__((noinline)) bool fetchAssetMarket(uint8_t assetIdx, uint8_t tfIdx, MarketSnapshot& snap) {
  if (assetIdx >= ASSET_COUNT) assetIdx = 0;
  if (tfIdx >= 4) tfIdx = 1;
  clearMarketSnapshot(snap);
  if (WiFi.status() != WL_CONNECTED) return false;
  const AssetInfo& info = ASSETS[assetIdx];

  Serial.printf("[MKT] Fetching %s (%s) heap=%u maxBlk=%u stk=%u...\n",
                info.symbol, TIMEFRAMES[tfIdx].code,
                ESP.getFreeHeap(), ESP.getMaxFreeBlockSize(), ESP.getFreeContStack());

  bool ok = false;
  if (!info.isStock) {
    ok = fetchCryptoGate(info, tfIdx, snap);
    bool bnAllowed = (gBinanceSkipUntilMs == 0) || !beforeDeadline(gBinanceSkipUntilMs);
    if (!ok && bnAllowed && WiFi.status() == WL_CONNECTED) {
      ok = fetchCryptoBinance(info, tfIdx, snap);
      if (!ok) {
        gBinanceSkipUntilMs = millis() + 300000UL;
      } else {
        gBinanceSkipUntilMs = 0;
      }
    }
  } else {
    if (tfIdx <= 1) {
      ok = fetchStockTencentIntraday(info, tfIdx, snap);
      if (!ok && WiFi.status() == WL_CONNECTED) ok = fetchStockTencentDaily(info, tfIdx, snap);
    } else {
      ok = fetchStockTencentDaily(info, tfIdx, snap);
    }
  }

  if (ok) {
    Serial.printf("[MKT] %s OK (%s): $%.2f (%+.2f%%) bars=%u heap=%u\n",
                  info.symbol, snap.source, snap.price, snap.changePct, snap.candleCount, ESP.getFreeHeap());
  } else {
    Serial.printf("[MKT] %s FAILED heap=%u\n", info.symbol, ESP.getFreeHeap());
  }
  return ok;
}

// ==================== LittleFS 4品种按周期原子缓存 (/mkt_tf0..3.bin) ====================
// 每个周期 (15m/1h/4h/1d) 独立保存 4 品种快照 (~2.2KB/周期)，写入走 .tmp + rename 原子替换防断电损毁!
static const uint32_t CACHE_MAGIC = 0x544B4337; // "TKC7" (4品种版)

struct MarketCacheHeader {
  uint32_t magic;
  uint32_t savedEpoch;
  uint8_t  timeframeIdx;
  uint8_t  count;
  uint16_t reserved;
};

inline void formatTimeframeCachePath(uint8_t tfIdx, char* out, size_t outSize) {
  snprintf(out, outSize, "/mkt_tf%u.bin", (unsigned)(tfIdx % 4));
}

inline __attribute__((noinline)) bool saveMarketCache(const MarketSnapshot cache[ASSET_COUNT], uint8_t tfIdx, uint32_t savedEpoch) {
  char path[20];
  formatTimeframeCachePath(tfIdx, path, sizeof(path));
  static const char* TMP_PATH = "/mkt_tmp.bin";
  File f = LittleFS.open(TMP_PATH, "w");
  if (!f) return false;
  MarketCacheHeader hdr = { CACHE_MAGIC, savedEpoch, (uint8_t)(tfIdx % 4), (uint8_t)ASSET_COUNT, 0 };
  bool ok = (f.write((const uint8_t*)&hdr, sizeof(hdr)) == sizeof(hdr));
  if (ok) {
    size_t sz = sizeof(MarketSnapshot) * ASSET_COUNT;
    ok = (f.write((const uint8_t*)cache, sz) == sz);
  }
  f.close();
  if (!ok) {
    LittleFS.remove(TMP_PATH);
    return false;
  }
  if (!LittleFS.rename(TMP_PATH, path)) {
    LittleFS.remove(TMP_PATH);
    return false;
  }
  return true;
}

inline __attribute__((noinline)) bool loadMarketCacheFromFile(const char* path, MarketSnapshot cache[ASSET_COUNT], uint32_t& outSavedEpoch) {
  if (!LittleFS.exists(path)) return false;
  File f = LittleFS.open(path, "r");
  if (!f) return false;
  MarketCacheHeader hdr = {};
  if (f.read((uint8_t*)&hdr, sizeof(hdr)) != sizeof(hdr) ||
      hdr.magic != CACHE_MAGIC || hdr.count != ASSET_COUNT) {
    f.close();
    return false;
  }
  size_t sz = sizeof(MarketSnapshot) * ASSET_COUNT;
  bool ok = ((size_t)f.read((uint8_t*)cache, sz) == sz);
  f.close();
  if (!ok) return false;
  outSavedEpoch = hdr.savedEpoch;
  bool anyValid = false;
  for (int i = 0; i < ASSET_COUNT; ++i) {
    if (sanitizeSnapshot(cache[i])) {
      cache[i].fetchedMs = millis();
      anyValid = true;
    } else {
      clearMarketSnapshot(cache[i]);
    }
  }
  return anyValid;
}

// 单品种增量写入该周期缓存 (借用静态 gSharedFrameBuf，0 字节额外 RAM，不覆盖该周期下其他已缓存品种!)
inline __attribute__((noinline)) bool saveSingleAssetCache(uint8_t assetIdx, const MarketSnapshot& snap, uint8_t tfIdx, uint32_t savedEpoch) {
  static_assert(sizeof(MarketSnapshot) * ASSET_COUNT <= FRAME_BUF_BYTES, "Shared buffer too small for cache merge");
  if (assetIdx >= ASSET_COUNT) return false;
  MarketSnapshot* tmp = reinterpret_cast<MarketSnapshot*>(gSharedFrameBuf);
  for (int i = 0; i < ASSET_COUNT; ++i) clearMarketSnapshot(tmp[i]);
  char path[20];
  formatTimeframeCachePath(tfIdx, path, sizeof(path));
  uint32_t oldEp = 0;
  loadMarketCacheFromFile(path, tmp, oldEp);
  tmp[assetIdx] = snap;
  return saveMarketCache(tmp, tfIdx, (savedEpoch > 1700000000) ? savedEpoch : oldEp);
}

// 仅合并该周期缓存中确实属于 tfIdx 的有效品种，不丢失其他品种现有缓存
inline __attribute__((noinline)) bool mergeTimeframeCacheIfPresent(MarketSnapshot cache[ASSET_COUNT], uint8_t tfIdx, uint32_t& outSavedEpoch) {
  static_assert(sizeof(MarketSnapshot) * ASSET_COUNT <= FRAME_BUF_BYTES, "Shared buffer too small for cache merge");
  MarketSnapshot* tmp = reinterpret_cast<MarketSnapshot*>(gSharedFrameBuf);
  for (int i = 0; i < ASSET_COUNT; ++i) clearMarketSnapshot(tmp[i]);
  char path[20];
  formatTimeframeCachePath(tfIdx, path, sizeof(path));
  uint32_t ep = 0;
  if (!loadMarketCacheFromFile(path, tmp, ep)) return false;
  bool any = false;
  for (int i = 0; i < ASSET_COUNT; ++i) {
    if (tmp[i].valid && tmp[i].timeframeIdx == (tfIdx % 4)) {
      cache[i] = tmp[i];
      any = true;
    }
  }
  if (any && ep > 1700000000) outSavedEpoch = ep;
  return any;
}

inline __attribute__((noinline)) bool loadMarketCache(MarketSnapshot cache[ASSET_COUNT], uint8_t expectedTfIdx, uint32_t& outSavedEpoch) {
  outSavedEpoch = 0;
  char path[20];
  formatTimeframeCachePath(expectedTfIdx, path, sizeof(path));
  if (loadMarketCacheFromFile(path, cache, outSavedEpoch)) return true;
  for (uint8_t tf = 0; tf < 4; ++tf) {
    if (tf == (expectedTfIdx % 4)) continue;
    formatTimeframeCachePath(tf, path, sizeof(path));
    if (loadMarketCacheFromFile(path, cache, outSavedEpoch)) return true;
  }
  return false;
}

// ==================== Wi-Fi 极速秒连缓存 (BSSID + 信道 + IP，深睡/重启均生效!) ====================
// 跳过 13 信道全扫描与 DHCP 协商，将 Wi-Fi 联网耗电时间从 ~4.5s 骤降至 ~0.6s!
struct WifiFastCache {
  uint32_t magic;
  uint32_t credHash;  // SSID + password 的 FNV-1a 哈希，改凭证自动失效
  uint32_t ip;
  uint32_t gw;
  uint32_t mask;
  uint32_t dns1;
  uint32_t dns2;
  uint8_t  bssid[6];
  uint8_t  channel;
  uint8_t  reserved;
  uint32_t checksum;
};
static const uint32_t WIFI_FAST_MAGIC  = 0x57464331UL; // "WFC1"
static const uint32_t RTC_WIFI_OFFSET  = 72;           // 占用 RTC 槽 72..81 (40 字节)
static const char*    WIFI_FAST_FILE   = "/wifi_fast.bin";
static const char*    WIFI_FAST_TMP    = "/wifi_fast.tmp";

inline uint32_t calcWifiCredHash(const char* ssid, const char* pwd) {
  uint32_t h = fnv1a32(ssid, strlen(ssid));
  h = fnv1a32(":", 1, h);
  return fnv1a32(pwd, strlen(pwd), h);
}

inline uint32_t calcWifiFastChecksum(const WifiFastCache& c) {
  return fnv1a32(&c, sizeof(WifiFastCache) - sizeof(uint32_t));
}

inline bool isWifiFastValid(const WifiFastCache& c, uint32_t expectedCredHash) {
  return c.magic == WIFI_FAST_MAGIC &&
         c.credHash == expectedCredHash &&
         c.channel >= 1 && c.channel <= 14 &&
         c.ip != 0 && c.gw != 0 &&
         c.checksum == calcWifiFastChecksum(c);
}

inline __attribute__((noinline)) bool loadWifiFastCache(const char* ssid, const char* pwd, WifiFastCache& out) {
  uint32_t chash = calcWifiCredHash(ssid, pwd);
  // 1. 优先读 RTC 内存 (零 Flash IO，深睡醒来微秒级直达)
  WifiFastCache r = {};
  ESP.rtcUserMemoryRead(RTC_WIFI_OFFSET, (uint32_t*)&r, sizeof(r));
  if (isWifiFastValid(r, chash)) {
    out = r;
    return true;
  }
  // 2. 兜底读 LittleFS (按 RST 或换电池后依然支持 0.6s 极速秒连!)
  if (!LittleFS.exists(WIFI_FAST_FILE)) return false;
  File f = LittleFS.open(WIFI_FAST_FILE, "r");
  if (!f) return false;
  bool ok = (f.read((uint8_t*)&r, sizeof(r)) == sizeof(r));
  f.close();
  if (ok && isWifiFastValid(r, chash)) {
    out = r;
    ESP.rtcUserMemoryWrite(RTC_WIFI_OFFSET, (uint32_t*)&r, sizeof(r));
    return true;
  }
  return false;
}

inline __attribute__((noinline)) void saveWifiFastCacheIfChanged(const char* ssid, const char* pwd) {
  if (WiFi.status() != WL_CONNECTED) return;
  const uint8_t* bssid = WiFi.BSSID();
  int ch = WiFi.channel();
  if (!bssid || ch < 1 || ch > 14) return;

  WifiFastCache cur = {};
  cur.magic    = WIFI_FAST_MAGIC;
  cur.credHash = calcWifiCredHash(ssid, pwd);
  cur.ip       = (uint32_t)WiFi.localIP();
  cur.gw       = (uint32_t)WiFi.gatewayIP();
  cur.mask     = (uint32_t)WiFi.subnetMask();
  cur.dns1     = (uint32_t)WiFi.dnsIP(0);
  cur.dns2     = (uint32_t)WiFi.dnsIP(1);
  if (cur.dns1 == 0) cur.dns1 = cur.gw;
  memcpy(cur.bssid, bssid, 6);
  cur.channel  = (uint8_t)ch;
  cur.reserved = 0;
  cur.checksum = calcWifiFastChecksum(cur);

  // 始终写 RTC 内存 (零损耗)
  ESP.rtcUserMemoryWrite(RTC_WIFI_OFFSET, (uint32_t*)&cur, sizeof(cur));

  // 仅当 LittleFS 中无记录或 BSSID/信道/IP 有变化时才原子落盘，几乎零 Flash 磨损!
  WifiFastCache prev = {};
  bool sameOnFlash = false;
  if (LittleFS.exists(WIFI_FAST_FILE)) {
    File rf = LittleFS.open(WIFI_FAST_FILE, "r");
    if (rf) {
      if (rf.read((uint8_t*)&prev, sizeof(prev)) == sizeof(prev) &&
          memcmp(&prev, &cur, sizeof(cur)) == 0) {
        sameOnFlash = true;
      }
      rf.close();
    }
  }
  if (!sameOnFlash) {
    File wf = LittleFS.open(WIFI_FAST_TMP, "w");
    if (wf) {
      bool ok = (wf.write((const uint8_t*)&cur, sizeof(cur)) == sizeof(cur));
      wf.close();
      if (ok) LittleFS.rename(WIFI_FAST_TMP, WIFI_FAST_FILE);
      else    LittleFS.remove(WIFI_FAST_TMP);
    }
  }
}

inline __attribute__((noinline)) void clearWifiFastCache() {
  WifiFastCache z = {};
  ESP.rtcUserMemoryWrite(RTC_WIFI_OFFSET, (uint32_t*)&z, sizeof(z));
  if (LittleFS.exists(WIFI_FAST_FILE)) LittleFS.remove(WIFI_FAST_FILE);
}
