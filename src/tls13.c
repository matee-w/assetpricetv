#include "tls13.h"
#include <string.h>

enum { REC_CCS = 20, REC_ALERT = 21, REC_HANDSHAKE = 22, REC_DATA = 23 };
enum {
  MSG_SERVER_HELLO = 2, MSG_EXTENSIONS = 8, MSG_CERTIFICATE = 11, MSG_CERT_REQUEST = 13,
  MSG_CERT_VERIFY = 15, MSG_FINISHED = 20, MSG_KEY_UPDATE = 24
};
enum {
  ALERT_UNEXPECTED = 10, ALERT_BAD_MAC = 20, ALERT_HANDSHAKE = 40, ALERT_ILLEGAL = 47,
  ALERT_DECODE = 50, ALERT_DECRYPT = 51, ALERT_VERSION = 70, ALERT_SECURITY = 71
};

static size_t get16(const uint8_t *p) { return (size_t)p[0] << 8 | p[1]; }
static uint8_t *put16(uint8_t *p, size_t v) {
  p[0] = v >> 8;
  p[1] = v;
  return p + 2;
}
static uint8_t *putBytes(uint8_t *p, const void *data, size_t len) {
  memcpy(p, data, len);
  return p + len;
}

// ---------- keys ----------
static const uint8_t zeroLen[1] = {0};  // stands for "no context"
static void hmac(const uint8_t key[32], const void *a, size_t aLen, const void *b, size_t bLen,
                 const void *c, size_t cLen, uint8_t out[32]) {
  br_hmac_key_context k;
  br_hmac_context h;
  br_hmac_key_init(&k, &br_sha256_vtable, key, 32);
  br_hmac_init(&h, &k, 0);
  br_hmac_update(&h, a, aLen);
  br_hmac_update(&h, b, bLen);
  br_hmac_update(&h, c, cLen);
  br_hmac_out(&h, out);
}

static void expandLabel(const uint8_t secret[32], const char *label, const uint8_t *context,
                        size_t contextLen, uint8_t *out, size_t len) {
  uint8_t info[2 + 1 + 6 + 32 + 1 + 32], block[32], *p = put16(info, len);
  size_t labelLen = strlen(label), blockLen = 0;
  *p++ = 6 + labelLen;
  p = putBytes(p, "tls13 ", 6);
  p = putBytes(p, label, labelLen);
  *p++ = contextLen;
  p = putBytes(p, context, contextLen);
  for (uint8_t n = 1; len; n++) {
    hmac(secret, block, blockLen, info, p - info, &n, 1, block);
    blockLen = 32;
    size_t part = len < 32 ? len : 32;
    memcpy(out, block, part);
    out += part;
    len -= part;
  }
}

static void sha256(const void *data, size_t len, uint8_t out[32]) {
  br_sha256_context c;
  br_sha256_init(&c);
  br_sha256_update(&c, data, len);
  br_sha256_out(&c, out);
}

// The next secret in the chain: Extract(salt = Expand(secret, "derived"), input).
static void nextSecret(uint8_t secret[32], const uint8_t input[32]) {
  uint8_t empty[32], salt[32];
  sha256("", 0, empty);
  expandLabel(secret, "derived", empty, 32, salt, 32);
  hmac(salt, input, 32, "", 0, "", 0, secret);
}

static void setKeys(Tls13Keys *k, const uint8_t secret[32]) {
  expandLabel(secret, "key", zeroLen, 0, k->key, sizeof(k->key));
  expandLabel(secret, "iv", zeroLen, 0, k->iv, sizeof(k->iv));
  k->seq = 0;
}

// ---------- records ----------
static void runGcm(Tls13Keys *k, bool encrypt, const uint8_t header[5], uint8_t *data, size_t len,
                  br_gcm_context *gcm, br_aes_ct_ctr_keys *aes) {
  uint8_t nonce[12];
  memcpy(nonce, k->iv, 12);
  for (int i = 0; i < 4; i++) nonce[11 - i] ^= k->seq >> (8 * i);
  k->seq++;
  br_aes_ct_ctr_init(aes, k->key, sizeof(k->key));
  br_gcm_init(gcm, &aes->vtable, br_ghash_ctmul32);
  br_gcm_reset(gcm, nonce, sizeof(nonce));
  br_gcm_aad_inject(gcm, header, 5);
  br_gcm_flip(gcm);
  br_gcm_run(gcm, encrypt, data, len);
}

static size_t sealRecord(Tls13Keys *k, uint8_t type, const void *data, size_t len, uint8_t *out) {
  br_gcm_context gcm;
  br_aes_ct_ctr_keys aes;
  out[0] = REC_DATA;
  out[1] = 3;
  out[2] = 3;
  put16(out + 3, len + 1 + 16);
  memmove(out + 5, data, len);
  out[5 + len] = type;
  runGcm(k, true, out, out + 5, len + 1, &gcm, &aes);
  br_gcm_get_tag(&gcm, out + 5 + len + 1);
  return len + TLS13_SEAL_OVERHEAD;
}

