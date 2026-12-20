// AssetPriceTv: standalone crypto, metals and stock index display for the GeekMagic
// SmallTV-Ultra and JUZIPi SD PRO (ESP8266, ST7789 240x240).
//
// - Reuses the saved Wi-Fi network; if that fails it opens an
//   "AssetPriceTv-Setup" hotspot where you pick the network yourself.
// - Crypto prices: CoinGecko. Metals: gold-api.com spot prices; the 24h change
//   for gold/silver comes from tokens that track them (PAXG, KAG). Indices:
//   Yahoo Finance, with the change since the previous close.
// - Web page at http://<ip>/ (web/index.html) with Content, Settings, Network
//   and Firmware update menus; firmware is uploaded to /update. Everything but
//   the prices needs the password, which is the name of the Wi-Fi network and
//   is shown on the screen at boot.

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
#include <coredecls.h>  // settimeofday_cb
#include <sntp.h>       // sntp_servermode_dhcp
#include "web_index.h"  // generated from web/index.html by embed_web.py

#define APP_NAME "AssetPriceTv"
#define APP_VERSION "2.4.0"
#define WEB_USER "admin"  // the web page fills this in; only /update asks for it
#define SETUP_AP APP_NAME "-Setup"
#define DEFAULT_TIMEZONE (7 * 60)    // minutes east of GMT
#define DEFAULT_NTP "pool.ntp.org"
#define BACKUP_NTP "time.google.com"  // only used along with the default server
#define BACKLIGHT_PIN 5              // active low
#define FETCH_INTERVAL_MS 60000UL
#define RETRY_INTERVAL_MS 15000UL
#define WIFI_TRY_MS 20000UL

TFT_eSPI tft;
char hostName[24];  // "assetpricetv-" and the chip ID, so each device has its own
ESP8266WebServer server(80);
ESP8266HTTPUpdateServer updater;

constexpr uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) {
  return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3);
}

// ---------- assets ----------
// The position in this table is what Settings::order saves, so only ever
// append to it.
enum Kind : uint8_t { CRYPTO, METAL, INDEX };
static const char *const KIND_NAMES[] = {"crypto", "metal", "index"};
struct Asset {
  Kind kind;
  const char *symbol;
  const char *name;
  const char *unit;
  const char *coinId;   // CoinGecko id: the price for crypto, 24h change for metals
  const char *quoteId;  // gold-api.com symbol (metals) or Yahoo symbol (indices)
  uint16_t color;
};
static const Asset ASSETS[] = {
    {CRYPTO, "BTC", "Bitcoin", "BTC/USD", "bitcoin", nullptr, rgb(255, 140, 0)},
    {METAL, "XAU", "Gold", "USD/oz", "pax-gold", "XAU", rgb(255, 205, 40)},
    {CRYPTO, "ETH", "Ethereum", "ETH/USD", "ethereum", nullptr, rgb(135, 145, 255)},
    {CRYPTO, "BNB", "BNB", "BNB/USD", "binancecoin", nullptr, rgb(255, 240, 140)},
    {CRYPTO, "SOL", "Solana", "SOL/USD", "solana", nullptr, rgb(175, 85, 255)},
    {CRYPTO, "XRP", "XRP", "XRP/USD", "ripple", nullptr, rgb(140, 210, 255)},
    {CRYPTO, "ADA", "Cardano", "ADA/USD", "cardano", nullptr, rgb(40, 110, 255)},
    {CRYPTO, "DOGE", "Dogecoin", "DOGE/USD", "dogecoin", nullptr, rgb(205, 165, 110)},
    {CRYPTO, "TRX", "TRON", "TRX/USD", "tron", nullptr, rgb(255, 50, 110)},
    {CRYPTO, "LINK", "Chainlink", "LINK/USD", "chainlink", nullptr, rgb(75, 165, 255)},
    {METAL, "XAG", "Silver", "USD/oz", "kinesis-silver", "XAG", rgb(200, 205, 215)},
    {METAL, "XPT", "Platinum", "USD/oz", nullptr, "XPT", rgb(130, 200, 185)},
    {METAL, "XPD", "Palladium", "USD/oz", nullptr, "XPD", rgb(215, 145, 190)},
    {METAL, "HG", "Copper", "USD/lb", nullptr, "HG", rgb(215, 105, 60)},
    {INDEX, "NDX", "Nasdaq 100", "Index", nullptr, "%5ENDX", rgb(0, 205, 225)},
    {INDEX, "DJI", "Dow Jones", "Index", nullptr, "%5EDJI", rgb(255, 110, 230)},
    {INDEX, "SET", "SET Index", "Index", nullptr, "%5ESET.BK", rgb(190, 230, 50)},
};
constexpr uint8_t ASSET_COUNT = sizeof(ASSETS) / sizeof(ASSETS[0]);
constexpr uint8_t MAX_ASSETS = 24;  // room in the saved settings
static_assert(ASSET_COUNT <= MAX_ASSETS, "Settings::order is too small");

struct Quote { float price = NAN; float chg = NAN; };
Quote quotes[ASSET_COUNT];

// ---------- colours ----------
enum TextColor : uint8_t { TEXT_COLOR, TEXT_GREEN, TEXT_WHITE, TEXT_COUNT };
enum Background : uint8_t { BG_DARK, BG_LIGHT, BG_GREEN, BG_COUNT };

