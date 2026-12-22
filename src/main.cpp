// NodeMCU ESP8266 + 0.96" SSD1306 OLED info kiosk (128x64)
// Wiring: VCC->3V3  GND->GND  SCL->D1  SDA->D2
#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266mDNS.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPUpdateServer.h>
#include <ESP8266HTTPClient.h>
#include <WiFiClientSecureBearSSL.h>
#include <DNSServer.h>
#include <EEPROM.h>
#include <Ticker.h>
#include <Wire.h>
#include <U8g2lib.h>
#include <ArduinoJson.h>
#include <time.h>

// ================= SETTINGS =================
const char* AP_NAME = "Kiosk-Setup";
const char* AP_PASS = "kiosk1234";          // 8+ characters
const char* HOST_NAME = "kiosk";
const char* MANUAL_CITY = "";               // e.g. "Mumbai" to override IP location
const float MANUAL_LAT = 19.076, MANUAL_LON = 72.877;
const long  MANUAL_UTC_OFFSET = 19800;      // seconds, IST
const uint32_t SCREEN_MS = 10000;            // time each screen stays up
const uint32_t MARKET_REFRESH_MS = 10UL * 60 * 1000;
const uint32_t WEATHER_REFRESH_MS = 15UL * 60 * 1000;
const uint32_t RETRY_MS = 60UL * 1000;

// code is URL-encoded. cur: INR, EUR, KRW are drawn as icons; anything else prints as text
struct Symbol { const char* label; const char* code; const char* cur; };
const Symbol SYMBOLS[] = {
  {"NIFTY 50", "%5ENSEI", "INR"},     {"NIFTY 500", "%5ECRSLDX", "INR"},
  {"BRENT", "BZ%3DF", "$"},           {"GOLD /oz", "GC%3DF", "$"},
  {"NASDAQ", "%5EIXIC", "$"},         {"S&P 500", "%5EGSPC", "$"},
  {"FTSE 100", "%5EFTSE", "\xC2\xA3"}, {"HANG SENG", "%5EHSI", "HK$"},
  {"SENSEX", "%5EBSESN", "INR"},      {"BANKNIFTY", "%5ENSEBANK", "INR"},
  {"DOW", "%5EDJI", "$"},             {"NIKKEI", "%5EN225", "\xC2\xA5"},
  {"DAX", "%5EGDAXI", "EUR"},         {"CAC 40", "%5EFCHI", "EUR"},
  {"SHANGHAI", "000001.SS", "\xC2\xA5"}, {"KOSPI", "%5EKS11", "KRW"}
};
// ============================================
const int COUNT = sizeof(SYMBOLS) / sizeof(SYMBOLS[0]);
const int BUTTON = 0;  // FLASH button (GPIO0)

struct Quote {
  bool valid = false;
  float price = 0, pct = 0;
  uint32_t nextFetch = 0;
  int error = 0;
} quotes[COUNT];

struct Config { uint32_t magic; char ssid[33]; char pass[65]; char ota[33]; } cfg;
const uint32_t MAGIC = 0x4B494F31;

U8G2_SSD1306_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);
ESP8266WebServer server(80);
ESP8266HTTPUpdateServer updater;
DNSServer dns;
Ticker buttonTicker;

volatile bool resetRequested = false;
bool portal = false, connectPending = false;
bool mdnsStarted = false;
String portalStatus = "";
String city = "";
float lat = 0, lon = 0, temp = 0, humidity = 0;
bool located = false, haveWeather = false;
uint32_t nextLocate = 0, nextWeather = 0, lastScreen = 0;
int screen = 0;  // 0 = temperature, 1..COUNT = symbols

bool due(uint32_t t) { return (int32_t)(millis() - t) >= 0; }

void checkButton() {
  static uint8_t ticks = 0;
  if (digitalRead(BUTTON) == LOW) {
    if (ticks < 30 && ++ticks == 30) resetRequested = true;  // 3 s
  } else ticks = 0;
}

void message(const String& a, const String& b = "", const String& c = "", const String& d = "") {
  oled.clearBuffer();
  oled.setFont(u8g2_font_6x10_tf);
  oled.drawStr(0, 12, a.c_str());
  oled.drawStr(0, 27, b.c_str());
  oled.drawStr(0, 42, c.c_str());
  oled.drawStr(0, 57, d.c_str());
  oled.sendBuffer();
}

