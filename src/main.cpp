// PriceTV: standalone Bitcoin + gold price display for the GeekMagic
// SmallTV-Ultra (ESP8266, ST7789 240x240).
//
// - Reuses the Wi-Fi network saved by the stock firmware; if that fails it
//   opens a "PriceTV-Setup" hotspot where you pick the network yourself.
// - Every 60 s: BTC (CoinGecko) and gold spot XAU/USD (gold-api.com);
//   24h change for gold comes from PAX Gold (tracks 1 oz of gold).
// - Web page at http://<ip>/ : prices, brightness, and /update to flash a
//   new firmware (including the stock GeekMagic .bin to roll back).

#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <ESP8266HTTPUpdateServer.h>
#include <ESP8266HTTPClient.h>
#include <ESP8266mDNS.h>
#include <ArduinoOTA.h>
#include <WiFiClientSecureBearSSL.h>
#include <WiFiManager.h>
#include <ArduinoJson.h>
#include <EEPROM.h>
#include <TFT_eSPI.h>
#include <time.h>

#define FW_VERSION "PriceTV 1.0"
#define TZ_INFO "ICT-7"              // Asia/Bangkok
#define BACKLIGHT_PIN 5              // active low
#define FETCH_INTERVAL_MS 60000UL

TFT_eSPI tft;
ESP8266WebServer server(80);
ESP8266HTTPUpdateServer updater;

// Colours (RGB565)
static const uint16_t C_BG    = tft.color565(10, 12, 18);
static const uint16_t C_BTC   = tft.color565(247, 147, 26);
static const uint16_t C_GOLD  = tft.color565(255, 200, 60);
static const uint16_t C_UP    = tft.color565(40, 200, 110);
static const uint16_t C_DOWN  = tft.color565(235, 70, 70);
static const uint16_t C_MUTED = tft.color565(140, 145, 160);
static const uint16_t C_WHITE = tft.color565(240, 240, 245);
static const uint16_t C_LINE  = tft.color565(45, 50, 62);

struct Quote { float price = NAN; float chg = NAN; };
Quote btc, gold;
time_t lastOk = 0;
unsigned long lastFetch = 0;
bool firstFetch = true;
uint8_t brightness = 80;  // percent

// ---------- backlight ----------
void setBacklight(uint8_t pct) {
  pct = constrain(pct, 0, 100);
  analogWrite(BACKLIGHT_PIN, 1023 - (1023 * pct) / 100);  // inverted
}
void loadSettings() {
  EEPROM.begin(16);
  if (EEPROM.read(0) == 0xA5) brightness = EEPROM.read(1);
}
void saveSettings() {
  EEPROM.write(0, 0xA5);
  EEPROM.write(1, brightness);
  EEPROM.commit();
}

// ---------- formatting ----------
String money(float v) {
  if (isnan(v)) return "--";
  bool cents = v < 1000;
  long whole = (long)v;
  String s = String(whole);
  String out;
  int n = s.length();
  for (int i = 0; i < n; i++) {
    out += s[i];
    int left = n - 1 - i;
    if (left > 0 && left % 3 == 0) out += ',';
  }
  if (cents) {
    int c = (int)roundf((v - whole) * 100);
    out += '.';
    if (c < 10) out += '0';
    out += String(c);
  }
  return "$" + out;
}

// ---------- drawing ----------
void drawStatic() {
  tft.fillScreen(C_BG);
  tft.setTextDatum(TL_DATUM);
  tft.setFreeFont(&FreeSansBold12pt7b);
  tft.setTextColor(C_BTC);
  tft.drawString("BITCOIN", 14, 10);
  tft.setTextColor(C_GOLD);
  tft.drawString("GOLD", 14, 124);
  tft.setFreeFont(&FreeSans9pt7b);
  tft.setTextColor(C_MUTED);
  tft.setTextDatum(TR_DATUM);
  tft.drawString("BTC/USD", 228, 14);
  tft.drawString("XAU/USD oz", 228, 128);
  tft.drawFastHLine(14, 117, 212, C_LINE);
}

