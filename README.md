# PriceTV firmware for GeekMagic SmallTV-Ultra

Standalone Bitcoin + gold price display. Runs entirely on the device's ESP8266.

- BTC/USD and 24h change: CoinGecko. Gold: spot XAU/USD per oz from gold-api.com,
  24h change from PAX Gold (CoinGecko). Refreshes every 60 s.
- Wi-Fi: uses the network saved by the stock firmware. If that fails, the screen
  says to join the `PriceTV-Setup` hotspot and open 192.168.4.1 to pick a network.
- Web page `http://<device-ip>/` (or `http://pricetv.local/`): prices, brightness,
  and `/update` for flashing firmware.

## Files

- `pricetv-1.0.bin.gz`: upload this on the stock firmware's `/update` page (Firmware).
- `rollback/FW-Smalltv-Ultra-V9.0.46.bin.gz`: official GeekMagic firmware, upload it on
  PriceTV's `/update` page to go back to stock.

## Build

```
pip install platformio
pio run            # output: .pio/build/smalltv_ultra/firmware.bin
gzip -9 -k -c .pio/build/smalltv_ultra/firmware.bin > pricetv.bin.gz
```

Pins (from the ESPHome device page): SPI SCLK 14, MOSI 13, no CS (SPI mode 3),
DC 0, RST 2, backlight 5 (active low). Time zone is set by `TZ_INFO` in `src/main.cpp`.
