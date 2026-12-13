// ENV ユニットの温度・湿度・気圧と不快指数を HTTP で返す（Homebridge から読み取る用）
#include <M5Unified.h>
#include <Preferences.h>
#include <HTTPUpdateServer.h>
#include <WebServer.h>
#include <WiFiManager.h>
#include <esp_wifi.h>

#include "pressure_trend.h"

constexpr uint32_t READ_INTERVAL_MS = 10000;
constexpr uint32_t WIFI_RETRY_MS = 60000;
constexpr uint32_t I2C_FREQ = 100000;
constexpr char HOSTNAME[] = "m5stack-env";

WebServer server(80);
HTTPUpdateServer updater;  // /update でファームウェアを書き換える（OTA）
float temperature = 0;
float humidity = 0;
bool sensorOk = false;
float pressure = 0;  // hPa
bool pressureOk = false;
PressureTrend pressureTrend;  // 直近 3 時間の気圧の変化（再起動で消える）

// ---- センサー ----

bool i2cQuery(uint8_t addr, const uint8_t* cmd, size_t cmdLen, uint32_t waitMs,
              uint8_t* buf, size_t len) {
  auto& i2c = M5.Ex_I2C;
  // start() が失敗したときは stop() を呼んではいけない（M5GFX の仕様）
  if (!i2c.start(addr, false, I2C_FREQ)) return false;
  bool ok = i2c.write(cmd, cmdLen);
  if (!i2c.stop() || !ok) return false;
  delay(waitMs);
  if (!i2c.start(addr, true, I2C_FREQ)) return false;
  ok = i2c.read(buf, len, true);
  return i2c.stop() && ok;
}

bool crcOk(const uint8_t* p) {
  uint8_t crc = 0xFF;
  for (int i = 0; i < 2; i++) {
    crc ^= p[i];
    for (int b = 0; b < 8; b++) crc = (crc & 0x80) ? (crc << 1) ^ 0x31 : crc << 1;
  }
  return crc == p[2];
}

// SHT3x (ENV II / III) と SHT4x (ENV IV) はアドレスが同じで、コマンドと湿度の換算式が違う
bool readSht(const uint8_t* cmd, size_t cmdLen, float rhOffset, float rhScale) {
  uint8_t d[6];
  if (!i2cQuery(0x44, cmd, cmdLen, 20, d, sizeof(d))) return false;
  if (!crcOk(d) || !crcOk(d + 3)) return false;
  temperature = -45 + 175 * ((d[0] << 8 | d[1]) / 65535.0f);
  humidity = constrain(rhOffset + rhScale * ((d[3] << 8 | d[4]) / 65535.0f), 0.0f, 100.0f);
  return true;
}

bool readDht12() {  // 初代 ENV
  const uint8_t reg = 0;
  uint8_t d[5];
  if (!i2cQuery(0x5C, &reg, 1, 0, d, sizeof(d))) return false;
  if (uint8_t(d[0] + d[1] + d[2] + d[3]) != d[4]) return false;
  humidity = d[0] + d[1] * 0.1f;
  temperature = d[2] + (d[3] & 0x7F) * 0.1f;
  if (d[3] & 0x80) temperature = -temperature;
  return true;
}

bool readSensor() {
  const uint8_t sht4x[] = {0xFD};
  const uint8_t sht3x[] = {0x24, 0x00};
  return readSht(sht4x, sizeof(sht4x), -6, 125) ||
         readSht(sht3x, sizeof(sht3x), 0, 100) ||
         readDht12();
}

// ENV III の気圧センサー QMP6988。補正式と係数はデータシートによる
bool readPressure() {
  constexpr uint8_t ADDR = 0x70;
  auto& i2c = M5.Ex_I2C;
  uint8_t c[25], d[6];
  if (!i2c.readRegister(ADDR, 0xA0, c, sizeof(c), I2C_FREQ)) return false;
  // 温度 1x・気圧 8x のオーバーサンプリングで 1 回だけ測定
  if (!i2c.writeRegister8(ADDR, 0xF4, 0x31, I2C_FREQ)) return false;
  delay(50);
  if (!i2c.readRegister(ADDR, 0xF7, d, sizeof(d), I2C_FREQ)) return false;

  auto coef = [&](int i, double offset, double scale) {
    return offset + scale * int16_t(c[i] << 8 | c[i + 1]) / 32767.0;
  };
  auto coef20 = [&](int i, uint8_t low) {  // 符号付き 20bit、下位 4bit は小数部
    return (int32_t(uint32_t(c[i] << 12 | c[i + 1] << 4 | low) << 12) >> 12) / 16.0;
  };
  const double dp = (d[0] << 16 | d[1] << 8 | d[2]) - 8388608.0;
  const double dt = (d[3] << 16 | d[4] << 8 | d[5]) - 8388608.0;
  const double t = coef20(18, c[24] & 0x0F) + coef(20, -6.30e-3, 4.30e-4) * dt +
                   coef(22, -1.90e-11, 1.20e-10) * dt * dt;
  const double pa = coef20(0, c[24] >> 4) + coef(2, 1.00e-1, 9.10e-2) * t +
                    coef(4, 1.20e-8, 1.20e-6) * t * t + coef(6, 3.30e-2, 1.90e-2) * dp +
                    coef(8, 2.10e-7, 1.40e-7) * t * dp + coef(10, -6.30e-10, 3.50e-10) * dp * dp +
                    coef(12, 2.90e-13, 7.60e-13) * dp * t * t +
                    coef(14, 2.10e-15, 1.20e-14) * dp * dp * t +
                    coef(16, 1.30e-16, 7.90e-17) * dp * dp * dp;
  pressure = pa / 100;
  return pressure > 300 && pressure < 1100;  // センサーの測定範囲
}

