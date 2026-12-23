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
const uint32_t MARKET_REFRESH_MS = 5000;
const uint32_t WEATHER_REFRESH_MS = 15UL * 60 * 1000;
const uint32_t RETRY_MS = 60UL * 1000;
const int MAX_TICKERS = 20;
const size_t TICKER_LIST_SIZE = 420;

// Ticker codes are stored raw and URL-encoded only when making a request.
struct Symbol { char label[25]; char code[24]; char cur[8]; };
const Symbol DEFAULT_TICKERS[] = {
  {"NIFTY 50", "^NSEI", "INR"},       {"NIFTY 500", "^CRSLDX", "INR"},
  {"BRENT", "BZ=F", "$"},             {"GOLD /oz", "GC=F", "$"},
  {"NASDAQ", "^IXIC", "$"},           {"S&P 500", "^GSPC", "$"},
  {"FTSE 100", "^FTSE", "\xC2\xA3"},  {"HANG SENG", "^HSI", "HK$"},
  {"BANKNIFTY", "^NSEBANK", "INR"},   {"US 10Y %", "^TNX", ""}
};
// ============================================
const int DEFAULT_TICKER_COUNT = sizeof(DEFAULT_TICKERS) / sizeof(DEFAULT_TICKERS[0]);
const int BUTTON = 0;  // FLASH button (GPIO0)
Symbol tickers[MAX_TICKERS];
int tickerCount = 0;

struct Quote {
  bool valid = false;
  float price = 0, pct = 0;
  uint32_t nextFetch = 0;
  int error = 0;
} quotes[MAX_TICKERS];

struct Config {
  uint32_t magic;
  char ssid[33];
  char pass[65];
  char ota[33];
  char tickerList[TICKER_LIST_SIZE];
} cfg;
const uint32_t MAGIC_V1 = 0x4B494F31;
const uint32_t MAGIC = 0x4B494F32;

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
int screen = 0;  // 0 = temperature, 1..tickerCount = selected tickers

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

bool validTicker(const char* symbol) {
  size_t length = strlen(symbol);
  if (!length || length > 20) return false;
  for (size_t i = 0; i < length; i++) {
    char c = symbol[i];
    if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
          (c >= '0' && c <= '9') || c == '^' || c == '.' ||
          c == '-' || c == '=' || c == '&' || c == '_')) return false;
  }
  return true;
}

void loadDefaultTickers() {
  tickerCount = DEFAULT_TICKER_COUNT;
  for (int i = 0; i < tickerCount; i++) tickers[i] = DEFAULT_TICKERS[i];
}

void setDefaultTickerList() {
  String list;
  for (int i = 0; i < DEFAULT_TICKER_COUNT; i++) {
    if (i) list += ',';
    list += DEFAULT_TICKERS[i].code;
  }
  strlcpy(cfg.tickerList, list.c_str(), sizeof(cfg.tickerList));
}

bool loadTickerList(const char* list) {
  char copy[TICKER_LIST_SIZE];
  strlcpy(copy, list, sizeof(copy));
  tickerCount = 0;
  for (char* token = strtok(copy, ","); token; token = strtok(nullptr, ",")) {
    if (!validTicker(token) || tickerCount == MAX_TICKERS) continue;
    int i = tickerCount++;
    memset(&tickers[i], 0, sizeof(tickers[i]));
    strlcpy(tickers[i].label, token, sizeof(tickers[i].label));
    strlcpy(tickers[i].code, token, sizeof(tickers[i].code));
    for (int j = 0; j < DEFAULT_TICKER_COUNT; j++) {
      if (!strcmp(token, DEFAULT_TICKERS[j].code)) {
        tickers[i] = DEFAULT_TICKERS[j];
        break;
      }
    }
  }
  if (tickerCount) return true;
  loadDefaultTickers();
  return false;
}

bool saveTickerList(const String& list) {
  if (!list.length() || list.length() >= sizeof(cfg.tickerList)) return false;
  char copy[TICKER_LIST_SIZE];
  strlcpy(copy, list.c_str(), sizeof(copy));
  Symbol chosen[MAX_TICKERS] = {};
  int count = 0;
  for (char* token = strtok(copy, ","); token; token = strtok(nullptr, ",")) {
    if (!validTicker(token) || count == MAX_TICKERS) return false;
    for (int i = 0; i < count; i++) {
      if (!strcmp(token, chosen[i].code)) return false;
    }
    strlcpy(chosen[count].label, token, sizeof(chosen[count].label));
    strlcpy(chosen[count].code, token, sizeof(chosen[count].code));
    for (int i = 0; i < DEFAULT_TICKER_COUNT; i++) {
      if (!strcmp(token, DEFAULT_TICKERS[i].code)) {
        chosen[count] = DEFAULT_TICKERS[i];
        break;
      }
    }
    count++;
  }
  if (!count) return false;
  memcpy(tickers, chosen, count * sizeof(Symbol));
  tickerCount = count;
  strlcpy(cfg.tickerList, list.c_str(), sizeof(cfg.tickerList));
  return true;
}