struct Palette {
  uint16_t bg, text, muted, line, up, down;
  uint16_t label;  // 0 = use each asset's own colour
};
static const Palette BACKGROUNDS[BG_COUNT] = {
    {rgb(0, 0, 0), rgb(240, 240, 245), rgb(140, 145, 160), rgb(45, 50, 62),
     rgb(40, 200, 110), rgb(235, 70, 70), 0},
    {rgb(245, 246, 248), rgb(20, 22, 30), rgb(95, 100, 115), rgb(205, 208, 216),
     rgb(0, 135, 70), rgb(205, 30, 40), 0},
    {rgb(0, 70, 38), rgb(240, 250, 240), rgb(165, 205, 180), rgb(40, 115, 75),
     rgb(110, 255, 160), rgb(255, 170, 160), 0},
};
// Green text needs a different shade on each background to stay readable.
static const uint16_t GREEN_TEXT[BG_COUNT] = {rgb(70, 255, 120), rgb(0, 110, 50), rgb(140, 255, 170)};

// White text would disappear on the light background.
bool colorsValid(uint8_t text, uint8_t bg) {
  return text < TEXT_COUNT && bg < BG_COUNT && !(text == TEXT_WHITE && bg == BG_LIGHT);
}

// Mixes two RGB565 colours; pct is the share of b.
uint16_t mix(uint16_t a, uint16_t b, uint8_t pct) {
  auto part = [&](uint8_t shift, uint16_t mask) -> uint16_t {
    int x = (a >> shift) & mask, y = (b >> shift) & mask;
    return (uint16_t)(x + (y - x) * pct / 100) << shift;
  };
  return part(11, 31) | part(5, 63) | part(0, 31);
}
float luminance(uint16_t c) {
  float r = ((c >> 11) & 31) / 31.0f, g = ((c >> 5) & 63) / 63.0f, b = (c & 31) / 31.0f;
  return 0.2126f * r * r + 0.7152f * g * g + 0.0722f * b * b;
}
// Moves a colour towards the text colour until it stands out from the background.
uint16_t readable(uint16_t c, const Palette &p) {
  float bg = luminance(p.bg);
  for (uint8_t pct = 0; pct < 100; pct += 10) {
    uint16_t m = mix(c, p.text, pct);
    float l = luminance(m);
    if ((max(l, bg) + 0.05f) / (min(l, bg) + 0.05f) >= 3.5f) return m;
  }
  return p.text;
}

// ---------- settings ----------
#define SETTINGS_MAGIC 0xA9
#define SETTINGS_MAGIC_V4 0xA8  // AssetPriceTv 2.2: ends before timezone
#define SETTINGS_MAGIC_V3 0xA7  // AssetPriceTv 2.1: one theme instead of three options
#define SETTINGS_MAGIC_V2 0xA6  // AssetPriceTv 2.0: assets as a bit mask, no order
#define SETTINGS_MAGIC_V1 0xA5  // PriceTV 1.0: magic byte, then brightness
struct Settings {
  uint8_t magic;
  uint8_t textColor;
  uint8_t background;
  uint8_t perPage;          // assets per screen, 1-4
  uint8_t brightness;       // percent
  uint8_t nightBrightness;  // percent, 0 = screen off
  uint16_t interval;        // seconds per screen
  uint16_t nightStart;      // minutes after midnight
  uint16_t nightEnd;
  uint8_t nightOn;
  uint8_t count;              // assets on display
  uint8_t order[MAX_ASSETS];  // their ASSETS positions, in display order
  int16_t timezone;           // minutes east of GMT
  char ntp[64];               // time server
};
struct SettingsV3 {
  uint8_t magic, theme, brightness, nightBrightness;
  uint16_t interval, nightStart, nightEnd;
  uint8_t nightOn, count, order[24];
};
struct SettingsV2 {
  uint8_t magic, theme, brightness, nightBrightness;
  uint32_t assets;
  uint16_t interval, nightStart, nightEnd;
  uint8_t nightOn, reserved;
};
Settings cfg = {SETTINGS_MAGIC, TEXT_COLOR, BG_DARK, 2, 80, 15, 10, 22 * 60, 7 * 60, 0, 2, {0, 1}, DEFAULT_TIMEZONE, DEFAULT_NTP};