// ---- 不快指数 ----

float discomfortIndex() {
  return 0.81f * temperature + 0.01f * humidity * (0.99f * temperature - 14.3f) + 46.3f;
}

struct DiscomfortLevel {
  float below;  // この値未満ならこの段階
  const char* label;
  uint32_t background;  // RGB888
  uint32_t text;
};

// 日本で一般的な 8 段階の区分
constexpr DiscomfortLevel DISCOMFORT_LEVELS[] = {
    {55, "寒い", 0x2F5BD3, 0xFFFFFF},
    {60, "肌寒い", 0x3FA9F5, 0x000000},
    {65, "何も感じない", 0x7FD4C1, 0x000000},
    {70, "快い", 0x5CC85C, 0x000000},
    {75, "暑くない", 0xC8E04A, 0x000000},
    {80, "やや暑い", 0xFFD43B, 0x000000},
    {85, "暑くて汗が出る", 0xFF8C1A, 0x000000},
    {INFINITY, "暑くてたまらない", 0xE03131, 0xFFFFFF},
};

const DiscomfortLevel& discomfortLevel(float di) {
  for (const auto& level : DISCOMFORT_LEVELS)
    if (di < level.below) return level;
  return DISCOMFORT_LEVELS[std::size(DISCOMFORT_LEVELS) - 1];
}

// ---- 画面 ----

void drawLine(const String& text, int y, const lgfx::IFont* font) {
  M5.Display.setFont(font);
  M5.Display.setTextPadding(M5.Display.width());
  M5.Display.drawString(text, M5.Display.width() / 2, y);
}

// 温度を「23.6 °C」と描く。英数字フォントに「°」がないので小さな円で描く
void drawTemperature(int y) {
  auto& d = M5.Display;
  d.setFont(&fonts::FreeSansBold18pt7b);
  d.fillRect(0, y - 21, d.width(), 42, TFT_BLACK);
  if (!sensorOk) {
    d.setTextPadding(0);
    d.drawString("--", d.width() / 2, y);
    return;
  }
  constexpr int R = 5, GAP = 6;  // 円の半径と、前後の間隔
  const String value = String(temperature, 1);
  const int valueW = d.textWidth(value), unitW = d.textWidth("C");
  const int x = (d.width() - (valueW + GAP + 2 * R + 3 + unitW)) / 2;
  d.setTextPadding(0);
  d.setTextDatum(middle_left);
  d.drawString(value, x, y);
  const int cx = x + valueW + GAP + R, cy = y - 8;
  d.fillCircle(cx, cy, R, TFT_WHITE);
  d.fillCircle(cx, cy, R - 2, TFT_BLACK);
  d.drawString("C", cx + R + 3, y);
  d.setTextDatum(middle_center);
}

// 気圧の上下を矢印で描く。cx, cy は矢印の中心
// color は RGB565（TFT_WHITE など）。uint32_t だと RGB888 と解釈されて色が変わる
void drawTrendArrow(int cx, int cy, PressureTrend::Level level, uint16_t color) {
  // 段階ごとの向き: 急上昇は真上、上昇は右上、横ばいは右、下降は右下、急下降は真下
  const float rad = static_cast<int>(level) * 45.0f * PI / 180;
  const float vx = cosf(rad), vy = -sinf(rad), px = -vy, py = vx;
  constexpr float HALF = 12, HEAD = 10, HEAD_HALF_W = 7;
  const float tipX = cx + vx * HALF, tipY = cy + vy * HALF;
  const float baseX = tipX - vx * HEAD, baseY = tipY - vy * HEAD;
  auto& d = M5.Display;
  d.drawWideLine(cx - vx * HALF, cy - vy * HALF, baseX, baseY, 2, color);
  d.fillTriangle(tipX, tipY, baseX + px * HEAD_HALF_W, baseY + py * HEAD_HALF_W,
                 baseX - px * HEAD_HALF_W, baseY - py * HEAD_HALF_W, color);
}