void drawQuote(int y, const Quote &q) {
  // price
  tft.fillRect(0, y + 28, 240, 50, C_BG);
  String p = money(q.price);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(C_WHITE);
  tft.setFreeFont(&FreeSansBold24pt7b);
  if (tft.textWidth(p) > 214) tft.setFreeFont(&FreeSansBold18pt7b);
  tft.drawString(p, 12, y + 32);
  // 24h change
  tft.fillRect(0, y + 80, 240, 24, C_BG);
  if (!isnan(q.chg)) {
    uint16_t c = q.chg >= 0 ? C_UP : C_DOWN;
    int ty = y + 86;
    if (q.chg >= 0) tft.fillTriangle(14, ty + 11, 26, ty + 11, 20, ty + 1, c);
    else            tft.fillTriangle(14, ty + 1, 26, ty + 1, 20, ty + 11, c);
    char buf[24];
    snprintf(buf, sizeof(buf), "%+.2f%%  24h", q.chg);
    tft.setFreeFont(&FreeSansBold9pt7b);
    tft.setTextColor(c);
    tft.drawString(buf, 32, y + 84);
  }
}

void drawStatus(const String &msg, uint16_t color) {
  tft.fillRect(0, 222, 240, 18, C_BG);
  tft.setTextFont(1);  // small built-in font
  tft.setTextSize(1);
  tft.setTextDatum(BC_DATUM);
  tft.setTextColor(color, C_BG);
  tft.drawString(msg, 120, 236);
}

void drawFooter(bool ok) {
  char buf[48];
  if (lastOk) {
    struct tm t;
    localtime_r(&lastOk, &t);
    if (t.tm_year > 120)
      strftime(buf, sizeof(buf), ok ? "Updated %d %b %H:%M" : "Offline - last %H:%M", &t);
    else
      snprintf(buf, sizeof(buf), ok ? "Updated" : "Offline");
  } else {
    snprintf(buf, sizeof(buf), "Loading prices...");
  }
  drawStatus(buf, ok ? C_MUTED : C_DOWN);
}

void drawMessage(const String &l1, const String &l2, const String &l3) {
  tft.fillScreen(C_BG);
  tft.setTextDatum(MC_DATUM);
  tft.setFreeFont(&FreeSansBold12pt7b);
  tft.setTextColor(C_GOLD);
  tft.drawString(l1, 120, 80);
  tft.setFreeFont(&FreeSans9pt7b);
  tft.setTextColor(C_WHITE);
  tft.drawString(l2, 120, 125);
  tft.setTextColor(C_MUTED);
  tft.drawString(l3, 120, 155);
}

// ---------- fetching ----------
bool httpsGet(const String &url, String &body) {
  std::unique_ptr<BearSSL::WiFiClientSecure> client(new BearSSL::WiFiClientSecure);
  client->setInsecure();  // public price data only; no secrets sent
  client->setBufferSizes(16384, 1024);
  HTTPClient http;
  http.setTimeout(12000);
  if (!http.begin(*client, url)) return false;
  http.setUserAgent("PriceTV/1.0");
  int code = http.GET();
  bool ok = code == HTTP_CODE_OK;
  if (ok) body = http.getString();
  else Serial.printf("GET %s -> %d\n", url.c_str(), code);
  http.end();
  return ok;
}

bool fetchPrices() {
  bool ok = false;
  String body;
  if (httpsGet("https://api.coingecko.com/api/v3/simple/price?ids=bitcoin,pax-gold"
               "&vs_currencies=usd&include_24hr_change=true", body)) {
    JsonDocument doc;
    if (!deserializeJson(doc, body)) {
      if (doc["bitcoin"]["usd"].is<float>()) {
        btc.price = doc["bitcoin"]["usd"];
        btc.chg = doc["bitcoin"]["usd_24h_change"] | NAN;
        ok = true;
      }
      if (doc["pax-gold"]["usd"].is<float>()) {
        gold.chg = doc["pax-gold"]["usd_24h_change"] | NAN;
        gold.price = doc["pax-gold"]["usd"];  // fallback if spot fails
      }
    }
  }
  body = "";
  if (httpsGet("https://api.gold-api.com/price/XAU", body)) {
    JsonDocument doc;
    if (!deserializeJson(doc, body) && doc["price"].is<float>()) {
      gold.price = doc["price"];
      ok = true;
    }
  }
  if (ok) lastOk = time(nullptr);
  return ok;
}