void handleReset() {
  if (!resetRequested) return;
  memset(&cfg, 0, sizeof(cfg));
  EEPROM.put(0, cfg);
  EEPROM.commit();
  message("WiFi erased", "Release the button");
  // GPIO0 must be high at restart, or the chip enters flash mode
  while (digitalRead(BUTTON) == LOW) delay(50);
  delay(500);
  ESP.restart();
}

const char PAGE[] PROGMEM = R"HTML(<!doctype html><html><head>
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Kiosk setup</title><style>
body{font-family:sans-serif;max-width:340px;margin:30px auto;padding:0 16px}
input,button{width:100%;box-sizing:border-box;padding:10px;margin:6px 0 14px;font-size:16px}
</style></head><body><h2>Kiosk WiFi setup</h2>
<form method="post" action="/save">
SSID (2.4 GHz)<input name="ssid" maxlength="32" required>
Password<input name="pass" type="password" maxlength="64">
Update password (for OTA, min 6)<input name="ota" type="password" minlength="6" maxlength="32" required>
<button>Connect</button></form></body></html>)HTML";

void handleRoot() {
  if (portal) server.send_P(200, "text/html", PAGE);
  else server.send(200, "text/html", "<h3>Kiosk running</h3><a href='/update'>Firmware update</a>");
}

void handleSave() {
  if (!portal) { server.send(404, "text/plain", "Not found"); return; }
  String s = server.arg("ssid"), p = server.arg("pass"), o = server.arg("ota");
  if (s.length() == 0 || s.length() > 32 || p.length() > 64 || o.length() < 6 || o.length() > 32) {
    server.send(400, "text/plain", "Invalid input, go back and retry");
    return;
  }
  memset(&cfg, 0, sizeof(cfg));
  strlcpy(cfg.ssid, s.c_str(), sizeof(cfg.ssid));
  strlcpy(cfg.pass, p.c_str(), sizeof(cfg.pass));
  strlcpy(cfg.ota, o.c_str(), sizeof(cfg.ota));
  connectPending = true;
  portalStatus = "Connecting...";
  server.sendHeader("Location", "/status");
  server.send(303);
}

void handleStatus() {
  server.send(200, "text/html",
    "<meta name='viewport' content='width=device-width'><meta http-equiv='refresh' content='3'>"
    "<h3>" + portalStatus + "</h3><p>Check the kiosk screen.</p><a href='/'>Back</a>");
}

bool waitForWifi(uint32_t ms) {
  uint32_t start = millis();
  while (millis() - start < ms) {
    if (WiFi.status() == WL_CONNECTED) return true;
    if (portal) { dns.processNextRequest(); server.handleClient(); }
    handleReset();
    delay(20);
  }
  return false;
}

void runPortal() {
  portal = true;
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_NAME, AP_PASS);
  dns.start(53, "*", WiFi.softAPIP());
  server.begin();
  auto show = [](const char* note) {
    message(String("WiFi: ") + AP_NAME, String("Pass: ") + AP_PASS, "Open 192.168.4.1", note);
  };
  show("");
  while (true) {
    dns.processNextRequest();
    server.handleClient();
    handleReset();
    if (connectPending) {
      connectPending = false;
      message("Connecting to", cfg.ssid);
      delay(200);
      server.handleClient();
      WiFi.begin(cfg.ssid, cfg.pass);
      if (waitForWifi(20000)) break;
      WiFi.disconnect();
      portalStatus = "Failed. Check name and password.";
      show("Failed, try again");
    }
    delay(2);
  }
  cfg.magic = MAGIC;
  EEPROM.put(0, cfg);
  EEPROM.commit();
  portalStatus = "Connected! Hotspot closing.";
  uint32_t until = millis() + 5000;
  while (!due(until)) { server.handleClient(); delay(10); }
  dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  portal = false;
}

