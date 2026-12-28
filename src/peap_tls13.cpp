#include "peap_tls13.h"
#include <Arduino.h>
#include <StackThunk.h>
#include <new>
#include <osapi.h>
#include "tls13.h"

static PeapTls useVersion = PEAP_TLS_ORIGINAL;
static PeapTlsResult result = PEAP_TLS_UNKNOWN;
static uint32_t attempt = 0;  // counts peapTlsUse() calls

void peapTlsUse(PeapTls version) {
  useVersion = version;
  result = PEAP_TLS_UNKNOWN;
  attempt++;
}
PeapTlsResult peapTls13Result() { return result; }
unsigned peapTlsStackUsed() { return stack_thunk_get_refcnt() ? stack_thunk_get_max_usage() : 0; }

// ---------- what the library expects ----------
// These match libwpa.a and libwpa2.a of SDK 2.2.x, checked in their machine code.
struct wpabuf {
  size_t size, used;
  uint8_t *ext;  // the data, or null when it follows this struct
};
struct tls_keys {
  const uint8_t *master;
  size_t masterLen;
  const uint8_t *clientRandom;
  size_t clientRandomLen;
  const uint8_t *serverRandom;
  size_t serverRandomLen;
};
extern "C" {
wpabuf *wpabuf_alloc(size_t len);
void wpabuf_free(wpabuf *buf);
}
static uint8_t *dataOf(const wpabuf *buf) { return buf->ext ? buf->ext : (uint8_t *)(buf + 1); }

// ---------- running tls13.c ----------
// The library's connections start with a pointer; ours with this, which can't be one.
#define OURS 0x33316C74
struct Connection {
  uint32_t mark, attempt;
  Tls13 tls;
};
// The library may close a connection late, when the next attempt is already running.
static void report(const Connection *conn, PeapTlsResult r) {
  if (conn->attempt == attempt) result = r;
}
static bool ours(const void *conn) { return conn && ((const Connection *)conn)->mark == OURS; }

// The system's stack is too small for the elliptic curve, so all of tls13.c runs on the
// separate one that BearSSL uses for HTTPS. That exists between add_ref and del_ref.
struct Job {
  enum { HELLO, HANDSHAKE, OPEN, SEAL, EXPORT } what;
  Tls13 *tls;
  uint8_t *in;
  size_t inLen;
  uint8_t *out;
  size_t outLen;
  int result;
};
extern "C" {
void peapTlsJob(Job *job) {
  switch (job->what) {
    case Job::HELLO: job->outLen = tls13_hello(job->tls, job->in, job->out); break;
    case Job::HANDSHAKE: tls13_handshake(job->tls, job->in, job->inLen, job->out, &job->outLen); break;
    case Job::OPEN: job->result = tls13_open(job->tls, job->in, job->inLen); break;
    case Job::SEAL: job->outLen = tls13_seal(job->tls, job->in, job->inLen, job->out); break;
    case Job::EXPORT: {
      // RFC 9427: PEAP's keys are the start of 128 bytes, so ask for all of them.
      static const uint8_t PEAP_TYPE = 25;
      uint8_t all[128];
      job->result = job->outLen <= sizeof(all) &&
                    tls13_export(job->tls, "EXPORTER_EAP_TLS_Key_Material", &PEAP_TYPE, 1, all, sizeof(all));
      if (job->result) memcpy(job->out, all, job->outLen);
      memset(all, 0, sizeof(all));
      break;
    }
  }
}
make_stack_thunk(peapTlsJob);
void thunk_peapTlsJob(Job *job);
}

