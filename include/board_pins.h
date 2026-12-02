#pragma once
#include <Arduino.h>
#include <SPI.h>
#include <Wire.h>

// ============================================================================
// 甘草酸不酸 天气墨水屏 (ESP8266 + 2.9寸 A01 GDEM029A01/GDEH029A1 296x128) 硬件定义
// ============================================================================
static const int8_t EPD_CS   = 15;
static const int8_t EPD_DC   = 0;   // 与中间按键2共用，刷屏前需确保为 OUTPUT
static const int8_t EPD_RST  = 2;
static const int8_t EPD_BUSY = 4;

static const uint8_t BAT_SWITCH_PIN = 12;  // 高电平开启电池分压与SHT30供电
static const uint8_t BAT_ADC_PIN    = A0;  // 分压系数: ADC * (1/1024) * 5.607

static const uint8_t I2C_SDA_PIN = 13;     // 与硬件 SPI MOSI 共用
static const uint8_t I2C_SCL_PIN = 14;     // 与硬件 SPI SCK  共用
static const uint8_t SHT30_ADDR  = 0x44;

static const uint8_t KEY2_PIN    = 0;      // 按键2 (中间按键，低电平按下)
static const uint8_t KEY3_PIN_5  = 5;      // 按键3 (V2.2及早期硬件为 GPIO5)
static const uint8_t KEY3_PIN_RX = 3;      // 按键3 (V2.3/V2.4硬件改至 GPIO3/RX)

struct EnvReading {
  float batteryVolts = 0.0f;
  int   batteryPct   = 0;
  bool  shtValid     = false;
  float tempC        = 0.0f;
  float humiPct      = 0.0f;
};

inline uint8_t sht30Crc8(const uint8_t* data, size_t len) {
  uint8_t crc = 0xFF;
  for (size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    for (uint8_t b = 0; b < 8; ++b) {
      crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x31) : (uint8_t)(crc << 1);
    }
  }
  return crc;
}

inline int calcBatteryPercent(float v) {
  if (v >= 4.16f) return 100;
  if (v <= 3.25f) return 0;
  // 原厂校准四次多项式拟合锂电池放电曲线
  double x = v;
  double pct = 497.50976 * x * x * x * x
             - 7442.07254 * x * x * x
             + 41515.70648 * x * x
             - 102249.34377 * x
             + 93770.99821;
  if (pct > 100.0) pct = 100.0;
  if (pct < 1.0)   pct = 1.0;
  return (int)(pct + 0.5);
}

// 配置 EPD_DC (GPIO0) 为标准推挽输出并置高:
// 中键防短路已由刷屏前 waitKey2Released() + 160ms 连按合并 + 刷完切回 INPUT_PULLUP 完整保护!
inline void setEpdDcOutputHigh() {
  pinMode(EPD_DC, OUTPUT);
  digitalWrite(EPD_DC, HIGH);
}

inline void restoreSpiPinsForEpd() {
  SPI.end(); // 彻底释放硬件 SPI，改用零干扰直接寄存器软 SPI 驱动 IL3820
  pinMode(EPD_CS, OUTPUT);
  digitalWrite(EPD_CS, HIGH);
  setEpdDcOutputHigh();
  pinMode(I2C_SCL_PIN, OUTPUT);
  digitalWrite(I2C_SCL_PIN, LOW);
  pinMode(I2C_SDA_PIN, OUTPUT);
  digitalWrite(I2C_SDA_PIN, LOW);
}

// 刷屏/传感器空闲时释放 SPI 总线防漏电:
//   - GPIO13/14 置 LOW: 防止高电平经断电的 SHT30 ESD 保护二极管漏电
//   - GPIO15 (EPD_CS) 交还外部 10k 下拉 (INPUT): 消除 3.3V/10kΩ = 0.33mA 常驻下拉耗电
inline void idleEpdPins() {
  pinMode(I2C_SCL_PIN, OUTPUT);
  digitalWrite(I2C_SCL_PIN, LOW);
  pinMode(I2C_SDA_PIN, OUTPUT);
  digitalWrite(I2C_SDA_PIN, LOW);
  pinMode(EPD_CS, INPUT);
}