bool httpGetJson(WiFiClient& client, const String& url, JsonDocument& doc,
                 JsonDocument* filter, int& code) {
  HTTPClient http;
  http.useHTTP10(true);  // no chunked encoding, so the stream can be parsed directly
  http.setTimeout(8000);
  http.setUserAgent("Mozilla/5.0");
  if (!http.begin(client, url)) { code = -100; return false; }
  code = http.GET();
  bool ok = false;
  if (code == 200) {
    DeserializationError e = filter
      ? deserializeJson(doc, http.getStream(), DeserializationOption::Filter(*filter))
      : deserializeJson(doc, http.getStream());
    ok = !e;
    if (e) code = -101;
  }
  http.end();
  return ok;
}

void locate() {
  if (strlen(MANUAL_CITY)) {
    city = MANUAL_CITY; lat = MANUAL_LAT; lon = MANUAL_LON;
    configTime(MANUAL_UTC_OFFSET, 0, "pool.ntp.org", "time.google.com");
    located = true;
    return;
  }
  WiFiClient client;
  JsonDocument doc;
  int code;
  if (httpGetJson(client, "http://ip-api.com/json/?fields=status,city,lat,lon,offset", doc, nullptr, code)
      && doc["status"] == "success") {
    city = doc["city"].as<const char*>();
    lat = doc["lat"];
    lon = doc["lon"];
    configTime(doc["offset"].as<long>(), 0, "pool.ntp.org", "time.google.com");
    located = true;
  } else nextLocate = millis() + RETRY_MS;
}

void fetchWeather() {
  WiFiClient client;
  JsonDocument doc;
  int code;
  String url = "http://api.open-meteo.com/v1/forecast?latitude=" + String(lat, 4) +
               "&longitude=" + String(lon, 4) + "&current=temperature_2m,relative_humidity_2m";
  if (httpGetJson(client, url, doc, nullptr, code) && !doc["current"]["temperature_2m"].isNull()) {
    temp = doc["current"]["temperature_2m"];
    humidity = doc["current"]["relative_humidity_2m"];
    haveWeather = true;
    nextWeather = millis() + WEATHER_REFRESH_MS;
  } else nextWeather = millis() + RETRY_MS;
}

void fetchQuote(int i) {
  static int8_t mfln = -1;
  if (mfln < 0) mfln = BearSSL::WiFiClientSecure::probeMaxFragmentLength("query1.finance.yahoo.com", 443, 1024);
  BearSSL::WiFiClientSecure client;
  client.setInsecure();  // public prices only; certificate is not verified
  client.setBufferSizes(mfln ? 1024 : 16384, 512);

  JsonDocument filter;
  JsonObject f = filter["chart"]["result"][0].to<JsonObject>();
  f["meta"]["regularMarketPrice"] = true;
  f["meta"]["regularMarketTime"] = true;
  f["meta"]["gmtoffset"] = true;
  f["timestamp"] = true;
  f["indicators"]["quote"][0]["close"] = true;

  Quote& q = quotes[i];
  JsonDocument doc;
  String url = String("https://query1.finance.yahoo.com/v8/finance/chart/") +
               SYMBOLS[i].code + "?range=1mo&interval=1d";
  bool ok = httpGetJson(client, url, doc, &filter, q.error);
  JsonObject r = doc["chart"]["result"][0];
  float price = r["meta"]["regularMarketPrice"] | 0.0f;
  if (!ok || price <= 0) {
    Serial.printf("%s failed: %d, heap %u\n", SYMBOLS[i].label, q.error, ESP.getFreeHeap());
    q.nextFetch = millis() + RETRY_MS;
    return;
  }

  float previousClose = 0, priorClose = 0;
  long lastTime = 0;
  JsonArray closes = r["indicators"]["quote"][0]["close"];
  for (size_t k = 0; k < closes.size(); k++) {
    if (closes[k].isNull()) continue;
    priorClose = previousClose;
    previousClose = closes[k].as<float>();
    lastTime = r["timestamp"][k].as<long>();
  }
  long off = r["meta"]["gmtoffset"] | 0L;
  long now = r["meta"]["regularMarketTime"] | 0L;
  if (lastTime && (lastTime + off) / 86400 == (now + off) / 86400)
    previousClose = priorClose;

  q.price = price;
  q.pct = previousClose > 0 ? (price - previousClose) / previousClose * 100.0f : 0;
  q.valid = true;
  q.nextFetch = millis() + MARKET_REFRESH_MS;
}

void right(int y, const char* s) { oled.drawUTF8(128 - oled.getUTF8Width(s), y, s); }

