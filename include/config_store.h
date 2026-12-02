#pragma once
#include <Arduino.h>
#include <LittleFS.h>
#include <ArduinoJson.h>

struct AppConfig {
  char     ssid[36]        = {0};
  char     password[68]    = {0};
  uint8_t  assetIdx        = 0;     // 0=BTC, 1=ETH, 2=NVDA, 3=QQQ
  uint8_t  uiTheme         = 0;     // 0=Tickr巨字, 1=Tickr+K线, 2=Tickr+走势, 3=Pro K线, 4=Swiss面积
  uint8_t  timeframeIdx    = 1;     // 0=15m, 1=1h, 2=4h, 3=1d
  uint16_t refreshMinutes  = 60;    // 刷新间隔(分钟): 1/3/5/10/15/60/240(4h)/480(8h)
  uint16_t autoCycleSec    = 0;     // 0=关闭, 30/60/180/300/600/1800/3600/14400
  uint8_t  powerMode       = 0;     // 0=极速常亮, 1=轻度省电, 2=深度休眠(0.03mA)
  uint8_t  cleanEveryN     = 12;    // 每几次局刷自动洗屏去残影
  bool     swapButtons     = false; // 是否对调左1/中键方向
  uint8_t  rotation        = 1;     // 1=正向(90°), 3=翻转(270°)
  int8_t   tzOffsetHours   = 8;     // 默认 UTC+8
  bool     configured      = false;
};

static const char* CFG_FILE_PATH = "/btc_cfg.json";
static const char* CFG_TMP_PATH  = "/btc_cfg.tmp";

inline bool initStorage() {
  LittleFSConfig cfg;
  cfg.setAutoFormat(true);
  LittleFS.setConfig(cfg);
  return LittleFS.begin();
}

inline __attribute__((noinline)) bool loadConfig(AppConfig& cfg) {
  if (!LittleFS.exists(CFG_FILE_PATH)) {
    // 断电恢复兜底: 若主文件缺失但临时文件完整，尝试从 .tmp 恢复
    if (LittleFS.exists(CFG_TMP_PATH)) {
      LittleFS.rename(CFG_TMP_PATH, CFG_FILE_PATH);
    } else {
      cfg.configured = false;
      return false;
    }
  }
  File f = LittleFS.open(CFG_FILE_PATH, "r");
  if (!f) {
    cfg.configured = false;
    return false;
  }
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, f);
  f.close();
  if (err) {
    cfg.configured = false;
    return false;
  }
  strlcpy(cfg.ssid, doc["ssid"] | "", sizeof(cfg.ssid));
  strlcpy(cfg.password, doc["password"] | "", sizeof(cfg.password));
  cfg.assetIdx       = (doc["assetIdx"] | 0) % 4;
  cfg.uiTheme        = (doc["uiTheme"] | 0) % 5;
  cfg.timeframeIdx   = (doc["timeframeIdx"] | 1) % 4;
  cfg.refreshMinutes = doc["refreshMinutes"] | 60;
  if (cfg.refreshMinutes < 1)   cfg.refreshMinutes = 1;
  if (cfg.refreshMinutes > 480) cfg.refreshMinutes = 480;
  cfg.autoCycleSec   = doc["autoCycleSec"] | 0;
  if (cfg.autoCycleSec > 0 && cfg.autoCycleSec < 15) cfg.autoCycleSec = 15;
  if (cfg.autoCycleSec > 14400) cfg.autoCycleSec = 14400;
  cfg.powerMode      = (doc["powerMode"] | 0) % 3;
  cfg.cleanEveryN    = doc["cleanEveryN"] | 12;
  if (cfg.cleanEveryN < 1)  cfg.cleanEveryN = 1;
  if (cfg.cleanEveryN > 50) cfg.cleanEveryN = 50;
  cfg.swapButtons    = doc["swapButtons"] | false;
  cfg.rotation       = (doc["rotation"] | 1) == 3 ? 3 : 1;
  cfg.tzOffsetHours  = doc["tzOffsetHours"] | 8;
  if (cfg.tzOffsetHours < -12 || cfg.tzOffsetHours > 14) cfg.tzOffsetHours = 8;
  cfg.configured     = (strlen(cfg.ssid) > 0);
  return cfg.configured;
}

// 原子落盘: 先写 .tmp 并校验写入字节，再 LittleFS.rename 替换，断电/按 RST 绝不损毁 Wi-Fi 凭证!
inline __attribute__((noinline)) bool saveConfig(const AppConfig& cfg) {
  File f = LittleFS.open(CFG_TMP_PATH, "w");
  if (!f) return false;
  JsonDocument doc;
  doc["ssid"]           = cfg.ssid;
  doc["password"]       = cfg.password;
  doc["assetIdx"]       = cfg.assetIdx;
  doc["uiTheme"]        = cfg.uiTheme;
  doc["timeframeIdx"]   = cfg.timeframeIdx;
  doc["refreshMinutes"] = cfg.refreshMinutes;
  doc["autoCycleSec"]   = cfg.autoCycleSec;
  doc["powerMode"]      = cfg.powerMode;
  doc["cleanEveryN"]    = cfg.cleanEveryN;
  doc["swapButtons"]    = cfg.swapButtons;
  doc["rotation"]       = cfg.rotation;
  doc["tzOffsetHours"]  = cfg.tzOffsetHours;
  size_t written = serializeJson(doc, f);
  f.close();
  if (written < 10) {
    LittleFS.remove(CFG_TMP_PATH);
    return false;
  }
  if (!LittleFS.rename(CFG_TMP_PATH, CFG_FILE_PATH)) {
    LittleFS.remove(CFG_TMP_PATH);
    return false;
  }
  return true;
}