// ---------- the wrapped functions ----------
extern "C" {
void *__real_tls_connection_init(void *ctx);
void *__wrap_tls_connection_init(void *ctx) {
  if (useVersion != PEAP_TLS_1_3) return __real_tls_connection_init(ctx);
  // Running out of memory should fail the login, not restart the device.
  if (!stack_thunk_get_refcnt() && ESP.getMaxFreeBlockSize() < 6200 + 2048) return nullptr;
  Connection *conn = new (std::nothrow) Connection;
  if (!conn) return nullptr;
  stack_thunk_add_ref();
  conn->mark = OURS;
  conn->attempt = attempt;
  conn->tls.state = Tls13::TLS13_START;
  return conn;
}

void __real_tls_connection_deinit(void *ctx, void *conn);
void __wrap_tls_connection_deinit(void *ctx, void *conn) {
  if (!ours(conn)) return __real_tls_connection_deinit(ctx, conn);
  // Some servers just end the login when they don't like our first message.
  if (((Connection *)conn)->tls.state == Tls13::TLS13_WAIT_HELLO) report((Connection *)conn, PEAP_TLS_REFUSED);
  memset(conn, 0, sizeof(Connection));
  delete (Connection *)conn;
  stack_thunk_del_ref();
}

int __real_tls_connection_set_params(void *ctx, void *conn, const void *params);
int __wrap_tls_connection_set_params(void *ctx, void *conn, const void *params) {
  return ours(conn) ? 0 : __real_tls_connection_set_params(ctx, conn, params);
}

int __real_tls_connection_established(void *ctx, void *conn);
int __wrap_tls_connection_established(void *ctx, void *conn) {
  return ours(conn) ? ((Connection *)conn)->tls.state == Tls13::TLS13_DONE
                    : __real_tls_connection_established(ctx, conn);
}

int __real_tls_connection_get_failed(void *ctx, void *conn);
int __wrap_tls_connection_get_failed(void *ctx, void *conn) {
  return ours(conn) ? ((Connection *)conn)->tls.state == Tls13::TLS13_FAILED
                    : __real_tls_connection_get_failed(ctx, conn);
}

int __real_tls_connection_resumed(void *ctx, void *conn);
int __wrap_tls_connection_resumed(void *ctx, void *conn) {
  return ours(conn) ? 0 : __real_tls_connection_resumed(ctx, conn);
}

int __real_tls_connection_shutdown(void *ctx, void *conn);
int __wrap_tls_connection_shutdown(void *ctx, void *conn) {
  if (!ours(conn)) return __real_tls_connection_shutdown(ctx, conn);
  ((Connection *)conn)->tls.state = Tls13::TLS13_START;  // the next login begins afresh
  return 0;
}

int __real_tls_get_cipher(void *ctx, void *conn, char *buf, size_t len);
int __wrap_tls_get_cipher(void *ctx, void *conn, char *buf, size_t len) {
  if (!ours(conn)) return __real_tls_get_cipher(ctx, conn, buf, len);
  strlcpy(buf, "TLS_AES_128_GCM_SHA256", len);
  return 0;
}

// Only the randoms are asked for, to make a session ID.
int __real_tls_connection_get_keys(void *ctx, void *conn, tls_keys *keys);
int __wrap_tls_connection_get_keys(void *ctx, void *conn, tls_keys *keys) {
  if (!ours(conn)) return __real_tls_connection_get_keys(ctx, conn, keys);
  const Tls13 &t = ((Connection *)conn)->tls;
  if (t.state != Tls13::TLS13_DONE) return -1;
  // There is no master key to give, and the key derivation above never needs it.
  *keys = {t.serverRandom, 0, t.clientRandom, 32, t.serverRandom, 32};
  return 0;
}

int __real_tls_connection_prf(void *ctx, void *conn, const char *label, int serverFirst, uint8_t *out,
                              size_t len);
int __wrap_tls_connection_prf(void *ctx, void *conn, const char *label, int serverFirst, uint8_t *out,
                              size_t len) {
  if (!ours(conn)) return __real_tls_connection_prf(ctx, conn, label, serverFirst, out, len);
  Job job = {Job::EXPORT, &((Connection *)conn)->tls, nullptr, 0, out, len, 0};
  thunk_peapTlsJob(&job);
  if (!job.result) memset(out, 0, len);
  return 0;  // on -1 the library would try TLS 1.0's method; zeros just fail the login
}

wpabuf *__real_tls_connection_handshake(void *ctx, void *conn, const wpabuf *in, wpabuf **app);
wpabuf *__wrap_tls_connection_handshake(void *ctx, void *conn, const wpabuf *in, wpabuf **app) {
  if (!ours(conn)) return __real_tls_connection_handshake(ctx, conn, in, app);
  Tls13 &t = ((Connection *)conn)->tls;
  if (app) *app = nullptr;
  static_assert(TLS13_HELLO_MAX >= TLS13_REPLY_MAX, "one size is used for both");
  wpabuf *out = wpabuf_alloc(TLS13_HELLO_MAX);
  if (!out) {
    t.state = Tls13::TLS13_FAILED;
    return nullptr;
  }
  Job job = {Job::HANDSHAKE, &t, nullptr, 0, dataOf(out), 0, 0};
  uint8_t random[64];
  if (t.state == Tls13::TLS13_START) {
    os_get_random(random, sizeof(random));  // from the radio's noise
    job.what = Job::HELLO;
    job.in = random;
  } else {
    // This is the library's own copy, which it frees next, so it can be decrypted in place.
    job.in = dataOf(in);
    job.inLen = in->used;
  }
  thunk_peapTlsJob(&job);
  memset(random, 0, sizeof(random));
  if (t.refused) report((Connection *)conn, PEAP_TLS_REFUSED);
  if (t.state == Tls13::TLS13_DONE) report((Connection *)conn, PEAP_TLS_WORKED);
  out->used = job.outLen;
  return out;  // when empty, the library frees it and acknowledges the packet
}

wpabuf *__real_tls_connection_encrypt(void *ctx, void *conn, const wpabuf *in);
wpabuf *__wrap_tls_connection_encrypt(void *ctx, void *conn, const wpabuf *in) {
  if (!ours(conn)) return __real_tls_connection_encrypt(ctx, conn, in);
  wpabuf *out = wpabuf_alloc(in->used + TLS13_SEAL_OVERHEAD);
  if (!out) return nullptr;
  Job job = {Job::SEAL, &((Connection *)conn)->tls, dataOf(in), in->used, dataOf(out), 0, 0};
  thunk_peapTlsJob(&job);
  out->used = job.outLen;
  if (out->used) return out;
  wpabuf_free(out);
  return nullptr;
}

wpabuf *__real_tls_connection_decrypt(void *ctx, void *conn, const wpabuf *in);
wpabuf *__wrap_tls_connection_decrypt(void *ctx, void *conn, const wpabuf *in) {
  if (!ours(conn)) return __real_tls_connection_decrypt(ctx, conn, in);
  Job job = {Job::OPEN, &((Connection *)conn)->tls, dataOf(in), in->used, nullptr, 0, 0};
  thunk_peapTlsJob(&job);
  if (job.result < 0) return nullptr;
  wpabuf *out = wpabuf_alloc(job.result);
  if (!out) return nullptr;
  memcpy(dataOf(out), job.in, job.result);
  out->used = job.result;
  return out;
}

// TLS 1.3 servers can send session tickets in a packet of their own. The library would
// take that for a broken login message; returning 1 makes it acknowledge the packet.
int __real_eap_peer_tls_decrypt(void *sm, void **ssl, const wpabuf *in, wpabuf **out);
int __wrap_eap_peer_tls_decrypt(void *sm, void **ssl, const wpabuf *in, wpabuf **out) {
  int result = __real_eap_peer_tls_decrypt(sm, ssl, in, out);
  if (result || !ours(ssl[0]) || (*out)->used) return result;
  wpabuf_free(*out);
  *out = nullptr;
  return 1;
}
}