// 强制硬件复位墨水屏控制器 IL3820 (当检测到 BUSY 死锁或刷屏中途按键干扰时自愈)
inline void epdHardwareReset() {
  pinMode(EPD_RST, OUTPUT);
  digitalWrite(EPD_RST, HIGH);
  delay(5);
  digitalWrite(EPD_RST, LOW);
  delay(15);
  digitalWrite(EPD_RST, HIGH);
  delay(20);
}

// 去极值均值采样电池电压 (24 次采样去掉最高/最低各 2 个毛刺，防止 Wi-Fi/瞬态跌落误判低电关机)
inline float sampleBatteryVoltsTrimmed() {
  uint16_t raw[24];
  for (int i = 0; i < 24; ++i) {
    raw[i] = (uint16_t)analogRead(BAT_ADC_PIN);
    ESP.wdtFeed();
  }
  // 简单插入排序 (24 个 uint16_t，耗时 <40us，零堆分配)
  for (int i = 1; i < 24; ++i) {
    uint16_t key = raw[i];
    int j = i - 1;
    while (j >= 0 && raw[j] > key) {
      raw[j + 1] = raw[j];
      --j;
    }
    raw[j + 1] = key;
  }
  uint32_t sum = 0;
  for (int i = 2; i < 22; ++i) sum += raw[i];
  return ((float)sum / 20.0f) * 0.0009765625f * 5.607f;
}

// readSht30=false 时仅采样电池电压 (~2.5ms)，供深睡定时静默唤醒极致省电 (屏面不显示温湿度，且不碰 I2C/SPI 复用线!)
inline void readSensors(EnvReading& out, bool readSht30 = true) {
  // 操作共享 GPIO13/14 前先拉高 EPD_CS，防止 I2C 时钟误打进处于选中态的 IL3820!
  if (readSht30) {
    pinMode(EPD_CS, OUTPUT);
    digitalWrite(EPD_CS, HIGH);
  }
  pinMode(BAT_SWITCH_PIN, OUTPUT);
  digitalWrite(BAT_SWITCH_PIN, HIGH);
  delay(readSht30 ? 3 : 2);

  // 1. 去极值均值采样电池电压
  out.batteryVolts = sampleBatteryVoltsTrimmed();
  out.batteryPct   = calcBatteryPercent(out.batteryVolts);

  // 2. 按需读取板载 SHT30 / GXHT30 温湿度 (I2C 临时借用 GPIO13/14)
  if (readSht30) {
    out.shtValid = false;
    Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
    Wire.setClock(100000);
    Wire.beginTransmission(SHT30_ADDR);
    Wire.write(0x24); // Single-shot, high repeatability, no clock stretching
    Wire.write(0x00);
    if (Wire.endTransmission() == 0) {
      delay(18);
      if (Wire.requestFrom((uint8_t)SHT30_ADDR, (uint8_t)6) == 6) {
        uint8_t buf[6];
        for (int i = 0; i < 6; ++i) buf[i] = Wire.read();
        if (sht30Crc8(buf, 2) == buf[2] && sht30Crc8(buf + 3, 2) == buf[5]) {
          uint16_t rawT = ((uint16_t)buf[0] << 8) | buf[1];
          uint16_t rawH = ((uint16_t)buf[3] << 8) | buf[4];
          out.tempC    = -45.0f + 175.0f * ((float)rawT / 65535.0f);
          out.humiPct  = 100.0f * ((float)rawH / 65535.0f);
          out.shtValid = (out.tempC > -40.0f && out.tempC < 85.0f);
        }
      }
    }
  }

  // 3. 立刻关闭外设供电防止漏电，并将 SPI/I2C 引脚置低功耗空闲态
  digitalWrite(BAT_SWITCH_PIN, LOW);
  pinMode(BAT_SWITCH_PIN, INPUT);
  if (readSht30) {
    idleEpdPins();
  }
}

// 低电二次复核: 防止单次 ADC 瞬态跌落导致误锁死机
inline bool confirmLowBattery(EnvReading& env) {
  if (!(env.batteryVolts > 2.0f && env.batteryVolts <= 3.22f)) return false;
  delay(15);
  readSensors(env, false);
  return (env.batteryVolts > 2.0f && env.batteryVolts <= 3.22f);
}