// Decrypts a record in place. Returns the content type, or 0 if it is not genuine.
static uint8_t openRecord(Tls13Keys *k, uint8_t *record, size_t *len) {
  br_gcm_context gcm;
  br_aes_ct_ctr_keys aes;
  size_t n = get16(record + 3);
  if (n < 1 + 16) return 0;
  n -= 16;
  uint8_t *data = record + 5;
  runGcm(k, false, record, data, n, &gcm, &aes);
  if (!br_gcm_check_tag(&gcm, data + n)) return 0;
  while (n && !data[n - 1]) n--;  // padding
  if (!n) return 0;
  *len = n - 1;
  return data[n - 1];
}

// ---------- handshake ----------
size_t tls13_hello(Tls13 *t, const uint8_t random[64], uint8_t *out) {
  static const uint8_t FIXED[] = {
      0,                                       // session id
      0, 2, 0x13, 0x01,                        // TLS_AES_128_GCM_SHA256
      1, 0,                                    // compression: none
      0, 0,                                    // length of the extensions, filled in below
      0, 43, 0, 3, 2, 0x03, 0x04,              // supported versions: 1.3
      0, 10, 0, 4, 0, 2, 0, 23,                // groups: secp256r1
      0, 13, 0, 22, 0, 20,                     // signatures (for picking a certificate)
      0x04, 0x03, 0x05, 0x03, 0x06, 0x03,      //   ECDSA P-256, P-384, P-521
      0x08, 0x04, 0x08, 0x05, 0x08, 0x06,      //   RSA-PSS
      0x04, 0x01, 0x05, 0x01, 0x06, 0x01,      //   RSA PKCS#1, only inside certificates
      0x08, 0x07,                              //   Ed25519
      0, 51, 0, 71, 0, 69, 0, 23, 0, 65};      // key share: secp256r1
  memset(t, 0, sizeof(*t));
  memcpy(t->clientRandom, random, 32);
  memcpy(t->secret, random + 32, 32);
  t->secret[0] &= 0x7F;  // keeps it below the curve's order
  t->secret[31] |= 1;    // and above zero

  uint8_t *p = out, *msg = out + 5, *ext;
  p = putBytes(p, "\x16\x03\x01\0\0\x01\0\0\0\x03\x03", 11);
  p = putBytes(p, t->clientRandom, 32);
  p = putBytes(p, FIXED, sizeof(FIXED));
  ext = msg + 4 + 2 + 32 + 7;
  br_ec_private_key key = {BR_EC_secp256r1, t->secret, 32};
  p += br_ec_compute_pub(&br_ec_p256_m15, NULL, p, &key);
  put16(ext, p - ext - 2);
  put16(msg + 2, p - msg - 4);
  put16(out + 3, p - msg);
  br_sha256_init(&t->transcript);
  br_sha256_update(&t->transcript, msg, p - msg);
  t->state = TLS13_WAIT_HELLO;
  return p - out;
}

// The on...() functions return 0, or the alert to fail with.
static uint8_t onServerHello(Tls13 *t, const uint8_t *msg, size_t len) {
  static const uint8_t RETRY[32] = {
      0xCF, 0x21, 0xAD, 0x74, 0xE5, 0x9A, 0x61, 0x11, 0xBE, 0x1D, 0x8C, 0x02, 0x1E, 0x65, 0xB8, 0x91,
      0xC2, 0xA2, 0x11, 0x16, 0x7A, 0xBB, 0x8C, 0x5E, 0x07, 0x9E, 0x09, 0xE2, 0xC8, 0xA8, 0x33, 0x9C};
  const uint8_t *p = msg + 4, *end = msg + len, *share = NULL;
  bool version = false;
  if (end - p < 2 + 32 + 1) return ALERT_DECODE;
  memcpy(t->serverRandom, p + 2, 32);
  p += 34;
  if (*p) return ALERT_ILLEGAL;  // we sent no session id
  p++;
  if (end - p < 3) return ALERT_DECODE;
  size_t suite = get16(p);
  p += 3;
  if (end - p >= 2) {
    if (get16(p) != (size_t)(end - p - 2)) return ALERT_DECODE;
    p += 2;
    while (end - p >= 4) {
      size_t type = get16(p), n = get16(p + 2);
      p += 4;
      if ((size_t)(end - p) < n) return ALERT_DECODE;
      if (type == 43) version = n == 2 && get16(p) == 0x0304;
      if (type == 51 && n == 69 && get16(p) == 23 && get16(p + 2) == 65) share = p + 4;
      p += n;
    }
  }
  if (p != end) return ALERT_DECODE;
  if (!version) {
    t->refused = true;
    return ALERT_VERSION;
  }
  if (!memcmp(t->serverRandom, RETRY, 32)) {
    t->refused = true;  // it wants something we didn't offer
    return ALERT_HANDSHAKE;
  }
  if (suite != 0x1301 || !share) return ALERT_ILLEGAL;

  uint8_t point[65], hash[32], zero[32] = {0};
  memcpy(point, share, 65);
  if (!br_ec_p256_m15.mul(point, 65, t->secret, 32, BR_EC_secp256r1)) return ALERT_ILLEGAL;
  br_sha256_update(&t->transcript, msg, len);
  br_sha256_out(&t->transcript, hash);
  hmac(zero, zero, 32, "", 0, "", 0, t->secret);  // the early secret, without a PSK
  nextSecret(t->secret, point + 1);
  expandLabel(t->secret, "c hs traffic", hash, 32, t->clientSecret, 32);
  expandLabel(t->secret, "s hs traffic", hash, 32, t->serverSecret, 32);
  setKeys(&t->tx, t->clientSecret);
  setKeys(&t->rx, t->serverSecret);
  t->state = TLS13_WAIT_FINISHED;
  return 0;
}

