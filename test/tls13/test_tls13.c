// Runs src/tls13.c on a computer against OpenSSL's TLS 1.3 server. See run.sh.
#include <assert.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../../src/tls13.h"

#define LABEL "EXPORTER_EAP_TLS_Key_Material"
static uint8_t wire[1 << 17], out[512];
static int failures;
#define CHECK(c) ((c) ? 1 : (failures++, printf("  FAILED line %d: %s\n", __LINE__, #c), 0))

static SSL_CTX *makeServer(const char *kind, int chain, int maxVersion, bool askCert, const char *groups) {
  SSL_CTX *ctx = SSL_CTX_new(TLS_server_method());
  EVP_PKEY *key = !strcmp(kind, "rsa") ? EVP_RSA_gen(2048) : EVP_EC_gen("P-256");
  for (int i = 0; i <= chain; i++) {
    X509 *x = X509_new();
    ASN1_INTEGER_set(X509_get_serialNumber(x), i + 1);
    X509_gmtime_adj(X509_getm_notBefore(x), -3600);
    X509_gmtime_adj(X509_getm_notAfter(x), 86400);
    X509_set_pubkey(x, key);
    X509_sign(x, key, EVP_sha256());
    if (i) SSL_CTX_add_extra_chain_cert(ctx, x);
    else assert(SSL_CTX_use_certificate(ctx, x) == 1);
  }
  assert(SSL_CTX_use_PrivateKey(ctx, key) == 1);
  SSL_CTX_set_max_proto_version(ctx, maxVersion);
  if (groups) assert(SSL_CTX_set1_groups_list(ctx, groups) == 1);
  if (askCert) SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
  return ctx;
}

typedef struct { SSL *ssl; BIO *in, *out; } Server;
static Server openServer(SSL_CTX *ctx) {
  Server s = {SSL_new(ctx), BIO_new(BIO_s_mem()), BIO_new(BIO_s_mem())};
  SSL_set_bio(s.ssl, s.in, s.out);
  SSL_set_accept_state(s.ssl);
  return s;
}
static size_t drain(Server *s) {
  int n = BIO_read(s->out, wire, sizeof(wire));
  return n > 0 ? n : 0;
}
static size_t hello(Tls13 *t) {
  uint8_t random[64];
  RAND_bytes(random, 64);
  size_t n = tls13_hello(t, random, out);
  assert(n <= TLS13_HELLO_MAX);
  return n;
}
// ClientHello in, the server's whole flight out (in `wire`).
static size_t firstFlight(Server *s, Tls13 *t) {
  BIO_write(s->in, out, hello(t));
  SSL_do_handshake(s->ssl);
  return drain(s);
}

static void good(const char *name, SSL_CTX *ctx, int fragment) {
  printf("%s\n", name);
  Server s = openServer(ctx);
  if (fragment) SSL_set_max_send_fragment(s.ssl, fragment);
  Tls13 t;
  size_t n = firstFlight(&s, &t), outLen;
  if (!CHECK(tls13_handshake(&t, wire, n, out, &outLen))) {
    printf("  alert %d\n", t.alert);
    return;
  }
  printf("  server flight %zu bytes, reply %zu\n", n, outLen);
  CHECK(outLen <= TLS13_REPLY_MAX);
  BIO_write(s.in, out, outLen);
  if (!CHECK(SSL_do_handshake(s.ssl) == 1)) ERR_print_errors_fp(stdout);
  CHECK(SSL_version(s.ssl) == TLS1_3_VERSION);

  uint8_t type = 25, ours[128], theirs[128];
  CHECK(tls13_export(&t, LABEL, &type, 1, ours, 128));
  SSL_export_keying_material(s.ssl, theirs, 128, LABEL, strlen(LABEL), &type, 1, 1);
  CHECK(!memcmp(ours, theirs, 128));

  // Session tickets alone, then data both ways.
  n = drain(&s);
  if (n) CHECK(tls13_open(&t, wire, n) == 0);
  char text[2000], back[2100];
  for (int round = 1; round <= 300; round += 13) {
    size_t len = round * 6;
    memset(text, 'a' + round % 26, len);
    SSL_write(s.ssl, text, len);
    n = drain(&s);
    CHECK(tls13_open(&t, wire, n) == (int)len && !memcmp(wire, text, len));
    size_t sealed = tls13_seal(&t, (uint8_t *)text, len, wire);
    CHECK(sealed == len + TLS13_SEAL_OVERHEAD);
    BIO_write(s.in, wire, sealed);
    CHECK(SSL_read(s.ssl, back, sizeof(back)) == (int)len && !memcmp(back, text, len));
  }
  SSL_write(s.ssl, text, 100);
  n = drain(&s);
  wire[n / 2] ^= 1;
  CHECK(tls13_open(&t, wire, n) == -1);
  SSL_free(s.ssl);
}

