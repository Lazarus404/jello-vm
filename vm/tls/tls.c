// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Jahred Love. All rights reserved.

/** @file
 * tls.jdll: TLS for Jello code, on the vendored Mbed TLS (third_party/mbedtls-3.5.1). It exports
 * configurations to Jello code, and to the VM's net.c, through the table `jello_tls_ops`
 * (jello/internal/tls.h), the sessions it runs on a stream's socket once its handshake starts.
 *
 * A configuration is one side's: a server's certificate chain and private key, or the
 * certificates a client trusts, which it checks the server's chain and name against. It never
 * changes once made, so a handle copied to another process shares it. A session belongs to its
 * socket, so it moves with it; its socket is non-blocking, and a call that cannot go on returns
 * what it waits for, for net.c to park its process until then. Mbed TLS's errors become net_error
 * codes from NET_TLS_ERRORS, and its socket errors errno values.
 *
 * A datagram configuration runs DTLS over a connected UDP socket instead. Its sessions keep
 * Mbed TLS's retransmission timer, which net.c reads to wake its process when the timer is due.
 * A DTLS server's configuration also holds the key of its HelloVerifyRequest cookies, so a
 * listener can answer a ClientHello without keeping anything for it, and open a session only
 * for a client that returns a valid cookie. */
#include <jello/internal/entropy.h>
#include <jello/internal/platform.h>
#include <jello/internal/sockets.h>
#include <jello/internal/tls.h>

#include "crypto.h"

#include <mbedtls/build_info.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/pk.h>
#include <mbedtls/ssl.h>
#include <mbedtls/ssl_cookie.h>
#include <mbedtls/x509_crt.h>

#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#include <wincrypt.h>
#else
static const char* const SYSTEM_CERTIFICATES[] = {
    "/etc/ssl/cert.pem",                  /* macOS, Alpine, the BSDs */
    "/etc/ssl/certs/ca-certificates.crt", /* Debian, Ubuntu */
    "/etc/pki/tls/certs/ca-bundle.crt",   /* Fedora, RHEL */
    "/etc/ssl/ca-bundle.pem",             /* openSUSE */
};
#endif

typedef struct net_tls_config {
  jdl_refs refs;
  int server;
  int datagram; /**< DTLS over UDP, else TLS over TCP. */
  mbedtls_ssl_config conf;
  mbedtls_ssl_cookie_ctx cookies; /**< A DTLS server's HelloVerifyRequest cookies. */
  mbedtls_x509_crt certs;
  mbedtls_pk_context key; /**< A server's private key. */
} net_tls_config;

struct net_tls {
  mbedtls_ssl_context ssl;
  net_tls_config* config; /**< Held while the session lives. */
  int fd;
  int sys_err; /**< The errno of the last send or receive that failed. */
  int32_t err; /**< Why the last call failed, as a net_error code. */
  uint64_t timer; /**< When DTLS's retransmission timer is due, on the VM's clock; 0 when off. */
  uint8_t* hello; /**< A DTLS server's first ClientHello, which the listener received. */
  size_t hello_len;
};

/** The VM's clock: CLOCK_MONOTONIC in nanoseconds, as proc_now reads it. */
static uint64_t now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000u + (uint64_t)t.tv_nsec;
}

static void set_timer(void* ctx, uint32_t intermediate, uint32_t final) {
  net_tls* s = (net_tls*)ctx;
  (void)intermediate;
  s->timer = final ? now() + (uint64_t)final * 1000000u : 0;
}

static int get_timer(void* ctx) {
  net_tls* s = (net_tls*)ctx;
  return !s->timer ? -1 : now() >= s->timer ? 2 : 0;
}

static int random_bytes(void* unused, unsigned char* out, size_t len) {
  return jello_entropy(out, len) ? 0 : MBEDTLS_ERR_ERROR_GENERIC_ERROR;
}

static void config_free(void* payload) {
  if(!jdl_release(payload)) return;
  net_tls_config* t = (net_tls_config*)payload;
  mbedtls_ssl_config_free(&t->conf);
  mbedtls_x509_crt_free(&t->certs);
  mbedtls_pk_free(&t->key);
  mbedtls_ssl_cookie_free(&t->cookies);
  free(t);
}