static void finishedMac(const Tls13 *t, const uint8_t secret[32], uint8_t out[32]) {
  uint8_t key[32], hash[32];
  expandLabel(secret, "finished", zeroLen, 0, key, 32);
  br_sha256_out(&t->transcript, hash);
  hmac(key, hash, 32, "", 0, "", 0, out);
}

static uint8_t onFinished(Tls13 *t, const uint8_t *msg, size_t len, uint8_t *out, size_t *outLen) {
  uint8_t mac[32], hash[32], zero[32] = {0}, diff = 0;
  if (len != 4 + 32) return ALERT_DECODE;
  if (!t->sawExtensions || !t->sawCertificate) return ALERT_UNEXPECTED;
  finishedMac(t, t->serverSecret, mac);
  for (int i = 0; i < 32; i++) diff |= mac[i] ^ msg[4 + i];
  if (diff) return ALERT_DECRYPT;
  br_sha256_update(&t->transcript, msg, len);
  br_sha256_out(&t->transcript, hash);  // the later secrets cover the messages up to here

  uint8_t reply[8 + 36], *p = reply;
  if (t->certRequested) {  // "I have none"
    p = putBytes(p, "\x0b\0\0\x04\0\0\0\0", 8);
    br_sha256_update(&t->transcript, reply, 8);
  }
  p = putBytes(p, "\x14\0\0\x20", 4);
  finishedMac(t, t->clientSecret, p);
  p += 32;
  *outLen = sealRecord(&t->tx, REC_HANDSHAKE, reply, p - reply, out);

  nextSecret(t->secret, zero);
  expandLabel(t->secret, "c ap traffic", hash, 32, t->clientSecret, 32);
  expandLabel(t->secret, "s ap traffic", hash, 32, t->serverSecret, 32);
  setKeys(&t->tx, t->clientSecret);
  setKeys(&t->rx, t->serverSecret);
  uint8_t exporter[32];
  expandLabel(t->secret, "exp master", hash, 32, exporter, 32);
  memcpy(t->secret, exporter, 32);
  memset(t->clientSecret, 0, 32);
  memset(t->serverSecret, 0, 32);
  t->state = TLS13_DONE;
  return 0;
}

static uint8_t onMessage(Tls13 *t, const uint8_t *msg, size_t len, uint8_t *out, size_t *outLen) {
  if (t->state == TLS13_WAIT_HELLO)
    return msg[0] == MSG_SERVER_HELLO ? onServerHello(t, msg, len) : ALERT_UNEXPECTED;
  switch (msg[0]) {
    case MSG_FINISHED: return onFinished(t, msg, len, out, outLen);
    case MSG_EXTENSIONS: t->sawExtensions = true; break;
    case MSG_CERT_REQUEST:
      if (len < 5 || msg[4]) return ALERT_ILLEGAL;  // only later requests carry a context
      t->certRequested = true;
      break;
    case MSG_CERTIFICATE: t->sawCertificate = true; break;
    case MSG_CERT_VERIFY: break;  // not checked, see tls13.h
    default: return ALERT_UNEXPECTED;
  }
  br_sha256_update(&t->transcript, msg, len);
  return 0;
}

static bool failWith(Tls13 *t, uint8_t alert, uint8_t *out, size_t *outLen) {
  uint8_t body[2] = {2, alert};
  if (t->state == TLS13_WAIT_HELLO) {
    memcpy(out, "\x15\x03\x03\0\x02", 5);
    memcpy(out + 5, body, 2);
    *outLen = 7;
  } else {
    *outLen = sealRecord(&t->tx, REC_ALERT, body, 2, out);
  }
  t->alert = alert;
  t->state = TLS13_FAILED;
  return false;
}