String urlEncode(const char* value) {
  String encoded;
  const char* hex = "0123456789ABCDEF";
  while (*value) {
    uint8_t c = (uint8_t)*value++;
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
      encoded += (char)c;
    } else {
      encoded += '%';
      encoded += hex[c >> 4];
      encoded += hex[c & 0x0F];
    }
  }
  return encoded;
}

const char PAGE[] PROGMEM = R"HTML(<!doctype html><html><head>
<meta name="viewport" content="width=device-width,initial-scale=1">
<meta name="theme-color" content="#101827"><title>Kiosk setup</title>
<style>
:root{color-scheme:dark;font:16px system-ui,sans-serif;background:#101827;color:#e8eef8}
*{box-sizing:border-box}body{max-width:520px;margin:0 auto;padding:28px 18px}
.card{background:#1b2738;border:1px solid #33445d;border-radius:18px;padding:24px}
h1{font-size:1.55rem;margin:0 0 8px}.muted{color:#a9b7ca;margin:0 0 22px}
label{display:block;font-size:.9rem;font-weight:650;margin:15px 0 6px}
input,button{width:100%;border-radius:10px;padding:12px;border:1px solid #465a76;font:inherit}
input{background:#111b2a;color:#f7f9fc}button{margin-top:20px;background:#72e0bd;color:#092019;border:0;font-weight:750}
small{display:block;color:#a9b7ca;margin-top:7px}
</style></head><body><main class="card"><h1>Connect your kiosk</h1>
<p class="muted">Join your 2.4 GHz Wi-Fi network to bring the display online.</p>
<form method="post" action="/save">
<label for="ssid">Wi-Fi network</label><input id="ssid" name="ssid" maxlength="32" required autocomplete="off">
<label for="pass">Wi-Fi password</label><input id="pass" name="pass" type="password" maxlength="64" autocomplete="new-password">
<label for="ota">Firmware update password</label><input id="ota" name="ota" type="password" minlength="6" maxlength="32" required autocomplete="new-password">
<small>Use this password to authorize firmware updates.</small>
<button>Connect kiosk</button></form></main></body></html>)HTML";

const char SETTINGS_PAGE[] PROGMEM = R"HTML(<!doctype html><html><head>
<meta name="viewport" content="width=device-width,initial-scale=1">
<meta name="theme-color" content="#101827"><title>Kiosk settings</title>
<style>
:root{color-scheme:dark;font:16px system-ui,sans-serif;background:#101827;color:#e8eef8}
*{box-sizing:border-box}body{max-width:760px;margin:0 auto;padding:28px 18px}
.top{display:flex;justify-content:space-between;align-items:center;gap:16px;margin-bottom:20px}
h1{font-size:1.7rem;margin:0}.muted{color:#a9b7ca}.card{background:#1b2738;border:1px solid #33445d;border-radius:18px;padding:22px;margin:14px 0}
input,button{border-radius:10px;padding:12px;border:1px solid #465a76;font:inherit}
input{background:#111b2a;color:#f7f9fc;width:100%}button,.link{display:inline-block;background:#72e0bd;color:#092019;border:0;font-weight:700;text-decoration:none;cursor:pointer}
button{margin-top:12px}.link{padding:10px 14px;border-radius:10px}
.row{display:flex;gap:10px}.row input{min-width:0}.row button{margin:0;white-space:nowrap}
#results{width:100%;min-height:150px;margin-top:12px;background:#111b2a;color:#e8eef8;border:1px solid #465a76;border-radius:10px;padding:8px}
.picked{display:flex;flex-wrap:wrap;gap:8px;margin:14px 0}.chip{background:#26384f;border:1px solid #405671;border-radius:999px;padding:7px 10px}
.chip button{margin:0 0 0 7px;padding:1px 6px;border:0;color:#e8eef8;background:#405671}
.hint{font-size:.9rem;color:#a9b7ca}.error{color:#ff9c9c;min-height:1.2em}
@media(max-width:500px){.top{align-items:flex-start;flex-direction:column}.row{flex-direction:column}.row button{width:100%}}
</style></head><body><header class="top"><div><h1>Kiosk settings</h1><div class="muted">Choose the markets shown on your display.</div></div><a class="link" href="/update">Firmware update</a></header>
<section class="card"><h2>Market tickers</h2><p class="hint">Search Yahoo Finance and add up to 16 symbols. The displayed ticker refreshes every 5 seconds.</p>
<form method="post" action="/settings" id="settings">
<label for="search">Find a ticker</label><div class="row"><input id="search" type="search" placeholder="Company name or symbol" autocomplete="off"><button type="button" id="searchButton">Search</button></div>
<label for="results">Search results</label><select id="results" size="5"><option disabled>Search to find available tickers</option></select>
<button type="button" id="addButton">Add selected result</button><p class="error" id="error"></p>
<h3>Selected tickers <span id="count"></span></h3><div class="picked" id="picked"></div>
<input type="hidden" name="tickers" id="tickers" value="@@TICKERS@@">
<button type="submit">Save settings</button></form></section>
<p class="muted">Open this page any time at <strong>http://kiosk.local</strong>.</p>
<script>
const search=document.querySelector('#search'),results=document.querySelector('#results'),picked=document.querySelector('#picked'),hidden=document.querySelector('#tickers'),error=document.querySelector('#error'),count=document.querySelector('#count');
let selected=hidden.value?hidden.value.split(',').filter(Boolean):[];
function render(){picked.replaceChildren();selected.forEach(symbol=>{const chip=document.createElement('span');chip.className='chip';chip.append(document.createTextNode(symbol));const remove=document.createElement('button');remove.type='button';remove.textContent='×';remove.setAttribute('aria-label','Remove '+symbol);remove.onclick=()=>{selected=selected.filter(item=>item!==symbol);render()};chip.append(remove);picked.append(chip)});hidden.value=selected.join(',');count.textContent='('+selected.length+'/16)'}
async function doSearch(){const query=search.value.trim();if(!query)return;error.textContent='Searching…';results.replaceChildren();try{const response=await fetch('/ticker-search?q='+encodeURIComponent(query));if(!response.ok)throw new Error('Search unavailable ('+response.status+')');const data=await response.json();if(!data.length){results.add(new Option('No matching tickers',''));}data.forEach(item=>{if(!selected.includes(item.symbol))results.add(new Option(item.symbol+' — '+item.name+' ('+item.exchange+')',item.symbol))});error.textContent=data.length?'':'No results. Try another search.'}catch(e){error.textContent=e.message}}
document.querySelector('#searchButton').onclick=doSearch;search.addEventListener('keydown',e=>{if(e.key==='Enter'){e.preventDefault();doSearch()}});
document.querySelector('#addButton').onclick=()=>{const symbol=results.value;if(!symbol)return;if(selected.length>=16){error.textContent='You can select up to 16 tickers.';return}if(!selected.includes(symbol))selected.push(symbol);render();error.textContent=''};
render();
</script></body></html>)HTML";

void handleRoot() {
  if (portal) server.send_P(200, "text/html", PAGE);
  else {
    String page = FPSTR(SETTINGS_PAGE);
    String savedTickers = cfg.tickerList;
    savedTickers.replace("&", "&amp;");
    page.replace("@@TICKERS@@", savedTickers);
    server.send(200, "text/html; charset=utf-8", page);
  }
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
    "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
    "<meta http-equiv='refresh' content='3'><meta name='theme-color' content='#101827'><title>Connecting kiosk</title>"
    "<style>:root{color-scheme:dark;font:16px system-ui;background:#101827;color:#e8eef8}body{max-width:520px;margin:12vh auto;padding:18px}"
    "main{background:#1b2738;border:1px solid #33445d;border-radius:18px;padding:26px}h1{font-size:1.5rem}"
    "p{color:#a9b7ca}a{color:#72e0bd}</style></head><body><main><h1>" + portalStatus +
    "</h1><p>Check the kiosk display. This page will update automatically.</p><a href='/'>Return to setup</a></main></body></html>");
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

void handleTickerSearch() {
  String query = server.arg("q");
  if (query.length() == 0 || query.length() > 64) {
    server.send(400, "application/json", "{\"error\":\"Enter a search term.\"}");
    return;
  }

  BearSSL::WiFiClientSecure client;
  client.setInsecure();
  JsonDocument filter, doc, response;
  filter["quotes"][0]["symbol"] = true;
  filter["quotes"][0]["shortname"] = true;
  filter["quotes"][0]["longname"] = true;
  filter["quotes"][0]["exchange"] = true;
  int code;
  String url = "https://query1.finance.yahoo.com/v1/finance/search?q=" +
               urlEncode(query.c_str()) + "&quotesCount=12&newsCount=0";
  if (!httpGetJson(client, url, doc, &filter, code)) {
    server.send(502, "application/json", "{\"error\":\"Ticker search is temporarily unavailable.\"}");
    return;
  }

  JsonArray matches = response.to<JsonArray>();
  for (JsonObject quote : doc["quotes"].as<JsonArray>()) {
    const char* symbol = quote["symbol"] | "";
    if (!validTicker(symbol)) continue;
    JsonObject item = matches.add<JsonObject>();
    item["symbol"] = symbol;
    item["name"] = quote["shortname"] | (quote["longname"] | symbol);
    item["exchange"] = quote["exchange"] | "";
  }
  String body;
  serializeJson(response, body);
  server.send(200, "application/json; charset=utf-8", body);
}

void handleSettingsSave() {
  if (portal) { server.send(404, "text/plain", "Not found"); return; }
  char previousList[TICKER_LIST_SIZE];
  strlcpy(previousList, cfg.tickerList, sizeof(previousList));
  if (!saveTickerList(server.arg("tickers"))) {
    server.send(400, "text/plain", "Choose between 1 and 16 valid, unique ticker symbols.");
    return;
  }
  EEPROM.put(0, cfg);
  if (!EEPROM.commit()) {
    strlcpy(cfg.tickerList, previousList, sizeof(cfg.tickerList));
    loadTickerList(cfg.tickerList);
    EEPROM.put(0, cfg);
    server.send(500, "text/plain", "Settings could not be saved. Please try again.");
    return;
  }
  for (int i = 0; i < MAX_TICKERS; i++) quotes[i] = Quote();
  screen = 0;
  server.sendHeader("Location", "/");
  server.send(303);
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
               urlEncode(tickers[i].code) + "?range=1mo&interval=1d";
  bool ok = httpGetJson(client, url, doc, &filter, q.error);
  JsonObject r = doc["chart"]["result"][0];
  float price = r["meta"]["regularMarketPrice"] | 0.0f;
  if (!ok || price <= 0) {
    Serial.printf("%s failed: %d, heap %u\n", tickers[i].label, q.error, ESP.getFreeHeap());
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
    oled.setFont(u8g2_font_10x20_tf);                  // bigger name
    if (oled.getStrWidth(tickers[i].label) > 128)
      oled.setFont(u8g2_font_7x13B_tf);                // long names stay smaller
    oled.drawStr(0, 27, tickers[i].label);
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
      drawPrice(q.price, tickers[i].cur);
    }
  }
  oled.sendBuffer();
}

// boot logo: rising bars with the product name
void showLogo() {
  const char* name = "MARKET KIOSK";                   // change the name here
  oled.clearBuffer();
  oled.drawBox(34, 30, 10, 10);
  oled.drawBox(48, 24, 10, 16);
  oled.drawBox(62, 28, 10, 12);
  oled.drawBox(76, 12, 10, 28);
  oled.setFont(u8g2_font_7x13B_tf);
  oled.drawStr((128 - oled.getStrWidth(name)) / 2, 57, name);
  oled.sendBuffer();
}

void setup() {
  Serial.begin(115200);
  pinMode(BUTTON, INPUT_PULLUP);
  oled.begin();
  showLogo();
  delay(2500);
  buttonTicker.attach_ms(100, checkButton);
  EEPROM.begin(sizeof(Config));
  EEPROM.get(0, cfg);
  if (cfg.magic == MAGIC_V1) {
    cfg.magic = MAGIC;
    cfg.tickerList[0] = '\0';
  }
  if (cfg.magic == MAGIC) loadTickerList(cfg.tickerList);
  else loadDefaultTickers();
  WiFi.persistent(false);  // credentials live only in our EEPROM block
  WiFi.setAutoReconnect(true);

  server.on("/", handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/settings", HTTP_POST, handleSettingsSave);
  server.on("/ticker-search", HTTP_GET, handleTickerSearch);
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

  if (!loadTickerList(cfg.tickerList)) {
    setDefaultTickerList();
    loadTickerList(cfg.tickerList);
    EEPROM.put(0, cfg);
    if (!EEPROM.commit()) Serial.println("Could not save default ticker settings");
  }

  updater.setup(&server, "/update", "admin", cfg.ota);
  server.begin();
  mdnsStarted = MDNS.begin(HOST_NAME);
  if (!mdnsStarted) Serial.println("mDNS startup failed");
  message("Connected", "http://kiosk.local",
          String("IP: ") + WiFi.localIP().toString(), "OTA: /update");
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
    screen = (screen + 1) % (tickerCount + 1);
    lastScreen = millis();
    if (screen > 0) quotes[screen - 1].nextFetch = 0;
  }
  if (next || due(lastDraw + 1000)) {  // redraw every second so the clock stays current
    lastDraw = millis();
    draw();
  }

  // Keep requests sequential while servicing each due data source on its own timer.
  if (WiFi.status() == WL_CONNECTED && due(lastDownload + 1000)) {
    lastDownload = millis();
    if (!located && due(nextLocate)) locate();
    else if (located && (!nextWeather || due(nextWeather))) fetchWeather();
    else if (screen > 0) {
      int i = screen - 1;
      if (!quotes[i].nextFetch || due(quotes[i].nextFetch)) fetchQuote(i);
    }
  }
}
