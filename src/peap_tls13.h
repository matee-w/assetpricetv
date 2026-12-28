// TLS 1.3 for WPA2-Enterprise (PEAP) logins. The chip's PEAP code is a closed library
// that stops at TLS 1.1, but it reaches TLS only through a set of tls_connection_...()
// functions. The linker sends those calls here (the --wrap flags in platformio.ini), and
// each connection is handled by tls13.c or by the original code.
#pragma once

enum PeapTls : unsigned char { PEAP_TLS_ORIGINAL, PEAP_TLS_1_3 };

enum PeapTlsResult : unsigned char {
  PEAP_TLS_UNKNOWN,
  PEAP_TLS_REFUSED,  // the login server doesn't do TLS 1.3
  PEAP_TLS_WORKED,   // it does (the password can still be wrong)
};

void peapTlsUse(PeapTls version);  // for logins that start after this
PeapTlsResult peapTls13Result();   // since then
unsigned peapTlsStackUsed();       // the most it has needed of its 6200 bytes, 0 when off