bool timezoneValid(long minutes) {
  return minutes >= -12 * 60 && minutes <= 14 * 60 && minutes % 15 == 0;
}
// A host name or IPv4 address that fits in Settings::ntp.
bool ntpValid(const char *s) {
  size_t n = strnlen(s, sizeof(Settings::ntp));
  if (!n || n == sizeof(Settings::ntp) || !isalnum(s[0]) || !isalnum(s[n - 1])) return false;
  for (size_t i = 0; i < n; i++)
    if (!isalnum(s[i]) && s[i] != '.' && s[i] != '-') return false;
  return true;
}
bool settingsValid(const Settings &s) {
  if (s.magic != SETTINGS_MAGIC || !colorsValid(s.textColor, s.background) ||
      s.perPage < 1 || s.perPage > 4 || s.brightness < 5 ||
      s.brightness > 100 || s.nightBrightness > 100 || s.interval < 3 || s.interval > 3600 ||
      s.nightStart >= 1440 || s.nightEnd >= 1440 || s.nightOn > 1 || !s.count ||
      s.count > ASSET_COUNT || !timezoneValid(s.timezone) || !ntpValid(s.ntp))
    return false;
  uint32_t seen = 0;
  for (uint8_t n = 0; n < s.count; n++) {
    if (s.order[n] >= ASSET_COUNT || ((seen >> s.order[n]) & 1)) return false;
    seen |= 1UL << s.order[n];
  }
  return true;
}
// The old themes were Dark, Light, Terminal and Big.
void themeToOptions(uint8_t theme, Settings &s) {
  s.textColor = theme == 2 ? TEXT_GREEN : TEXT_COLOR;
  s.background = theme == 1 ? BG_LIGHT : BG_DARK;
  s.perPage = theme == 2 ? 4 : theme == 3 ? 1 : 2;
}
void loadSettings() {
  EEPROM.begin(256);
  Settings s;
  EEPROM.get(0, s);
  uint8_t magic = s.magic;
  if (magic == SETTINGS_MAGIC_V4) {
    s.magic = SETTINGS_MAGIC;  // same layout up to timezone
  } else if (magic == SETTINGS_MAGIC_V3) {
    SettingsV3 old;
    EEPROM.get(0, old);
    s = {SETTINGS_MAGIC, 0, 0, 0, old.brightness, old.nightBrightness, old.interval,
         old.nightStart, old.nightEnd, old.nightOn, old.count, {}};
    memcpy(s.order, old.order, sizeof(old.order));
    themeToOptions(old.theme, s);
  } else if (magic == SETTINGS_MAGIC_V2) {
    SettingsV2 old;
    EEPROM.get(0, old);
    s = {SETTINGS_MAGIC, 0, 0, 0, old.brightness, old.nightBrightness, old.interval,
         old.nightStart, old.nightEnd, old.nightOn, 0, {}};
    for (uint8_t i = 0; i < ASSET_COUNT; i++)
      if ((old.assets >> i) & 1) s.order[s.count++] = i;
    themeToOptions(old.theme, s);
  } else if (magic == SETTINGS_MAGIC_V1) {
    cfg.brightness = constrain(EEPROM.read(1), 5, 100);
  }
  if (magic != SETTINGS_MAGIC) {
    s.timezone = DEFAULT_TIMEZONE;
    strcpy(s.ntp, DEFAULT_NTP);
  }
  if (settingsValid(s)) cfg = s;
}
bool saveSettings() {
  EEPROM.put(0, cfg);
  return EEPROM.commit();
}

// ---------- state ----------
enum FetchResult { FETCH_NONE, FETCH_PARTIAL, FETCH_OK };
FetchResult lastResult = FETCH_NONE;
time_t lastOk = 0;
unsigned long lastFetch = 0, lastPage = 0;
bool fetchNow = false, redrawNow = false;
uint8_t page = 0;

bool wifiPending = false;
unsigned long wifiPendingAt = 0;
String newSsid, newPass, wifiMessage;
String webPassword;  // the name of the Wi-Fi network

// ---------- clock ----------
bool clockSynced = false;  // since the time server was last set
unsigned long clockSyncedAt = 0;

bool clockValid() { return time(nullptr) > 1700000000; }

String posixTimezone() {
  // POSIX counts offsets west of GMT, so the sign is the other way round.
  int m = abs(cfg.timezone);
  char tz[24];
  snprintf(tz, sizeof(tz), "<GMT>%c%d:%02d", cfg.timezone > 0 ? '-' : '+', m / 60, m % 60);
  return tz;
}
// Call once Wi-Fi is up: started earlier, the clock never syncs.
void startClock() {
  clockSynced = false;
  static char server[sizeof(cfg.ntp)];  // the time client keeps a pointer to it
  sntp_stop();
  for (uint8_t i = 0; i < 3; i++) sntp_setserver(i, nullptr);  // configTime keeps old ones
  strcpy(server, cfg.ntp);
  configTime(posixTimezone().c_str(), server, strcmp(server, DEFAULT_NTP) ? nullptr : BACKUP_NTP);
}

// ---------- backlight ----------

bool isNight() {
  if (!cfg.nightOn || !clockValid() || cfg.nightStart == cfg.nightEnd) return false;
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  uint16_t m = t.tm_hour * 60 + t.tm_min;
  return cfg.nightStart < cfg.nightEnd ? (m >= cfg.nightStart && m < cfg.nightEnd)
                                       : (m >= cfg.nightStart || m < cfg.nightEnd);
}
void applyBacklight() {
  static int current = -1;
  int pct = isNight() ? cfg.nightBrightness : cfg.brightness;
  if (pct == current) return;
  current = pct;
  analogWrite(BACKLIGHT_PIN, 1023 - (1023 * pct) / 100);  // inverted
}

// ---------- formatting ----------
String priceText(uint8_t asset, float v) {
  if (isnan(v)) return "--";
  bool index = ASSETS[asset].kind == INDEX;  // points, not dollars
  uint8_t decimals = index ? 2 : v >= 1000 ? 0 : v >= 1 ? 2 : 4;
  String s = String(v, (unsigned int)decimals);
  int dot = s.indexOf('.');
  for (int i = (dot < 0 ? (int)s.length() : dot) - 3; i > 0; i -= 3)
    s = s.substring(0, i) + "," + s.substring(i);
  return index ? s : "$" + s;
}

// ---------- drawing ----------
Palette colors = BACKGROUNDS[BG_DARK];

void applyColors() {
  colors = BACKGROUNDS[cfg.background];
  if (cfg.textColor == TEXT_COLOR) return;
  colors.text = colors.label = cfg.textColor == TEXT_GREEN ? GREEN_TEXT[cfg.background] : 0xFFFF;
  colors.muted = mix(colors.text, colors.bg, 35);
}
uint16_t labelColor(const Asset &a) { return colors.label ? colors.label : readable(a.color, colors); }
uint8_t pageCount() { return (cfg.count + cfg.perPage - 1) / cfg.perPage; }