// 段階ごとの矢印の色。上昇（天気が回復しやすい）は暖色、下降（崩れやすい）は寒色
uint16_t trendColor(PressureTrend::Level level) {
  switch (level) {
    case PressureTrend::UP_FAST: return M5.Display.color565(0xFF, 0x8C, 0x1A);    // 橙
    case PressureTrend::UP: return M5.Display.color565(0xFF, 0xD4, 0x3B);         // 黄
    case PressureTrend::DOWN: return M5.Display.color565(0x3F, 0xA9, 0xF5);       // 水色
    case PressureTrend::DOWN_FAST: return M5.Display.color565(0x5C, 0x7C, 0xFA);  // 青（黒地で見えるよう明るめ）
    default: return TFT_WHITE;                                                     // 横ばい
  }
}

// 気圧を「1019.0 hPa ↗ +1.2」と描く。変化量は直近 3 時間分（たまるまでは数値だけ）
void drawPressure(int y) {
  auto& d = M5.Display;
  d.setFont(&fonts::FreeSansBold18pt7b);
  d.fillRect(0, y - 21, d.width(), 42, TFT_BLACK);
  d.setTextPadding(0);
  if (!pressureOk) {
    d.drawString("--", d.width() / 2, y);
    return;
  }
  const String value = String(pressure, 1) + " hPa";
  float change;
  const bool hasTrend = pressureTrend.change3h(change);
  const String delta = hasTrend ? (change >= 0 ? "+" : "") + String(change, 1) : "";
  constexpr int GAP = 10, ARROW = 26, GAP2 = 4;
  const int valueW = d.textWidth(value);
  d.setFont(&fonts::FreeSansBold12pt7b);
  const int deltaW = hasTrend ? d.textWidth(delta) : 0;
  const int x = (d.width() - valueW - (hasTrend ? GAP + ARROW + GAP2 + deltaW : 0)) / 2;
  d.setTextDatum(middle_left);
  d.setFont(&fonts::FreeSansBold18pt7b);
  d.drawString(value, x, y);
  if (hasTrend) {
    const int cx = x + valueW + GAP + ARROW / 2;
    const auto level = PressureTrend::level(change);
    drawTrendArrow(cx, y, level, trendColor(level));
    d.setFont(&fonts::FreeSansBold12pt7b);
    d.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
    d.drawString(delta, cx + ARROW / 2 + GAP2, y);
    d.setTextColor(TFT_WHITE, TFT_BLACK);
  }
  d.setTextDatum(middle_center);
}

// 不快指数の帯（y: 150〜204）。背景色で段階を示す
void drawDiscomfort() {
  constexpr int TOP = 150, HEIGHT = 54, MID = TOP + HEIGHT / 2;
  auto& d = M5.Display;
  d.setTextPadding(0);
  if (!sensorOk) {
    d.fillRect(0, TOP, d.width(), HEIGHT, TFT_DARKGREY);
    d.setTextColor(TFT_WHITE, TFT_DARKGREY);
    d.setFont(&fonts::FreeSansBold18pt7b);
    d.drawString("--", d.width() / 2, MID);
    d.setTextColor(TFT_WHITE, TFT_BLACK);
    return;
  }
  const float di = discomfortIndex();
  const auto& level = discomfortLevel(di);
  d.fillRect(0, TOP, d.width(), HEIGHT, d.color888(level.background >> 16, level.background >> 8 & 0xFF, level.background & 0xFF));
  d.setTextColor(d.color888(level.text >> 16, level.text >> 8 & 0xFF, level.text & 0xFF),
                 d.color888(level.background >> 16, level.background >> 8 & 0xFF, level.background & 0xFF));
  // 数値は左寄せ、段階名は残りの幅の中央に置く（最長の「暑くてたまらない」でも重ならない）
  d.setFont(&fonts::FreeSansBold18pt7b);
  d.setTextDatum(middle_left);
  d.drawString(String(di, 1), 10, MID);
  d.setTextDatum(middle_center);
  d.setFont(&fonts::lgfxJapanGothicP_24);
  d.drawString(level.label, 214, MID);
  d.setTextColor(TFT_WHITE, TFT_BLACK);
}

void drawValues() {
  drawTemperature(25);
  drawLine(sensorOk ? String(humidity, 1) + " %" : "--", 72, &fonts::FreeSansBold18pt7b);
  drawPressure(119);
  drawDiscomfort();
  String status = WiFi.isConnected() ? "http://" + WiFi.localIP().toString() + "/" : "Wi-Fi disconnected";
  drawLine(sensorOk ? status : "Sensor not found", 224, &fonts::FreeSans12pt7b);
}