// 9-pixel-high icons for symbols missing from the fonts
const uint8_t RUPEE[] PROGMEM = {0x3F,0x08,0x3F,0x08,0x0F,0x02,0x04,0x08,0x10};
const uint8_t EURO[]  PROGMEM = {0x1C,0x22,0x01,0x0F,0x01,0x0F,0x01,0x22,0x1C};
const uint8_t WON[]   PROGMEM = {0x49,0x49,0x7F,0x55,0x7F,0x36,0x36,0x22,0x22};

// 1234567.5 -> "1,234,567.50", or "12,34,567.50" with Indian grouping
void formatPrice(float v, bool indian, char* out, size_t size) {
  char raw[20];
  snprintf(raw, sizeof(raw), "%.2f", v);
  int digits = strchr(raw, '.') - raw;
  size_t j = 0;
  for (int i = 0; raw[i] && j < size - 2; i++) {
    int left = digits - i;  // integer digits still to write
    bool comma = i > 0 && left > 0 && raw[i - 1] != '-' &&
                 (indian ? (left == 3 || (left > 3 && (left - 3) % 2 == 0)) : left % 3 == 0);
    if (comma) out[j++] = ',';
    out[j++] = raw[i];
  }
  out[j] = 0;
}

void drawPrice(float price, const char* cur) {
  char num[24];
  bool inr = !strcmp(cur, "INR");
  formatPrice(price, inr, num, sizeof(num));
  oled.setFont(u8g2_font_10x20_tf);
  int x = 128 - oled.getStrWidth(num);
  int currencyWidth = cur[0] ? oled.getUTF8Width(cur) : 0;
  if (x - currencyWidth - 1 < 0) {
    oled.setFont(u8g2_font_7x13B_tf);
    x = 128 - oled.getStrWidth(num);
  } else currencyWidth = oled.getUTF8Width(cur);
  oled.drawStr(x, 62, num);
  if (inr) oled.drawXBMP(x - 8, 53, 6, 9, RUPEE);
  else if (!strcmp(cur, "EUR")) oled.drawXBMP(x - 8, 53, 6, 9, EURO);
  else if (!strcmp(cur, "KRW")) oled.drawXBMP(x - 9, 53, 7, 9, WON);
  else {
    if (strlen(cur) > 2 && cur[0] == 'H') oled.setFont(u8g2_font_5x7_tf);  // HK$ needs the room
    oled.drawUTF8(x - oled.getUTF8Width(cur) - 1, 62, cur);
  }
}