void priceFont(const String &p) {
  tft.setFreeFont(&FreeSansBold24pt7b);
  if (tft.textWidth(p) > 214) tft.setFreeFont(&FreeSansBold18pt7b);
  if (tft.textWidth(p) > 214) tft.setFreeFont(&FreeSansBold12pt7b);
}

// Draws the arrow and change. datum is TL_DATUM, TC_DATUM or TR_DATUM and says
// which point of the whole thing x is. period adds "24h" or "1D" after it.
void drawChange(uint8_t datum, int x, int y, uint8_t asset, bool period) {
  float chg = quotes[asset].chg;
  if (isnan(chg)) return;
  uint16_t c = chg >= 0 ? colors.up : colors.down;
  char buf[24];
  snprintf(buf, sizeof(buf), "%+.2f%%%s", chg,
           !period ? "" : ASSETS[asset].kind == INDEX ? "  1D" : "  24h");
  tft.setFreeFont(&FreeSansBold9pt7b);
  int w = tft.textWidth(buf) + 18;
  if (datum == TC_DATUM) x -= w / 2;
  if (datum == TR_DATUM) x -= w;
  if (chg >= 0) tft.fillTriangle(x, y + 13, x + 12, y + 13, x + 6, y + 3, c);
  else          tft.fillTriangle(x, y + 3, x + 12, y + 3, x + 6, y + 13, c);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(c);
  tft.drawString(buf, x + 18, y);
}

void drawSlotLabel(int y, const Asset &a) {
  tft.setFreeFont(&FreeSansBold12pt7b);
  tft.setTextColor(labelColor(a));
  tft.setTextDatum(TL_DATUM);
  String name = a.name;
  name.toUpperCase();
  tft.drawString(name, 14, y);
  int nameEnd = 14 + tft.textWidth(name);
  tft.setFreeFont(&FreeSans9pt7b);
  if (nameEnd + 8 + tft.textWidth(a.unit) <= 228) {
    tft.setTextColor(colors.muted);
    tft.setTextDatum(TR_DATUM);
    tft.drawString(a.unit, 228, y + 4);
  }
}

void drawSlotQuote(int y, uint8_t asset) {
  tft.fillRect(0, y + 28, 240, 76, colors.bg);
  String p = priceText(asset, quotes[asset].price);
  priceFont(p);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(colors.text);
  tft.drawString(p, 12, y + 32);
  drawChange(TL_DATUM, 14, y + 84, asset, true);
}

void drawBigLabel(const Asset &a) {
  tft.setTextDatum(TC_DATUM);
  tft.setFreeFont(&FreeSansBold24pt7b);
  tft.setTextColor(labelColor(a));
  tft.drawString(a.symbol, 120, 18);
  tft.setFreeFont(&FreeSans9pt7b);
  tft.setTextColor(colors.muted);
  tft.drawString(String(a.name) + "  " + a.unit, 120, 66);
}

void drawBigQuote(uint8_t asset) {
  tft.fillRect(0, 95, 240, 110, colors.bg);
  String p = priceText(asset, quotes[asset].price);
  priceFont(p);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(colors.text);
  tft.drawString(p, 120, 125);
  drawChange(TC_DATUM, 120, 170, asset, true);
}

// Compact rows, four to a screen, 55 px each.
void drawRowLabel(int y, const Asset &a) {
  tft.setTextDatum(TL_DATUM);
  tft.setFreeFont(&FreeSansBold12pt7b);
  tft.setTextColor(labelColor(a));
  tft.drawString(a.symbol, 8, y + 8);
  tft.setFreeFont(&FreeSans9pt7b);
  tft.setTextColor(colors.muted);
  tft.drawString(a.name, 8, y + 35);
  tft.drawFastHLine(8, y + 54, 224, colors.line);
}

// Three to a screen, 75 px each: label and change on one line, price below.
void drawThirdLabel(int y, const Asset &a) {
  tft.setTextDatum(TL_DATUM);
  tft.setFreeFont(&FreeSansBold12pt7b);
  tft.setTextColor(labelColor(a));
  String name = a.name;
  name.toUpperCase();
  tft.drawString(tft.textWidth(name) <= 124 ? name : String(a.symbol), 10, y + 8);
  tft.drawFastHLine(10, y + 74, 220, colors.line);
}

void drawThirdQuote(int y, uint8_t asset) {
  tft.fillRect(136, y + 4, 104, 24, colors.bg);
  tft.fillRect(0, y + 27, 240, 47, colors.bg);
  drawChange(TR_DATUM, 230, y + 10, asset, false);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(colors.text);
  String p = priceText(asset, quotes[asset].price);
  priceFont(p);
  tft.drawString(p, 8, y + 28);
}

void drawRowQuote(int y, uint8_t asset) {
  tft.fillRect(80, y + 2, 160, 29, colors.bg);    // right of the symbol
  tft.fillRect(108, y + 31, 132, 22, colors.bg);  // right of the name
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(colors.text);
  String p = priceText(asset, quotes[asset].price);
  tft.setFreeFont(&FreeSansBold18pt7b);
  if (tft.textWidth(p) > 152) tft.setFreeFont(&FreeSansBold12pt7b);
  tft.drawString(p, 232, y + 2);
  drawChange(TR_DATUM, 232, y + 35, asset, false);
}

