#!/bin/sh
# Builds the WPA3 probe and a WPA2 control build, then prints how much memory each uses.
# Needs ESP8266_RTOS_SDK set up first: . $IDF_PATH/export.sh
set -e
cd "$(dirname "$0")"
[ -f main/secrets.h ] || { echo "Copy main/secrets.example.h to main/secrets.h first"; exit 1; }
# The SDK fills in every option these files leave out.
cp sdkconfig.defaults sdkconfig.wpa3.local
{ grep -v WPA3_SAE sdkconfig.defaults; cat sdkconfig.wpa2; } > sdkconfig.wpa2.local
for kind in wpa3 wpa2; do
  idf.py -B "build-$kind" -DSDKCONFIG="$PWD/sdkconfig.$kind.local" build
done
for kind in wpa3 wpa2; do
  echo "== $kind"
  python "$IDF_PATH/tools/idf_size.py" "build-$kind/wpa3_ram_probe.map"
done