static const jello_jdll_handle_class CONFIG_CLASS = {"TLS configuration", config_free, jdl_retain};

unsigned char* tls_with_nul(const uint8_t* pem, uint32_t len, size_t* out_len) {
  unsigned char* s = (unsigned char*)malloc((size_t)len + 1);
  if(!s) return NULL;
  if(len) memcpy(s, pem, len);
  s[len] = '\0';
  *out_len = (size_t)len + 1;
  return s;
}

int tls_parse_certificates(mbedtls_x509_crt* certs, const unsigned char* pem, size_t len) {
  int ret = mbedtls_x509_crt_parse(certs, pem, len);
  return ret > 0 ? MBEDTLS_ERR_X509_CERT_UNKNOWN_FORMAT : ret;
}

int tls_system_certificates(mbedtls_x509_crt* certs) {
  int ret = MBEDTLS_ERR_X509_FILE_IO_ERROR;
  const char* file = getenv("SSL_CERT_FILE");
  const char* dirs = getenv("SSL_CERT_DIR");
  if(file && !*file) file = NULL;
  if(dirs && !*dirs) dirs = NULL;
  if(file || dirs) {
    if(file) ret = mbedtls_x509_crt_parse_file(certs, file);
    for(const char* dir = dirs; dir && *dir;) {
      const char* end = strchr(dir, JELLO_PATH_LIST_SEP);
      size_t len = end ? (size_t)(end - dir) : strlen(dir);
      char path[4096];
      if(len > 0 && len < sizeof path) {
        memcpy(path, dir, len);
        path[len] = '\0';
        int got = mbedtls_x509_crt_parse_path(certs, path);
        if(got < 0) ret = got;
      }
      dir = end ? end + 1 : dir + len;
    }
  } else {
#ifdef _WIN32
    HCERTSTORE store = CertOpenSystemStoreA(0, "ROOT");
    for(PCCERT_CONTEXT cert = NULL; store && (cert = CertEnumCertificatesInStore(store, cert));) {
      if(cert->dwCertEncodingType & X509_ASN_ENCODING)
        mbedtls_x509_crt_parse_der(certs, cert->pbCertEncoded, cert->cbCertEncoded);
    }
    if(store) CertCloseStore(store, 0);
#else
    size_t n = sizeof SYSTEM_CERTIFICATES / sizeof SYSTEM_CERTIFICATES[0];
    struct stat st;
    for(size_t i = 0; i < n && !certs->version; i++) {
      if(stat(SYSTEM_CERTIFICATES[i], &st) != 0) continue;
      ret = mbedtls_x509_crt_parse_file(certs, SYSTEM_CERTIFICATES[i]);
    }
#endif
  }
  return certs->version ? 0 : ret < 0 ? ret : MBEDTLS_ERR_X509_CERT_UNKNOWN_FORMAT;
}

static uint32_t config_bytes(const net_tls_config* t, size_t key_len) {
  size_t n = sizeof(net_tls_config) + key_len;
  for(const mbedtls_x509_crt* crt = &t->certs; crt && crt->version; crt = crt->next) {
    n += sizeof(mbedtls_x509_crt) + crt->raw.len;
  }
  return n > UINT32_MAX ? UINT32_MAX : (uint32_t)n;
}