static void refused(const char *name, SSL_CTX *ctx) {
  printf("%s\n", name);
  Server s = openServer(ctx);
  Tls13 t;
  size_t n = firstFlight(&s, &t), outLen;
  CHECK(n && !tls13_handshake(&t, wire, n, out, &outLen) && t.refused);
  printf("  alert %d\n", t.alert);
  SSL_free(s.ssl);
}

// Damaged input must fail cleanly; the sanitizers catch anything worse.
static void damaged(SSL_CTX *ctx, int rounds) {
  int accepted = 0, unexplained = 0;
  printf("%d damaged server flights\n", rounds);
  for (int i = 0; i < rounds; i++) {
    Server s = openServer(ctx);
    Tls13 t;
    size_t n = firstFlight(&s, &t), outLen, len = n;
    uint8_t *copy, old = 0;
    size_t at = 0;
    if (i % 3 == 0) {
      len = rand() % n;  // cut short
    } else {
      at = i % 3 == 1 ? rand() % 135 : rand() % n;  // the first ones are mostly the ServerHello
      old = wire[at];
      wire[at] = i % 3 == 1 ? old ^ 1 << rand() % 8 : rand();
    }
    copy = malloc(len);  // its own block, so reading past the end is noticed
    memcpy(copy, wire, len);
    if (tls13_handshake(&t, copy, len, out, &outLen) && t.state == TLS13_DONE) {
      accepted++;
      // Fine if nothing really changed, or only the version field of an unencrypted
      // record (the ServerHello at 0 and ChangeCipherSpec at 128), which is to be ignored.
      bool versionField = at == 1 || at == 2 || at == 129 || at == 130;
      if (i % 3 == 0 || (wire[at] != old && !versionField)) {
        unexplained++;
        printf("  accepted: byte %zu, %02x -> %02x\n", at, old, wire[at]);
      }
    }
    free(copy);
    SSL_free(s.ssl);
  }
  printf("  %d harmless changes accepted\n", accepted - unexplained);
  CHECK(!unexplained);
}

int main(void) {
  srand(1);
  setvbuf(stdout, NULL, _IONBF, 0);
  SSL_CTX *rsa = makeServer("rsa", 0, TLS1_3_VERSION, false, NULL);
  SSL_CTX *ec = makeServer("ec", 0, TLS1_3_VERSION, false, NULL);
  good("RSA certificate", rsa, 0);
  good("ECDSA certificate", ec, 0);
  good("Long chain, messages split over small records", makeServer("rsa", 5, TLS1_3_VERSION, false, NULL), 512);
  good("Server asks for a client certificate", makeServer("rsa", 0, TLS1_3_VERSION, true, NULL), 0);
  refused("Server has TLS 1.2 only", makeServer("rsa", 0, TLS1_2_VERSION, false, NULL));
  refused("Server has X25519 only", makeServer("rsa", 0, TLS1_3_VERSION, false, "X25519"));
  damaged(ec, 3000);
  printf(failures ? "%d FAILURES\n" : "all passed\n", failures);
  return failures != 0;
}