bool tls13_handshake(Tls13 *t, uint8_t *in, size_t len, uint8_t *out, size_t *outLen) {
  // Messages can span records, so their contents are moved together at the start of `in`:
  // [read, filled) holds what has not been handled yet.
  size_t pos = 0, read = 0, filled = 0;
  *outLen = 0;
  if (t->state != TLS13_WAIT_HELLO && t->state != TLS13_WAIT_FINISHED) return false;
  while (pos < len && t->state != TLS13_DONE) {
    if (len - pos < 5 || len - pos - 5 < get16(in + pos + 3)) return failWith(t, ALERT_DECODE, out, outLen);
    uint8_t *data = in + pos + 5, type = in[pos];
    size_t n = get16(in + pos + 3);
    pos += 5 + n;
    if (type == REC_CCS) {  // means nothing in TLS 1.3, some servers still send it
      if (n != 1 || data[0] != 1) return failWith(t, ALERT_UNEXPECTED, out, outLen);
      continue;
    }
    if (type == REC_DATA && t->state == TLS13_WAIT_FINISHED) {
      type = openRecord(&t->rx, data - 5, &n);
      if (!type) return failWith(t, ALERT_BAD_MAC, out, outLen);
    } else if (type == REC_HANDSHAKE && t->state != TLS13_WAIT_HELLO) {
      return failWith(t, ALERT_UNEXPECTED, out, outLen);  // must be encrypted by now
    }
    if (type == REC_ALERT) {
      t->alert = n >= 2 ? data[1] : 0;
      if (t->state == TLS13_WAIT_HELLO)
        t->refused = t->alert == ALERT_VERSION || t->alert == ALERT_HANDSHAKE || t->alert == ALERT_SECURITY ||
                     t->alert == ALERT_ILLEGAL || t->alert == ALERT_DECODE;
      t->state = TLS13_FAILED;
      return false;
    }
    if (type != REC_HANDSHAKE) return failWith(t, ALERT_UNEXPECTED, out, outLen);
    memmove(in + filled, data, n);
    filled += n;
    while (filled - read >= 4 && t->state != TLS13_DONE) {
      const uint8_t *msg = in + read;
      size_t size = 4 + ((size_t)msg[1] << 16 | get16(msg + 2));
      if (filled - read < size) break;
      bool hello = t->state == TLS13_WAIT_HELLO;
      uint8_t alert = onMessage(t, msg, size, out, outLen);
      if (alert) return failWith(t, alert, out, outLen);
      read += size;
      // The keys change after these two, so nothing may follow in the same record.
      if ((hello || t->state == TLS13_DONE) && read != filled)
        return failWith(t, ALERT_UNEXPECTED, out, outLen);
    }
  }
  if (read != filled) return failWith(t, ALERT_DECODE, out, outLen);  // cut off
  // The server could send data before our answer, but in PEAP it has no reason to, and the
  // chip's code would then forget to send that answer.
  return pos == len || failWith(t, ALERT_UNEXPECTED, out, outLen);
}

int tls13_open(Tls13 *t, uint8_t *in, size_t len) {
  size_t pos = 0, filled = 0;
  if (t->state != TLS13_DONE) return -1;
  while (pos < len) {
    if (len - pos < 5 || len - pos - 5 < get16(in + pos + 3)) break;
    uint8_t *data = in + pos + 5, type = in[pos];
    size_t n = get16(in + pos + 3);
    pos += 5 + n;
    if (type != REC_DATA) break;
    type = openRecord(&t->rx, data - 5, &n);
    if (type == REC_DATA) {
      memmove(in + filled, data, n);
      filled += n;
    } else if (type != REC_HANDSHAKE || (n && data[0] == MSG_KEY_UPDATE)) {
      break;  // an alert, a fake, or new keys (never needed for a login this short)
    }           // else a session ticket, which we don't use
    if (pos == len) return filled;
  }
  t->state = TLS13_FAILED;
  return -1;
}

size_t tls13_seal(Tls13 *t, const uint8_t *data, size_t len, uint8_t *out) {
  if (t->state != TLS13_DONE || len > 16384) return 0;
  return sealRecord(&t->tx, REC_DATA, data, len, out);
}

bool tls13_export(const Tls13 *t, const char *label, const uint8_t *context, size_t contextLen,
                  uint8_t *out, size_t len) {
  uint8_t empty[32], hash[32], secret[32];
  if (t->state != TLS13_DONE || strlen(label) > 32) return false;
  sha256("", 0, empty);
  expandLabel(t->secret, label, empty, 32, secret, 32);
  sha256(context, contextLen, hash);
  expandLabel(secret, "exporter", hash, 32, out, len);
  return true;
}
