// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Jahred Love. All rights reserved.

/** @file
 * What tls.jdll gives the VM: sessions on the vendored Mbed TLS, through the table net_tls_ops,
 * its data symbol `jello_tls_ops`. Jello code makes configurations with the library's own
 * exports, so a program using TLS imports it, and fails to load without it, and its bundle
 * carries it; no other program loads it. The VM finds the table among the libraries of the
 * module securing a socket, and keeps it with the session. */

#ifndef JELLO_INTERNAL_TLS_H
#define JELLO_INTERNAL_TLS_H

#include <jello/jdll.h>

#include <stddef.h>
#include <stdint.h>

enum {
  NET_TLS_WANT_READ = -1,  /**< To go on once its socket can be read. */
  NET_TLS_WANT_WRITE = -2, /**< To go on once its socket can be written. */
  NET_TLS_FAILED = -3,     /**< Failed, for the reason `error` gives. */
  NET_TLS_ERRORS = 200000, /**< Added to the negated Mbed TLS error. */
};

typedef struct net_tls net_tls;

#define NET_TLS_OPS_VERSION 3u

typedef struct net_tls_ops {
  uint32_t version; /**< NET_TLS_OPS_VERSION. */
  const jello_jdll_handle_class* config_class;
  int (*datagram)(const void* config); /**< Whether a configuration is DTLS's. */
  net_tls* (*open)(void* config, int fd, const uint8_t* host, uint32_t len, int32_t* err);
  /** Whether a DTLS listener's datagram is a ClientHello with a valid cookie, for its sender's
   * transport ID; 0 with any reply to send back in `out`, or -1 for no DTLS server's config. */
  int (*hello)(void* config, const uint8_t* in, uint32_t len, const uint8_t* id, uint32_t id_len,
               uint8_t* out, uint32_t cap, uint32_t* out_len);
  /** A DTLS server's session on a socket connected to the hello's sender, which reads it first. */
  net_tls* (*accept)(void* config, int fd, const uint8_t* id, uint32_t id_len,
                     const uint8_t* hello, uint32_t hello_len, int32_t* err);
  int (*handshake)(net_tls* s);
  int (*read)(net_tls* s, uint8_t* buf, uint32_t max);
  int (*write)(net_tls* s, const uint8_t* data, uint32_t len);
  int32_t (*error)(const net_tls* s);
  uint64_t (*deadline)(const net_tls* s); /**< When DTLS's timer is due, on proc_now's clock. */
  void (*close)(net_tls* s, int notify);
  void (*error_text)(int32_t code, char* out, size_t size);
  /** Whether a read would find data the session already holds, with nothing more to read. */
  int (*pending)(const net_tls* s);
} net_tls_ops;

#endif