void draw() {
  oled.clearBuffer();
  // top bar: time and city
  oled.setFont(u8g2_font_7x13B_tf);
  time_t now = time(nullptr);
  char buf[24] = "--:--";
  if (now > 1700000000) strftime(buf, sizeof(buf), "%H:%M", localtime(&now));
  oled.drawStr(0, 10, buf);
  String c = city;
  while (c.length() && oled.getUTF8Width(c.c_str()) > 90) c.remove(c.length() - 1);
  right(10, c.c_str());
  oled.drawHLine(0, 13, 128);

  if (screen == 0) {
    oled.setFont(u8g2_font_7x13B_tf);
    oled.drawStr(0, 26, "TEMPERATURE");
    if (haveWeather) {
      const int thermoX = 8, thermoTop = 32, thermoBottom = 53;
      const int thermoHeight = thermoBottom - thermoTop;
      int tempFill = (int)((temp + 10.0f) * thermoHeight / 50.0f);
      tempFill = constrain(tempFill, 0, thermoHeight);
      oled.drawFrame(thermoX - 3, thermoTop, 7, thermoHeight + 1);
      oled.drawDisc(thermoX, 57, 5);
      if (tempFill > 0) {
        oled.drawBox(thermoX - 1, thermoBottom - tempFill + 1, 3, tempFill);
        oled.drawDisc(thermoX, 57, 3);
      }

      dtostrf(temp, 0, 1, buf);
      oled.setFont(u8g2_font_logisoso24_tn);
      int w = oled.getStrWidth(buf);
      int x = (128 - w - 20) / 2;
      oled.drawStr(x, 55, buf);
      oled.setFont(u8g2_font_10x20_tf);
      oled.drawUTF8(x + w + 2, 45, "\xC2\xB0" "C");

      const int humidityX = 115, humidityTop = 32, humidityHeight = 25;
      const int humidityInnerHeight = humidityHeight - 2;
      int humidityFill = constrain((int)(humidity * humidityInnerHeight / 100.0f), 0, humidityInnerHeight);
      oled.setFont(u8g2_font_5x7_tf);
      oled.drawStr(107, 27, "RH");
      oled.drawFrame(humidityX, humidityTop, 7, humidityHeight);
      if (humidityFill > 0)
        oled.drawBox(humidityX + 2, humidityTop + humidityHeight - 1 - humidityFill, 3, humidityFill);
      snprintf(buf, sizeof(buf), "%.0f%%", humidity);
      oled.drawStr(91, 63, buf);
    } else {
      oled.setFont(u8g2_font_10x20_tf);
      oled.drawStr(0, 48, "Loading...");
    }
  } else {
    int i = screen - 1;
    Quote& q = quotes[i];
    oled.setFont(u8g2_font_7x13B_tf);
    oled.drawStr(0, 26, SYMBOLS[i].label);
    if (!q.valid) {
      oled.setFont(u8g2_font_10x20_tf);
      oled.drawStr(0, 48, "Waiting");
      oled.drawStr(0, 64, "for data");
      if (q.error) { snprintf(buf, sizeof(buf), "Error %d", q.error); oled.drawStr(70, 64, buf); }
    } else {
      snprintf(buf, sizeof(buf), "%+.2f%%", q.pct);
      oled.setFont(u8g2_font_10x20_tf);
      int pctWidth = oled.getStrWidth(buf);
      oled.drawStr(128 - pctWidth, 42, buf);
      drawPrice(q.price, SYMBOLS[i].cur);
    }
  }
  oled.sendBuffer();
}

void setup() {
  Serial.begin(115200);
  pinMode(BUTTON, INPUT_PULLUP);
  oled.begin();
  buttonTicker.attach_ms(100, checkButton);
  EEPROM.begin(sizeof(Config));
  EEPROM.get(0, cfg);
  WiFi.persistent(false);  // credentials live only in our EEPROM block
  WiFi.setAutoReconnect(true);

  server.on("/", handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/status", handleStatus);
  server.onNotFound([]() {  // captive portal redirect
    if (!portal) { server.send(404, "text/plain", "Not found"); return; }
    server.sendHeader("Location", "http://192.168.4.1/");
    server.send(302);
  });

  if (cfg.magic != MAGIC) {
    runPortal();
  } else {
    WiFi.mode(WIFI_STA);
    WiFi.begin(cfg.ssid, cfg.pass);
    message("Connecting to", cfg.ssid, "Hold FLASH 3s", "to reset WiFi");
    while (!waitForWifi(1000)) {}
  }

  updater.setup(&server, "/update", "admin", cfg.ota);
  server.begin();
  mdnsStarted = MDNS.begin(HOST_NAME);
  if (!mdnsStarted) Serial.println("mDNS startup failed");
  message("Connected", "http://kiosk.local", "OTA: /update");
  uint32_t until = millis() + 6000;
  while (!due(until)) { server.handleClient(); handleReset(); delay(10); }
  lastScreen = millis();
}

void loop() {
  server.handleClient();
  if (mdnsStarted) MDNS.update();
  handleReset();

  static uint32_t lastDraw = 0, lastDownload = 0;
  bool next = due(lastScreen + SCREEN_MS);
  if (next) {
    screen = (screen + 1) % (COUNT + 1);
    lastScreen = millis();
  }
  if (next || due(lastDraw + 1000)) {  // redraw every second so the clock stays current
    lastDraw = millis();
    draw();
  }

  // at most one download every 3 seconds, independent of the screen timing
  if (WiFi.status() == WL_CONNECTED && due(lastDownload + 3000)) {
    lastDownload = millis();
    if (!located && due(nextLocate)) locate();
    else if (located && (!nextWeather || due(nextWeather))) fetchWeather();
    else {
      for (int i = 0; i < COUNT; i++) {
        if (!quotes[i].nextFetch || due(quotes[i].nextFetch)) { fetchQuote(i); break; }
      }
    }
  }
}