void drawFooter() {
  char buf[48] = "Loading prices...";
  if (lastOk && clockValid()) {
    struct tm tmv;
    localtime_r(&lastOk, &tmv);
    strftime(buf, sizeof(buf),
             lastResult == FETCH_OK        ? "Updated %d %b %H:%M"
             : lastResult == FETCH_PARTIAL ? "Partly updated %H:%M"
                                           : "Offline - last %H:%M", &tmv);
  } else if (lastFetch && lastResult == FETCH_NONE) {
    strcpy(buf, "No price data - retrying");
  } else if (lastOk) {
    strcpy(buf, "Updated");
  }
  tft.fillRect(0, 226, 240, 14, colors.bg);
  tft.setTextFont(1);
  tft.setTextSize(1);
  tft.setTextDatum(BC_DATUM);
  tft.setTextColor(lastResult == FETCH_OK || !lastFetch ? colors.muted : colors.down, colors.bg);
  String s = buf;
  if (pageCount() > 1) s += "   " + String(page + 1) + "/" + String(pageCount());
  tft.drawString(s, 120, 237);
}

// full = clear the screen and draw labels too; otherwise only the numbers.
void drawPage(bool full) {
  if (page >= pageCount()) page = 0;
  if (full) tft.fillScreen(colors.bg);
  if (full && cfg.perPage == 2) tft.drawFastHLine(14, 117, 212, colors.line);
  for (uint8_t slot = 0; slot < cfg.perPage; slot++) {
    uint8_t n = page * cfg.perPage + slot;
    if (n >= cfg.count) break;
    uint8_t a = cfg.order[n];
    const Asset &asset = ASSETS[a];
    switch (cfg.perPage) {
      case 1:
        if (full) drawBigLabel(asset);
        drawBigQuote(a);
        break;
      case 2:
        if (full) drawSlotLabel(slot ? 122 : 10, asset);
        drawSlotQuote(slot ? 122 : 10, a);
        break;
      case 3:
        if (full) drawThirdLabel(slot * 75, asset);
        drawThirdQuote(slot * 75, a);
        break;
      default:
        if (full) drawRowLabel(slot * 55, asset);
        drawRowQuote(slot * 55, a);
    }
  }
  drawFooter();
}

void drawMessage(const String &l1, const String &l2, const String &l3) {
  tft.fillScreen(colors.bg);
  tft.setTextDatum(MC_DATUM);
  tft.setFreeFont(&FreeSansBold12pt7b);
  tft.setTextColor(labelColor(ASSETS[1]));
  tft.drawString(l1, 120, 80);
  tft.setFreeFont(&FreeSans9pt7b);
  tft.setTextColor(colors.text);
  tft.drawString(l2, 120, 125);
  tft.setTextColor(colors.muted);
  tft.drawString(l3, 120, 155);
}

// Network address and web password, shown at every start.
void drawBootInfo(const String &ip, const String &password) {
  tft.fillScreen(colors.bg);
  tft.setTextDatum(TC_DATUM);
  tft.setFreeFont(&FreeSansBold12pt7b);
  tft.setTextColor(labelColor(ASSETS[1]));
  tft.drawString(APP_NAME, 120, 24);
  auto field = [](const char *label, const String &value, int y) {
    tft.setFreeFont(&FreeSans9pt7b);
    tft.setTextColor(colors.muted);
    tft.drawString(label, 120, y);
    tft.setTextColor(colors.text);
    tft.setFreeFont(&FreeSansBold12pt7b);
    if (tft.textWidth(value) > 232) tft.setFreeFont(&FreeSans9pt7b);
    if (tft.textWidth(value) > 232) tft.setTextFont(1);  // 32 characters always fit
    tft.drawString(value, 120, y + 24);
  };
  field("Web page", ip, 72);
  field("Password", password, 144);
}

// ---------- fetching ----------
bool httpsGetJson(const String &url, JsonDocument &doc) {
  String body;
  {
    std::unique_ptr<BearSSL::WiFiClientSecure> client(new BearSSL::WiFiClientSecure);
    client->setInsecure();  // public price data only; no secrets sent
    client->setBufferSizes(16384, 1024);
    HTTPClient http;
    http.setTimeout(12000);
    if (!http.begin(*client, url)) return false;
    http.setUserAgent(APP_NAME "/" APP_VERSION);
    int code = http.GET();
    if (code == HTTP_CODE_OK) body = http.getString();
    else Serial.printf("GET %s -> %d\n", url.c_str(), code);
    http.end();
  }
  return body.length() && !deserializeJson(doc, body);
}

// A refresh is split into one request per loop() pass, so the web page stays
// responsive while many assets load.
uint32_t fetchWanted = 0, fetchGot = 0;
int fetchStep = -1;  // -1 = idle, 0 = crypto batch, n = ASSETS[n - 1]

void startFetch() {
  fetchWanted = fetchGot = 0;
  for (uint8_t n = 0; n < cfg.count; n++) fetchWanted |= 1UL << cfg.order[n];
  fetchStep = 0;
}