// ---- Wi-Fi ----

// 同じ SSID の電波が複数あり、つながらないものが混ざっていることがあるので、1 つずつ試す
void tryAccessPoints(const String& ssid, const String& pass) {
  const int n = WiFi.scanNetworks();
  for (int i = 0; i < n && !WiFi.isConnected(); i++) {
    if (WiFi.SSID(i) != ssid) continue;
    WiFi.disconnect();
    WiFi.begin(ssid.c_str(), pass.c_str(), WiFi.channel(i), WiFi.BSSID(i));
    const uint32_t start = millis();
    while (!WiFi.isConnected() && millis() - start < 6000) delay(100);
    Serial.printf("Wi-Fi %s ch%d: %s\n", WiFi.BSSIDstr(i).c_str(), (int)WiFi.channel(i),
                  WiFi.isConnected() ? "OK" : "NG");
  }
  WiFi.scanDelete();
}

void connectWifi() {
  drawLine("Connecting to Wi-Fi...", 120, &fonts::FreeSans12pt7b);
  WiFi.setHostname(HOSTNAME);
  WiFi.mode(WIFI_STA);

  Preferences prefs;
  prefs.begin("wifi");
  if (prefs.isKey("ssid")) {
    const String ssid = prefs.getString("ssid"), pass = prefs.getString("pass");
    const uint32_t start = millis();
    while (!WiFi.isConnected() && millis() - start < WIFI_RETRY_MS) tryAccessPoints(ssid, pass);
  }

  // それでもつながらないときだけ、設定用アクセスポイントを立てる
  if (!WiFi.isConnected()) {
    const String apPassword(10000000 + esp_random() % 90000000);
    WiFiManager wm;
    wm.setConnectTimeout(30);
    wm.setConnectRetries(5);
    wm.setConfigPortalTimeout(300);
    wm.setAPCallback([&](WiFiManager*) {
      M5.Display.fillScreen(TFT_BLACK);
      drawLine("Wi-Fi setup", 40, &fonts::FreeSansBold18pt7b);
      drawLine(String("SSID: ") + HOSTNAME, 100, &fonts::FreeSans12pt7b);
      drawLine("Password: " + apPassword, 135, &fonts::FreeSans12pt7b);
      drawLine("http://192.168.4.1/", 190, &fonts::FreeSans12pt7b);
    });
    if (!wm.startConfigPortal(HOSTNAME, apPassword.c_str())) ESP.restart();
    prefs.putString("ssid", WiFi.SSID());
    prefs.putString("pass", WiFi.psk());
  }
  WiFi.setAutoReconnect(true);
  Serial.printf("Wi-Fi connected: %s (%lu ms)\n", WiFi.localIP().toString().c_str(), millis());
  M5.Display.fillScreen(TFT_BLACK);
}

// ---- HTTP ----

void handleRoot() {
  if (!sensorOk) {
    // JSON 以外を返すと Homebridge プラグイン側でエラーになり、古い値が有効扱いされない
    server.send(503, "text/plain", "sensor error");
    return;
  }
  String json = "{\"temperature\":" + String(temperature, 1) + ",\"humidity\":" + String(humidity, 1) +
                ",\"discomfort\":" + String(discomfortIndex(), 1);
  if (pressureOk) json += ",\"pressure\":" + String(pressure, 1);
  float change;
  if (pressureOk && pressureTrend.change3h(change)) json += ",\"pressure_change_3h\":" + String(change, 1);
  server.send(200, "application/json", json + "}");
}

void setup() {
  M5.begin();
  Serial.begin(115200);
  M5.Display.setTextDatum(middle_center);
  M5.Display.setTextColor(TFT_WHITE, TFT_BLACK);
  M5.Display.setBrightness(60);
  M5.Ex_I2C.begin();
  connectWifi();
  server.on("/", handleRoot);
  updater.setup(&server, "/update", "admin", OTA_PASSWORD);
  server.begin();
}

void loop() {
  static uint32_t lastRead = 0, lastOnline = millis();
  if (lastRead == 0 || millis() - lastRead >= READ_INTERVAL_MS) {
    lastRead = millis();
    if (WiFi.isConnected()) lastOnline = millis();
    else if (millis() - lastOnline > 120000) ESP.restart();  // 電波を探し直す
    else esp_wifi_connect();  // 認証失敗後は自動再接続されないため
    sensorOk = readSensor();
    pressureOk = readPressure();
    if (pressureOk) pressureTrend.add(pressure, esp_timer_get_time() / 1000000);
    drawValues();
  }
  server.handleClient();
  delay(2);
}
