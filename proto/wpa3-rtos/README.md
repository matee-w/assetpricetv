# WPA3 RAM probe (ESP8266_RTOS_SDK)

Answers one question before any rewrite: can the ESP8266 join a WPA3 network and still
have room for a web server and AssetPriceTv's HTTPS requests? It has no screen, settings
or update page. Status: both builds compile; not yet run on a device.

## Build

Needs [ESP8266_RTOS_SDK](https://github.com/espressif/ESP8266_RTOS_SDK) (written against
commit `858c7c2e`) and its toolchain, which on a Mac is Intel-only (Apple silicon needs
Rosetta).

```
cp main/secrets.example.h main/secrets.h    # then fill in the test network
. $IDF_PATH/export.sh
./build.sh
```

This makes two builds: `build-wpa3` refuses anything below WPA3, so a connection proves it
works. `build-wpa2` is the control; the difference is what WPA3 costs.
Test on a 2.4 GHz network set to WPA3 only.

### Static memory (bytes)

| | WPA3 | WPA2 control |
|---|---|---|
| Free for heap at boot, ordinary RAM | 87,408 | 87,408 |
| Free for heap at boot, instruction RAM | 23,012 | 23,012 |
| Wi-Fi task stack (`ppT`), taken from the heap | 5,120 | 2,048 |
| Image size | 592,368 | 592,368 |

The SDK links its WPA3 code in both builds; the option only turns it on. So the static
numbers match, and the real cost (at least 3 KB of stack, plus the handshake) shows only
on a device.

## Flash

**Use a serial adapter, not the device's Firmware update page.** The SDK has its own
bootloader and flash layout, and the probe has no update page to go back with.

Save the whole flash first, and check that the file is 4194304 bytes:

```
esptool.py -b 115200 read_flash 0 0x400000 backup.bin
idf.py -B build-wpa3 -DSDKCONFIG=$PWD/sdkconfig.wpa3.local -p PORT flash monitor
esptool.py -b 115200 write_flash 0 backup.bin    # go back
```

The backup contains the saved Wi-Fi password: don't share or commit it.

## Read the result

Every step prints a line, also shown at `http://<ip>/`:

- `dram`: free ordinary RAM. `low`: the least that was ever free, so the line
  `wifi joined` includes the WPA3 handshake and the `https` lines include TLS.
- `iram`: spare instruction RAM; 32-bit access only, so most buffers can't use it.

Go on with a rewrite only if all 15 requests work, `dram` stays level from `https 2` to
`https 5`, and `low` leaves room for what the probe lacks: JSON parsing, drawing, the
settings page and updates.