static net_tls_config* make_config(jdlo_ctx* c, uint32_t* bytes, int32_t* err) {
  int server = jdl_arg_bool(c, 0);
  int datagram = jdl_arg_bool(c, 1);
  size_t first_len = 0, key_len = 0;
  net_tls_config* t = (net_tls_config*)calloc(1, sizeof(net_tls_config));
  unsigned char* first =
      t ? tls_with_nul(jdl_arg_bytes_data(c, 2), jdl_arg_bytes_len(c, 2), &first_len) : NULL;
  unsigned char* key =
      first && server ? tls_with_nul(jdl_arg_bytes_data(c, 3), jdl_arg_bytes_len(c, 3), &key_len)
                      : NULL;
  if(!first || (server && !key)) {
    free(first);
    free(t);
    *err = ENOMEM;
    return NULL;
  }
  t->refs = 1;
  t->server = server;
  t->datagram = datagram;
  mbedtls_ssl_config_init(&t->conf);
  mbedtls_x509_crt_init(&t->certs);
  mbedtls_pk_init(&t->key);
  mbedtls_ssl_cookie_init(&t->cookies);
  int side = server ? MBEDTLS_SSL_IS_SERVER : MBEDTLS_SSL_IS_CLIENT;
  int transport = datagram ? MBEDTLS_SSL_TRANSPORT_DATAGRAM : MBEDTLS_SSL_TRANSPORT_STREAM;
  int ret = mbedtls_ssl_config_defaults(&t->conf, side, transport, MBEDTLS_SSL_PRESET_DEFAULT);
  mbedtls_ssl_conf_rng(&t->conf, random_bytes, NULL);
  if(server) {
    if(!ret) ret = tls_parse_certificates(&t->certs, first, first_len);
    if(!ret) ret = mbedtls_pk_parse_key(&t->key, key, key_len, NULL, 0, random_bytes, NULL);
    if(!ret) ret = mbedtls_pk_check_pair(&t->certs.pk, &t->key, random_bytes, NULL);
    if(!ret) ret = mbedtls_ssl_conf_own_cert(&t->conf, &t->certs, &t->key);
    if(!ret && datagram) ret = mbedtls_ssl_cookie_setup(&t->cookies, random_bytes, NULL);
    if(!ret && datagram) {
      mbedtls_ssl_conf_dtls_cookies(&t->conf, mbedtls_ssl_cookie_write, mbedtls_ssl_cookie_check,
                                    &t->cookies);
    }
  } else {
    if(!ret) {
      ret = first_len > 1 ? tls_parse_certificates(&t->certs, first, first_len)
                          : tls_system_certificates(&t->certs);
    }
    mbedtls_ssl_conf_authmode(&t->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&t->conf, &t->certs, NULL);
  }
  mbedtls_platform_zeroize(key, key_len);
  free(key);
  free(first);
  if(ret) {
    config_free(t);
    *err = NET_TLS_ERRORS - ret;
    return NULL;
  }
  *bytes = config_bytes(t, key_len);
  return t;
}

static int bio_send(void* ctx, const unsigned char* buf, size_t len) {
  net_tls* s = (net_tls*)ctx;
  for(;;) {
    ssize_t n = jello_send(s->fd, buf, len);
    if(n >= 0) return (int)n;
    if(errno == EINTR) continue;
    if(errno == EAGAIN || errno == EWOULDBLOCK) return MBEDTLS_ERR_SSL_WANT_WRITE;
    s->sys_err = errno;
    return MBEDTLS_ERR_NET_SEND_FAILED;
  }
}

static int bio_recv(void* ctx, unsigned char* buf, size_t len) {
  net_tls* s = (net_tls*)ctx;
  if(s->hello) {
    size_t n = s->hello_len < len ? s->hello_len : len;
    memcpy(buf, s->hello, n);
    free(s->hello);
    s->hello = NULL;
    return (int)n;
  }
  for(;;) {
    ssize_t n = jello_recv(s->fd, buf, len);
    if(n >= 0) return (int)n;
    if(errno == EINTR) continue;
    if(errno == EAGAIN || errno == EWOULDBLOCK) return MBEDTLS_ERR_SSL_WANT_READ;
    s->sys_err = errno;
    return MBEDTLS_ERR_NET_RECV_FAILED;
  }
}

/** A session on FD; a client's checks the server's name against HOST, and a DTLS server's
 * cookies are bound to its client's transport ID, ID. */