void refresh() {
  bool ok = WiFi.status() == WL_CONNECTED && fetchPrices();
  if (firstFetch && !isnan(btc.price)) firstFetch = false;
  drawQuote(10, btc);
  drawQuote(124, gold);
  drawFooter(ok);
  Serial.printf("BTC %.0f  Gold %.2f  heap %u\n", btc.price, gold.price, ESP.getFreeHeap());
}

// ---------- web ----------
void handleRoot() {
  String h = F("<!doctype html><meta name=viewport content='width=device-width'>"
               "<title>PriceTV</title><body style='font-family:sans-serif;max-width:420px;margin:2em auto'>"
               "<h2>PriceTV</h2>");
  h += "<p>Bitcoin: <b>" + money(btc.price) + "</b> (" + String(btc.chg, 2) + "% 24h)<br>";
  h += "Gold: <b>" + money(gold.price) + "</b>/oz (" + String(gold.chg, 2) + "% 24h)</p>";
  h += "<form action=/set>Brightness: <input type=range name=brt min=5 max=100 value=" +
       String(brightness) + " onchange='this.form.submit()'></form>";
  h += F("<p><a href=/update>Firmware update</a> (upload a .bin; the stock GeekMagic "
         "Ultra .bin restores the original firmware)</p>");
  h += "<p style='color:#888'>" FW_VERSION " &middot; free heap " + String(ESP.getFreeHeap()) + "</p>";
  server.send(200, "text/html", h);
}

void handleSet() {
  if (server.hasArg("brt")) {
    brightness = constrain(server.arg("brt").toInt(), 5, 100);
    setBacklight(brightness);
    saveSettings();
  }
  server.sendHeader("Location", "/");
  server.send(303);
}

void handleJson() {
  String j = "{\"btc\":" + String(btc.price, 2) + ",\"btc_chg\":" + String(btc.chg, 2) +
             ",\"gold\":" + String(gold.price, 2) + ",\"gold_chg\":" + String(gold.chg, 2) +
             ",\"fw\":\"" FW_VERSION "\"}";
  server.send(200, "application/json", j);
}

// ---------- setup / loop ----------
void setup() {
  Serial.begin(115200);
  analogWriteRange(1023);
  analogWriteFreq(1000);
  pinMode(BACKLIGHT_PIN, OUTPUT);
  digitalWrite(BACKLIGHT_PIN, HIGH);  // off while initialising
  loadSettings();

  tft.init();
  tft.setRotation(0);
  drawMessage("PriceTV", "Connecting to Wi-Fi...", FW_VERSION);
  setBacklight(brightness);

  WiFi.mode(WIFI_STA);
  WiFi.hostname("pricetv");
  WiFiManager wm;
  wm.setConnectTimeout(20);
  wm.setConfigPortalTimeout(600);
  wm.setAPCallback([](WiFiManager *) {
    drawMessage("Wi-Fi setup", "Join hotspot PriceTV-Setup", "then open 192.168.4.1");
  });
  if (!wm.autoConnect("PriceTV-Setup")) {
    drawMessage("Wi-Fi failed", "Restarting...", "");
    delay(2000);
    ESP.restart();
  }

  configTime(TZ_INFO, "pool.ntp.org", "time.google.com");
  MDNS.begin("pricetv");
  ArduinoOTA.setHostname("pricetv");
  ArduinoOTA.onStart([]() { drawMessage("Updating...", "Do not unplug", ""); });
  ArduinoOTA.begin();

  updater.setup(&server);  // GET/POST /update
  server.on("/", handleRoot);
  server.on("/set", handleSet);
  server.on("/prices.json", handleJson);
  server.begin();
  MDNS.addService("http", "tcp", 80);

  drawMessage("PriceTV", "IP " + WiFi.localIP().toString(), "Loading prices...");
  delay(2500);
  // give NTP a moment so the first timestamp is right
  for (int i = 0; i < 20 && time(nullptr) < 1700000000; i++) delay(250);
  drawStatic();
  refresh();
  lastFetch = millis();
}

void loop() {
  server.handleClient();
  ArduinoOTA.handle();
  MDNS.update();
  unsigned long interval = firstFetch ? 15000UL : FETCH_INTERVAL_MS;
  if (millis() - lastFetch >= interval) {
    lastFetch = millis();
    refresh();
  }
}