void fetchCoins() {
  String ids;
  for (uint8_t i = 0; i < ASSET_COUNT; i++)
    if (((fetchWanted >> i) & 1) && ASSETS[i].coinId) {
      if (ids.length()) ids += ',';
      ids += ASSETS[i].coinId;
    }
  if (!ids.length()) return;
  JsonDocument doc;
  if (!httpsGetJson("https://api.coingecko.com/api/v3/simple/price?ids=" + ids +
                    "&vs_currencies=usd&include_24hr_change=true", doc))
    return;
  for (uint8_t i = 0; i < ASSET_COUNT; i++) {
    if (!((fetchWanted >> i) & 1) || !ASSETS[i].coinId) continue;
    JsonVariant v = doc[ASSETS[i].coinId];
    if (!v["usd"].is<float>()) continue;
    quotes[i].chg = v["usd_24h_change"] | NAN;
    // For metals the token price is only a stand-in until spot arrives.
    if (ASSETS[i].kind == CRYPTO) {
      quotes[i].price = v["usd"];
      fetchGot |= 1UL << i;
    } else if (isnan(quotes[i].price)) {
      quotes[i].price = v["usd"];
    }
  }
}

void fetchQuote(uint8_t i) {
  JsonDocument doc;
  if (ASSETS[i].kind == METAL) {
    if (!httpsGetJson(String("https://api.gold-api.com/price/") + ASSETS[i].quoteId, doc) ||
        !doc["price"].is<float>())
      return;
    quotes[i].price = doc["price"];
  } else {
    if (!httpsGetJson(String("https://query1.finance.yahoo.com/v8/finance/chart/") +
                      ASSETS[i].quoteId + "?interval=1d&range=1d", doc))
      return;
    JsonVariant m = doc["chart"]["result"][0]["meta"];
    if (!m["regularMarketPrice"].is<float>()) return;
    float price = m["regularMarketPrice"], prev = m["chartPreviousClose"] | 0.0f;
    quotes[i].price = price;
    quotes[i].chg = prev > 0 ? (price / prev - 1) * 100 : NAN;
  }
  fetchGot |= 1UL << i;
}

void finishFetch() {
  fetchStep = -1;
  if (fetchGot) lastOk = time(nullptr);
  lastResult = fetchGot == fetchWanted ? FETCH_OK : fetchGot ? FETCH_PARTIAL : FETCH_NONE;
  lastFetch = millis();
  drawPage(false);
  Serial.printf("refresh: %d, heap %u\n", lastResult, ESP.getFreeHeap());
}

// Does the next request of a running refresh.
void continueFetch() {
  if (WiFi.status() != WL_CONNECTED) return finishFetch();
  if (fetchStep == 0) {
    fetchCoins();
  } else {
    while (fetchStep <= ASSET_COUNT &&
           !(((fetchWanted >> (fetchStep - 1)) & 1) && ASSETS[fetchStep - 1].quoteId))
      fetchStep++;
    if (fetchStep > ASSET_COUNT) return finishFetch();
    fetchQuote(fetchStep - 1);
  }
  fetchStep++;
}

// ---------- web API ----------
void sendJson(int code, JsonDocument &doc) {
  String out;
  serializeJson(doc, out);
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json", out);
}
void sendError(const char *msg) {
  JsonDocument doc;
  doc["error"] = msg;
  sendJson(400, doc);
}
// Browsers won't send a custom header across sites without permission, so this
// stops other web pages from changing settings behind your back.
bool requestAllowed() {
  if (server.hasHeader("X-AssetPriceTv")) return true;
  sendError("Use the device's own web page");
  return false;
}
bool loggedIn() {
  return webPassword.length() && server.authenticate(WEB_USER, webPassword.c_str());
}
bool requireLogin() {
  if (loggedIn()) return true;
  JsonDocument doc;
  doc["error"] = "Log in first";
  sendJson(401, doc);
  return false;
}
// Reads a whole number within [lo, hi] from the request.
bool argInt(const char *name, long lo, long hi, long &out) {
  const String &s = server.arg(name);
  if (!s.length() || s.length() > 6) return false;
  for (size_t i = s[0] == '-' && s.length() > 1; i < s.length(); i++)
    if (!isDigit(s[i])) return false;
  out = s.toInt();
  return out >= lo && out <= hi;
}

void handleIndex() {
  server.sendHeader("Content-Encoding", "gzip");
  server.sendHeader("Cache-Control", "no-cache");
  server.send_P(200, "text/html", (PGM_P)WEB_INDEX, WEB_INDEX_LEN);
}

void handleState() {
  JsonDocument doc;
  doc["name"] = APP_NAME;
  doc["version"] = APP_VERSION;
  bool auth = loggedIn();
  doc["auth"] = auth;
  if (clockValid()) {
    time_t now = time(nullptr);
    struct tm t;
    char buf[8];
    localtime_r(&now, &t);
    strftime(buf, sizeof(buf), "%H:%M", &t);
    doc["time"] = buf;
  }
  doc["fetch"] = (int)lastResult;

  // The network name is the password, so only logged-in visitors get it.
  if (auth) {
    doc["heap"] = ESP.getFreeHeap();
    doc["updateSpace"] = ESP.getFreeSketchSpace();

    JsonObject net = doc["wifi"].to<JsonObject>();
    net["ssid"] = WiFi.SSID();
    net["rssi"] = WiFi.RSSI();
    net["ip"] = WiFi.localIP().toString();
    net["host"] = hostName;
    net["message"] = wifiMessage;
    net["busy"] = wifiPending;

    JsonObject s = doc["settings"].to<JsonObject>();
    s["textColor"] = cfg.textColor;
    s["background"] = cfg.background;
    s["perScreen"] = cfg.perPage;
    s["interval"] = cfg.interval;
    s["brightness"] = cfg.brightness;
    s["nightOn"] = cfg.nightOn;
    s["nightStart"] = cfg.nightStart;
    s["nightEnd"] = cfg.nightEnd;
    s["nightBrightness"] = cfg.nightBrightness;
    s["isNight"] = isNight();
    s["timezone"] = cfg.timezone;
    s["ntp"] = cfg.ntp;
    if (clockSynced) doc["clockAge"] = (millis() - clockSyncedAt) / 1000;  // seconds since sync
  }

  JsonArray order = doc["order"].to<JsonArray>();  // symbols, in display order
  for (uint8_t n = 0; n < cfg.count; n++) order.add(ASSETS[cfg.order[n]].symbol);
  JsonArray assets = doc["assets"].to<JsonArray>();
  for (uint8_t i = 0; i < ASSET_COUNT; i++) {
    JsonObject a = assets.add<JsonObject>();
    a["symbol"] = ASSETS[i].symbol;
    a["name"] = ASSETS[i].name;
    a["unit"] = ASSETS[i].unit;
    a["kind"] = KIND_NAMES[ASSETS[i].kind];
    if (!isnan(quotes[i].price)) a["price"] = quotes[i].price;
    if (!isnan(quotes[i].chg)) a["chg"] = quotes[i].chg;
  }
  sendJson(200, doc);
}