static net_tls* new_session(net_tls_config* t, int fd, const uint8_t* host, uint32_t len,
                            const uint8_t* id, uint32_t id_len, int32_t* err) {
  net_tls* s = (net_tls*)calloc(1, sizeof(net_tls));
  char* name = s ? (char*)malloc((size_t)len + 1) : NULL;
  if(!name) {
    free(s);
    *err = ENOMEM;
    return NULL;
  }
  memcpy(name, host, len);
  name[len] = '\0';
  mbedtls_ssl_init(&s->ssl);
  int ret = mbedtls_ssl_setup(&s->ssl, &t->conf);
  if(!ret && !t->server) ret = mbedtls_ssl_set_hostname(&s->ssl, name);
  if(!ret && id) ret = mbedtls_ssl_set_client_transport_id(&s->ssl, id, id_len);
  free(name);
  if(ret) {
    mbedtls_ssl_free(&s->ssl);
    free(s);
    *err = NET_TLS_ERRORS - ret;
    return NULL;
  }
  s->fd = fd;
  mbedtls_ssl_set_bio(&s->ssl, s, bio_send, bio_recv, NULL);
  if(t->datagram) mbedtls_ssl_set_timer_cb(&s->ssl, s, set_timer, get_timer);
  jdl_retain(t);
  s->config = t;
  return s;
}

/** A session on FD; a client needs HOST. A DTLS server's sessions open only through accept. */
static net_tls* open_session(void* config, int fd, const uint8_t* host, uint32_t len,
                             int32_t* err) {
  net_tls_config* t = (net_tls_config*)config;
  if(t->server ? t->datagram : !len) {
    *err = EINVAL;
    return NULL;
  }
  return new_session(t, fd, host, len, NULL, 0, err);
}

static uint32_t be16(const uint8_t* p) { return (uint32_t)p[0] << 8 | p[1]; }
static uint32_t be24(const uint8_t* p) { return (uint32_t)p[0] << 16 | be16(p + 1); }

/** Whether a listener's datagram IN, from the client whose transport ID is ID, is a ClientHello
 * returning a valid cookie. A ClientHello without one gets a HelloVerifyRequest in OUT instead,
 * and anything else no reply; -1 when CONFIG is no DTLS server's. Its offsets are RFC 6347's
 * record and handshake headers, as Mbed TLS checks them. */
static int check_hello(void* config, const uint8_t* in, uint32_t len, const uint8_t* id,
                       uint32_t id_len, uint8_t* out, uint32_t cap, uint32_t* out_len) {
  net_tls_config* t = (net_tls_config*)config;
  *out_len = 0;
  if(!t->server || !t->datagram) return -1;
  /* Record: type 0, version 1, epoch 3, sequence 5, length 11. Handshake: type 13, length 14,
   * sequence 17, fragment offset 19, fragment length 22. ClientHello: version 25, random 27,
   * session ID 59, then the cookie. */
  if(len < 61 || in[0] != MBEDTLS_SSL_MSG_HANDSHAKE || be16(in + 3) != 0 ||
     in[13] != MBEDTLS_SSL_HS_CLIENT_HELLO || be24(in + 19) != 0) {
    return 0;
  }
  uint32_t sid_len = in[59];
  if(61 + sid_len > len) return 0;
  uint32_t cookie_len = in[60 + sid_len];
  if(61 + sid_len + cookie_len > len) return 0;
  if(!mbedtls_ssl_cookie_check(&t->cookies, in + 61 + sid_len, cookie_len, id, id_len)) return 1;
  if(cap < 28) return 0;
  memcpy(out, in, 25);
  out[13] = MBEDTLS_SSL_HS_HELLO_VERIFY_REQUEST;
  out[25] = 0xfe; /* DTLS 1.0, as RFC 6347 asks of a HelloVerifyRequest. */
  out[26] = 0xff;
  unsigned char* p = out + 28;
  if(mbedtls_ssl_cookie_write(&t->cookies, &p, out + cap, id, id_len)) return 0;
  uint32_t n = (uint32_t)(p - out);
  out[27] = (uint8_t)(n - 28);
  for(int i = 0; i < 3; i++) out[14 + i] = out[22 + i] = (uint8_t)((n - 25) >> (16 - 8 * i));
  out[11] = (uint8_t)((n - 13) >> 8);
  out[12] = (uint8_t)(n - 13);
  *out_len = n;
  return 0;
}

/** A DTLS server's session on FD, connected to the client whose transport ID is ID, which reads
 * HELLO, the ClientHello its listener checked, first. */
