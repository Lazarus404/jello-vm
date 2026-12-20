// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Jahred Love. All rights reserved.

/* Random bytes and numbers from the system's entropy, which are fit for keys, nonces and tokens,
 * for std.crypto.Random. */

#include "std.h"

#include <jello/internal/entropy.h>

#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <pthread.h>
#endif

/** Entropy drawn from the system ahead of need, per thread, so that a short draw, such as a STUN
 * transaction id, costs no system call. Bytes are wiped as they are handed out. */
static _Thread_local struct {
  uint8_t bytes[256];
  size_t left;
} pool;

#ifndef _WIN32
static pthread_once_t watched = PTHREAD_ONCE_INIT;

/** Empties the pool of the thread that forked, the only one a child has, so that a child never
 * hands out its parent's bytes. */
static void forget(void) { memset(&pool, 0, sizeof pool); }

static void watch(void) { pthread_atfork(NULL, NULL, forget); }
#endif

/** Fills @p out with @p len bytes of the system's entropy, from this thread's pool when the draw
 * is short; 0 when the system has none. */
static int draw(void* out, size_t len) {
  if(len > sizeof pool.bytes) return jello_entropy(out, len);
#ifndef _WIN32
  pthread_once(&watched, watch);
#endif
  if(len > pool.left) {
    pool.left = 0;
    if(!jello_entropy(pool.bytes, sizeof pool.bytes)) return 0;
    pool.left = sizeof pool.bytes;
  }
  uint8_t* from = pool.bytes + sizeof pool.bytes - pool.left;
  memcpy(out, from, len);
  memset(from, 0, len);
  pool.left -= len;
  return 1;
}

void std_random_bytes(jdlo_ctx* c) {
  uint32_t len = (uint32_t)jdl_arg_i32(c, 0);
  uint8_t small[sizeof pool.bytes];
  uint8_t* out = len <= sizeof small ? small : (uint8_t*)malloc(len);
  if(!out) jdl_fail(c, "out of memory");
  else if(!draw(out, len)) jdl_fail(c, "the system has no entropy");
  else jdl_return_bytes_copy(c, out, len);
  if(out != small) free(out);
}

void std_random_int(jdlo_ctx* c) {
  int32_t low = jdl_arg_i32(c, 0);
  uint64_t range = (uint64_t)((int64_t)jdl_arg_i32(c, 1) - low) + 1;
  uint64_t least = (0 - range) % range, value;
  do {
    if(!draw(&value, sizeof value)) {
      jdl_fail(c, "the system has no entropy");
      return;
    }
  } while(value < least);
  jdl_return_i32(c, (int32_t)((int64_t)low + (int64_t)(value % range)));
}