void saveAndReply() {
  if (!saveSettings()) {
    JsonDocument doc;
    doc["error"] = "Could not write to the device's memory";
    sendJson(500, doc);
    return;
  }
  handleState();
}

void handleContent() {
  if (!requestAllowed() || !requireLogin()) return;
  // Comma-separated symbols, in display order.
  String list = server.arg("assets");
  uint8_t order[MAX_ASSETS] = {}, count = 0;
  uint32_t seen = 0;
  for (int pos = 0; pos < (int)list.length();) {
    int end = list.indexOf(',', pos);
    if (end < 0) end = list.length();
    String symbol = list.substring(pos, end);
    pos = end + 1;
    uint8_t i = 0;
    while (i < ASSET_COUNT && symbol != ASSETS[i].symbol) i++;
    if (i == ASSET_COUNT || ((seen >> i) & 1)) return sendError("Unknown or repeated asset");
    seen |= 1UL << i;
    order[count++] = i;
  }
  if (!count) return sendError("Choose at least one asset");
  memcpy(cfg.order, order, sizeof(order));
  cfg.count = count;
  page = 0;
  redrawNow = fetchNow = true;
  saveAndReply();
}

void handleSettings() {
  if (!requestAllowed() || !requireLogin()) return;
  long tc, bg, pp, iv, br, on, ns, ne, nb, tz;
  String ntp = server.arg("ntp");
  ntp.trim();
  if (!ntp.length()) ntp = DEFAULT_NTP;
  if (!argInt("textColor", 0, TEXT_COUNT - 1, tc)) return sendError("Unknown text color");
  if (!argInt("background", 0, BG_COUNT - 1, bg)) return sendError("Unknown background");
  if (!colorsValid(tc, bg)) return sendError("White text can't be read on a light background");
  if (!argInt("perScreen", 1, 4, pp)) return sendError("Assets per screen must be 1 to 4");
  if (!argInt("interval", 3, 3600, iv)) return sendError("Interval must be 3 to 3600 seconds");
  if (!argInt("brightness", 5, 100, br)) return sendError("Brightness must be 5 to 100");
  if (!argInt("nightOn", 0, 1, on) || !argInt("nightStart", 0, 1439, ns) ||
      !argInt("nightEnd", 0, 1439, ne) || !argInt("nightBrightness", 0, 100, nb))
    return sendError("Check the night mode values");
  if (on && ns == ne) return sendError("Night mode start and end must differ");
  if (!argInt("timezone", -720, 840, tz) || !timezoneValid(tz)) return sendError("Unknown timezone");
  if (!ntpValid(ntp.c_str())) return sendError("Enter the NTP server as a name or IP address, like pool.ntp.org");
  if (cfg.perPage != pp) page = 0;
  cfg.textColor = tc;
  cfg.background = bg;
  cfg.perPage = pp;
  applyColors();
  cfg.interval = iv;
  cfg.brightness = br;
  cfg.nightOn = on;
  cfg.nightStart = ns;
  cfg.nightEnd = ne;
  cfg.nightBrightness = nb;
  if (cfg.timezone != tz) {
    cfg.timezone = tz;
    setTZ(posixTimezone().c_str());  // no need to ask the time server again
  }
  if (ntp != cfg.ntp) {
    strcpy(cfg.ntp, ntp.c_str());
    startClock();
  }
  applyBacklight();
  redrawNow = true;
  saveAndReply();
}

void handleScan() {
  if (!requireLogin()) return;
  int n = WiFi.scanNetworks();
  JsonDocument doc;
  JsonArray list = doc.to<JsonArray>();
  for (int i = 0; i < n && i < 25; i++) {
    if (!WiFi.SSID(i).length()) continue;
    JsonObject o = list.add<JsonObject>();
    o["ssid"] = WiFi.SSID(i);
    o["rssi"] = WiFi.RSSI(i);
    o["open"] = WiFi.encryptionType(i) == ENC_TYPE_NONE;
  }
  WiFi.scanDelete();
  sendJson(200, doc);
}