static net_tls* accept_session(void* config, int fd, const uint8_t* id, uint32_t id_len,
                               const uint8_t* hello, uint32_t hello_len, int32_t* err) {
  net_tls_config* t = (net_tls_config*)config;
  uint8_t* copy = (uint8_t*)malloc(hello_len ? hello_len : 1);
  if(!copy) {
    *err = ENOMEM;
    return NULL;
  }
  net_tls* s = new_session(t, fd, (const uint8_t*)"", 0, id, id_len, err);
  if(!s) {
    free(copy);
    return NULL;
  }
  memcpy(copy, hello, hello_len);
  s->hello = copy;
  s->hello_len = hello_len;
  return s;
}

static int result(net_tls* s, int ret) {
  if(ret >= 0) return ret;
  if(ret == MBEDTLS_ERR_SSL_WANT_READ) return NET_TLS_WANT_READ;
  if(ret == MBEDTLS_ERR_SSL_WANT_WRITE) return NET_TLS_WANT_WRITE;
  int net = ret == MBEDTLS_ERR_NET_SEND_FAILED || ret == MBEDTLS_ERR_NET_RECV_FAILED;
  s->err = net && s->sys_err ? s->sys_err : NET_TLS_ERRORS - ret;
  return NET_TLS_FAILED;
}

static int handshake(net_tls* s) { return result(s, mbedtls_ssl_handshake(&s->ssl)); }

static int read_data(net_tls* s, uint8_t* buf, uint32_t max) {
  int ret = mbedtls_ssl_read(&s->ssl, buf, max);
  if(ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || ret == MBEDTLS_ERR_SSL_CONN_EOF) return 0;
  return result(s, ret);
}

static int write_data(net_tls* s, const uint8_t* data, uint32_t len) {
  return result(s, mbedtls_ssl_write(&s->ssl, data, len));
}

static int32_t error(const net_tls* s) { return s->err; }

static int pending(const net_tls* s) { return mbedtls_ssl_check_pending(&s->ssl); }
static int datagram(const void* config) { return ((const net_tls_config*)config)->datagram; }
static uint64_t deadline(const net_tls* s) { return s->timer; }

static void close_session(net_tls* s, int notify) {
  if(notify) mbedtls_ssl_close_notify(&s->ssl);
  mbedtls_ssl_free(&s->ssl);
  config_free(s->config);
  free(s->hello);
  free(s);
}

static void error_text(int32_t code, char* out, size_t size) {
  mbedtls_strerror(NET_TLS_ERRORS - code, out, size);
}

JELLO_JDLL_EXPORT const net_tls_ops jello_tls_ops = {
    NET_TLS_OPS_VERSION, &CONFIG_CLASS, datagram,   open_session, check_hello, accept_session,
    handshake,           read_data,     write_data, error,        deadline,    close_session,
    error_text,          pending,
};

static void tls_version(jdlo_ctx* c) {
  static const char VERSION[] = MBEDTLS_VERSION_STRING_FULL;
  jdl_return_bytes_copy(c, (const uint8_t*)VERSION, (uint32_t)(sizeof VERSION - 1));
}

static void tls_config(jdlo_ctx* c) {
  uint32_t bytes = 0;
  int32_t err = 0;
  net_tls_config* t = make_config(c, &bytes, &err);
  if(t) jdl_return_handle(c, &CONFIG_CLASS, t, bytes);
  else jdl_return_value(c, jello_make_i32(err));
}

#define B (uint8_t)JELLO_T_BOOL
#define Y (uint8_t)JELLO_T_BYTES
#define I (uint8_t)JELLO_T_I32
#define L (uint8_t)JELLO_T_I64
#define D (uint8_t)JELLO_T_DYNAMIC

static const jello_jdll_export TLS_EXPORTS[] = {
    {"tls_version", tls_version, Y, 0, {0}, 0},
    {"tls_config", tls_config, D, 4, {B, B, Y, Y}, JELLO_JDLL_BLOCKING},
    CRYPTO_EXPORTS};

JELLO_JDLL_LIBRARY(tls, TLS_EXPORTS);
