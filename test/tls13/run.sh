#!/bin/sh
# Usage: run.sh <BearSSL source folder> <OpenSSL 3+ prefix>
# BearSSL: https://github.com/earlephilhower/bearssl-esp8266
set -e
here=$(cd "$(dirname "$0")" && pwd)
build=${BUILD_DIR:-$(mktemp -d)}
mkdir -p "$build/include"
ln -sfn "$1/inc" "$build/include/bearssl"
[ -f "$build/libbearssl.a" ] || {
  mkdir -p "$build/obj"
  find "$1/src" -name '*.c' | (cd "$build/obj" && xargs cc -c -O2 -w -I"$1/inc" -I"$1/src")
  ar rcs "$build/libbearssl.a" "$build"/obj/*.o
}
cc -g -O1 -Wall -Wextra -Wno-sign-compare -fsanitize=address,undefined -I"$build/include" -I"$1/inc" -I"$2/include" \
  "$here/test_tls13.c" "$here/../../src/tls13.c" "$build/libbearssl.a" -L"$2/lib" -lssl -lcrypto -o "$build/test"
"$build/test"