void handleWifi() {
  if (!requestAllowed() || !requireLogin()) return;
  String ssid = server.arg("ssid"), pass = server.arg("pass");
  if (!ssid.length() || ssid.length() > 32) return sendError("Enter a network name (up to 32 characters)");
  if (pass.length() && (pass.length() < 8 || pass.length() > 63))
    return sendError("Wi-Fi passwords are 8 to 63 characters");
  newSsid = ssid;
  newPass = pass;
  wifiMessage = "";
  wifiPending = true;
  wifiPendingAt = millis();
  JsonDocument doc;
  doc["ok"] = true;
  sendJson(202, doc);
}

// ---------- Wi-Fi change ----------
bool joinWifi(const String &ssid, const String &pass) {
  WiFi.persistent(true);  // remember it across restarts
  WiFi.disconnect();
  delay(200);
  WiFi.begin(ssid.c_str(), pass.length() ? pass.c_str() : nullptr);
  unsigned long start = millis();
  while (millis() - start < WIFI_TRY_MS) {
    if (WiFi.status() == WL_CONNECTED) return true;
    delay(100);
  }
  return false;
}

// Tries the new network and goes back to the old one if it doesn't connect.
void changeWifi() {
  String oldSsid = WiFi.SSID(), oldPass = WiFi.psk();
  drawMessage("Changing Wi-Fi", newSsid, "Please wait...");
  if (joinWifi(newSsid, newPass)) {
    // Restart so the boot screen shows the new address and password.
    drawMessage("Wi-Fi connected", newSsid, "Restarting...");
    delay(1500);
    ESP.restart();
  } else {
    wifiMessage = "Could not connect to " + newSsid + ". Check the password and that it is a 2.4 GHz network.";
    drawMessage("Wi-Fi failed", newSsid, "Going back...");
    if (!joinWifi(oldSsid, oldPass)) {
      // setup() retries the old network, then opens the setup hotspot
      ESP.restart();
    }
  }
  newPass = "";
  wifiPending = false;
  redrawNow = fetchNow = true;
}

// ---------- setup / loop ----------
void setup() {
  Serial.begin(115200);
  analogWriteRange(1023);
  analogWriteFreq(1000);
  pinMode(BACKLIGHT_PIN, OUTPUT);
  digitalWrite(BACKLIGHT_PIN, HIGH);  // off while initialising
  loadSettings();
  applyColors();

  tft.init();
  tft.setRotation(0);
  drawMessage(APP_NAME, "Connecting to Wi-Fi...", "Version " APP_VERSION);
  applyBacklight();

  sntp_servermode_dhcp(0);  // use only the server from Settings, not the router's
  WiFi.mode(WIFI_STA);
  snprintf(hostName, sizeof(hostName), "assetpricetv-%06x", ESP.getChipId());
  WiFi.hostname(hostName);
  {
    WiFiManager wm;
    wm.setTitle(APP_NAME);
    wm.setConnectTimeout(20);
    wm.setConfigPortalTimeout(600);
    wm.setAPCallback([](WiFiManager *) {
      drawMessage("Wi-Fi setup", "Hotspot: " SETUP_AP, "then open 192.168.4.1");
    });
    if (!wm.autoConnect(SETUP_AP)) {
      drawMessage("Wi-Fi failed", "Restarting...", "");
      delay(2000);
      ESP.restart();
    }
  }

  settimeofday_cb([](bool fromNtp) {
    if (!fromNtp) return;
    clockSynced = true;
    clockSyncedAt = millis();
  });
  startClock();
  MDNS.begin(hostName);
  webPassword = WiFi.SSID();
  ArduinoOTA.setHostname(hostName);
  ArduinoOTA.setPassword(webPassword.c_str());
  ArduinoOTA.onStart([]() { drawMessage("Updating...", "Do not unplug", ""); });
  ArduinoOTA.begin();

  updater.setup(&server, WEB_USER, webPassword);  // GET/POST /update
  server.collectHeaders("X-AssetPriceTv");
  server.on("/", HTTP_GET, handleIndex);
  server.on("/api/state", HTTP_GET, handleState);
  server.on("/api/scan", HTTP_GET, handleScan);
  server.on("/api/content", HTTP_POST, handleContent);
  server.on("/api/settings", HTTP_POST, handleSettings);
  server.on("/api/wifi", HTTP_POST, handleWifi);
  server.begin();
  MDNS.addService("http", "tcp", 80);

  drawBootInfo(WiFi.localIP().toString(), webPassword);
  // Leave it up long enough to read; the clock usually syncs meanwhile.
  for (unsigned long start = millis(); millis() - start < 8000;) {
    server.handleClient();
    delay(5);
  }
  drawPage(true);
  startFetch();
  lastPage = millis();
}

void loop() {
  server.handleClient();
  ArduinoOTA.handle();
  MDNS.update();
  applyBacklight();

  // Wait a moment so the browser gets its reply before Wi-Fi drops.
  if (wifiPending && millis() - wifiPendingAt > 1000) changeWifi();

  if (redrawNow) {
    redrawNow = false;
    drawPage(true);
    lastPage = millis();
  }
  if (fetchNow) {
    fetchNow = false;
    startFetch();
  } else if (fetchStep >= 0) {
    continueFetch();
  } else if (millis() - lastFetch >= (lastResult == FETCH_NONE ? RETRY_INTERVAL_MS : FETCH_INTERVAL_MS)) {
    startFetch();
  }
  if (pageCount() > 1 && millis() - lastPage >= cfg.interval * 1000UL) {
    page = (page + 1) % pageCount();
    drawPage(true);
    lastPage = millis();
  }
}
