// A small TLS 1.3 client for PEAP Wi-Fi logins, built on BearSSL's primitives
// (BearSSL itself stops at TLS 1.2). It speaks only what RFC 8446 requires every
// server to know: TLS_AES_128_GCM_SHA256 with secp256r1. It works on memory buffers,
// because PEAP carries the TLS records inside EAP packets.
//
// The server's certificate is NOT checked, like the chip's own PEAP code when it has
// no CA certificate.
#pragma once
#include <bearssl/bearssl.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define TLS13_HELLO_MAX 192     // room tls13_hello() needs
#define TLS13_REPLY_MAX 128     // room tls13_handshake() needs for its answer
#define TLS13_SEAL_OVERHEAD 22  // record header, content type and tag

typedef struct {
  uint8_t key[16], iv[12];
  uint32_t seq;
} Tls13Keys;

typedef struct {
  enum { TLS13_START, TLS13_WAIT_HELLO, TLS13_WAIT_FINISHED, TLS13_DONE, TLS13_FAILED } state;
  bool refused;  // the server doesn't do TLS 1.3 (or nothing we both know)
  bool certRequested, sawExtensions, sawCertificate;
  uint8_t alert;  // the alert received or sent when it failed
  uint8_t clientRandom[32], serverRandom[32];
  uint8_t secret[32];  // the private key, then the handshake secret, then the exporter secret
  uint8_t clientSecret[32], serverSecret[32];
  Tls13Keys tx, rx;
  br_sha256_context transcript;
} Tls13;

// `random` must be 64 unpredictable bytes. Returns the length of the ClientHello.
size_t tls13_hello(Tls13 *t, const uint8_t random[64], uint8_t *out);

// Handles a message from the server. Overwrites `in`. Whatever has to be sent goes to
// `out` (also when it fails: an alert). Returns false once the connection has failed.
bool tls13_handshake(Tls13 *t, uint8_t *in, size_t len, uint8_t *out, size_t *outLen);

// After the handshake. tls13_open() decrypts in place, leaves the data at the start of
// `in` and returns its length (0 if there was only housekeeping), or -1.
int tls13_open(Tls13 *t, uint8_t *in, size_t len);
size_t tls13_seal(Tls13 *t, const uint8_t *data, size_t len, uint8_t *out);

// Keying material for EAP (RFC 8446 section 7.5). The length is part of the calculation.
bool tls13_export(const Tls13 *t, const char *label, const uint8_t *context, size_t contextLen,
                  uint8_t *out, size_t len);

#ifdef __cplusplus
}
#endif
