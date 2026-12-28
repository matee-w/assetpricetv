# AssetPriceTv firmware for GeekMagic SmallTV-Ultra and JUZIPi SD PRO

Standalone crypto, metals and stock index display. Runs entirely on the device's ESP8266.
(Version 1.0 was called PriceTV.)

- Crypto prices and 24h change: CoinGecko. Metals: spot prices from gold-api.com.
  The 24h change for gold and silver comes from tokens that track them (PAXG, KAG);
  platinum, palladium and copper show no 24h change. Prices refresh every 60 s.
- Indices (NDX, DJI, SET): Yahoo Finance's unofficial chart service, which may be
  delayed or change without notice. Their change (1D) is since the previous close.
- Clock screen ("Date, time and Bazi" under Content): time, date and the four
  pillars (hour, day, month, year) for the device's timezone, colored by element
  (wood green, fire red, earth yellow, metal white, water blue). The year and month
  change at the solar terms (year at Lichun), from a table for 2021-2099 made by
  `tools/gen_bazi.py`; the day changes at 23:00 (start of the Zi hour). Clock time,
  not true solar time. The clock always gets a screen of its own. Updating from 2.4
  or earlier puts it first in the display order once; remove it under Content.
- Wi-Fi: uses the saved network. If that fails, the screen says to join the
  `AssetPriceTv-Setup` hotspot and open 192.168.4.1 to pick a network.

## Web page

Open `http://<device-ip>/` (or the device's own `assetpricetv-xxxxxx.local` address,
which the Network menu shows):

- **Content**: choose which assets to display, and in what order. Each asset has its own
  color, used when the text color is Color.
- **Settings**: text color (Color, Green, White), background (Dark, Light, Green),
  assets per screen (1 to 4), interval (seconds per screen; once the clock is set, screens change on whole multiples of it, such as :00, :10 and :20 for 10 s, so devices change together), brightness, and night mode (start, end,
  night brightness; 0 turns the screen off), timezone (GMT+7 by default, no automatic
  daylight saving) and NTP server (`pool.ntp.org` by default).
- **Network**: scan for and join another Wi-Fi network. If it doesn't connect within
  20 s, the device goes back to the previous one.
  WPA2-Enterprise networks work with PEAP (MSCHAPv2) and a username and password, over
  TLS 1.3 (`src/tls13.c`) or else TLS 1.0 or 1.1 (the chip's own code). A login server
  that has only TLS 1.2 still refuses it. The network's certificate is not checked, with
  any version, so a fake access point with the same name could capture the login. The
  login is stored unencrypted on the device. At startup it is tried first (up to 20 s
  with TLS 1.3, then 30 s with the older versions), then the last ordinary network. The
  Network menu shows which TLS version was used. If the device restarts during a TLS 1.3
  login, it uses only the older versions until it is unplugged.
  The setup hotspot has a username field for these networks too.
- **Firmware update**: upload a `.bin` or `.bin.gz` (also at `/update`).

Prices are visible to anyone on the network. Everything else needs the password, which
is the name (SSID) of the Wi-Fi network the device is on. The screen shows it for 8 s at
every start. When `/update` is opened directly, the user name is `admin`.

This only stops casual changes: the network name is public to anyone nearby, and the
page is not encrypted.

## Files

- `assetpricetv-2.6.1.bin.gz`: current firmware, the same file for the SmallTV-Ultra and
  the SD PRO ("Smart Weather Clock"). See below for the first install on an SD PRO.
- `rollback/`: earlier versions (AssetPriceTv 2.6.0, 2.5.4, 2.5.3, 2.5.2, 2.5.1, 2.5.0, 2.4.0, 2.3.2, 2.3.1, 2.3.0, 2.2.1, 2.2.0, 2.1.0 and 2.0.2, PriceTV 1.0).
- To go back to the official GeekMagic firmware, download it from
  [GeekMagic's GitHub](https://github.com/GeekMagicClock/smalltv-ultra), unzip it, and
  upload the `.bin` on the Firmware update page.
- `web/index.html`: the web page. `embed_web.py` compresses it into
  `src/web_index.h` on every build.

## First install on an SD PRO

This replaces the clock, weather and photo screens. Rename
`assetpricetv-2.6.1.bin.gz` to `SDP_AssetPriceTv.bin` (keep it compressed) and
upload it under "Firmware Update (OTA)" on the device's own web page.

**Never upload the uncompressed file there.** The original firmware ignores everything
past 512 KB but still reports success, which can leave the device unable to start.

The original firmware is on [the maker's GitHub](https://github.com/JUZIPi-tech/SD_PRO).

## Test

`test/tls13/run.sh` checks the TLS 1.3 code on a computer against OpenSSL.

## Build

```
pip install platformio
pio run            # output: .pio/build/assetpricetv/firmware.bin
gzip -9 -k -c .pio/build/assetpricetv/firmware.bin > assetpricetv.bin.gz
```

Pins (from the ESPHome device page): SPI SCLK 14, MOSI 13 (SPI mode 3),
DC 0, RST 2, backlight 5 (active low). The SD PRO also has CS 15 (read from its original
firmware, V1.1.8); the SmallTV-Ultra has no CS.
