// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Jahred Love. All rights reserved.

/** @file
 * Sockets for Jello code: TCP listeners and streams, and UDP sockets. Each is non-blocking and
 * watched by the poller from its making until its closing, so a call that would block parks only
 * its process, until the socket is ready or the call's time runs out.
 *
 * A socket belongs to one process, and only that process's calls may use it. A message or a new
 * process's body moves it: the copy takes it from its owner, whose handle then reads as closed,
 * and its receiver owns it once it takes the message, or the new process from its start. A
 * message never taken closes it, and one that cannot be sent gives it back. Copies of globals
 * and exit values hold one that is not theirs, which reads as closed. A socket closes when its
 * owner closes it or finishes, or else once its last handle is collected. A send-only copy of a
 * datagram socket, from net_sender, is a socket of its own to move and close, which sends from
 * the original's address and port and receives nothing.
 *
 * A call that fails returns null, an empty Bytes or false, and records why for the calling VM,
 * where net_error reads it: an errno value, a getaddrinfo error past NET_GAI, a TLS error past
 * NET_TLS_ERRORS, or one of NET_TIMEOUT and NET_CLOSED. Each call clears it first, so an empty
 * read with none recorded is the end of the stream. A net_read or net_receive_from whose last
 * argument is nonzero also ends on a message, recording NET_MESSAGE when one reaches the caller's
 * inbox before any data; the caller then receives the message, so nothing went wrong.
 *
 * A stream secured with net_tls_start carries its data through its TLS session from then on:
 * net_read and net_write go through it, and closing it tells the other end first. Sessions are
 * tls.jdll's (jello/internal/tls.h), which the calling module has loaded to make a
 * configuration.
 *
 * A connected UDP socket secured the same way runs DTLS: net_send sends one record and a
 * receive returns one, and the process parks no longer than the session's retransmission timer,
 * then runs the handshake again so that it resends its flight. net_dtls_accept answers
 * ClientHellos on a listener with HelloVerifyRequest cookies, keeping nothing for them; for a
 * hello returning a valid cookie, it opens a socket bound to the listener's address and connected
 * to its sender, whose session reads that hello first and finishes its handshake on the socket's
 * first receive or send. The listener must be bound shared, so that the two can share an
 * address. */

#ifdef __APPLE__
/* Names the IPv6 receive options that report hop limit and traffic class. */
#define __APPLE_USE_RFC_3542 1
#endif

#include <jello/internal/jdll_internal.h>
#include <jello/internal/proc_internal.h>
#include <jello/internal/sockets.h>

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __linux__
#include <linux/errqueue.h>
#endif

enum {
  NET_TIMEOUT = -1,     /* The call's time ran out. */
  NET_CLOSED = -2,      /* The socket is closed, or not the caller's. */
  NET_MESSAGE = -3,     /* A message reached the caller's inbox first. */
  NET_UNREACHABLE = -4, /* A Linux ICMP error reached an unconnected UDP socket. */
  NET_GAI = 100000,     /* Added to a getaddrinfo error. */
};

#define NET_READ_MAX (1u << 20)
#define NET_DATAGRAM_MAX (1u << 16) /* Room for any datagram, and any DTLS record's data. */
#define NET_HELLOS 16u              /* The ClientHellos a DTLS listener remembers accepting. */

typedef struct proc_socket {
  jdl_refs refs;
  int fd; /* -1 once closed; its owner's to change. */
  jello_process* owner;
  struct proc_socket* owned_prev; /* In its owner's `sockets`. */
  struct proc_socket* owned_next;
  struct sockaddr_storage peer; /* A stream's other end, or the last datagram's sender. */
  socklen_t peer_len;
  net_tls* tls; /* A secured stream's TLS session, else NULL; its owner's to change. */
  const net_tls_ops* tls_ops; /* The table of the TLS library that made `tls`. */
  int datagram;               /* Whether `tls` is DTLS's, whose reads are whole records. */
  int icmp; /* Whether ICMP errors for its datagrams reach it, through Linux's error queue. */
  int sender;  /* Whether it is a send-only duplicate of a datagram socket, made by net_sender. */
  int headers; /* Whether it notes each datagram's TTL and TOS, or hop limit and traffic class. */
  int connected; /* Whether it is a datagram socket connected to one peer. */
  /* An error that net_receive_many met after taking datagrams, for the next receive to report; 0
   * for none. */
  int pending;
  int32_t ttl; /* The last datagram's TTL or hop limit, -1 when it had none or `headers` is 0. */
  int32_t tos; /* The last datagram's TOS or traffic class, likewise. */
  /* The address, ICMP type and code of the last ICMP error taken from that queue and not yet
   * given out; none while `unreachable_len` is 0. */
  struct sockaddr_storage unreachable;
  socklen_t unreachable_len;
  uint8_t unreachable_type;
  uint8_t unreachable_code;
  uint32_t unreachable_info; /* The error's extra data: the next-hop MTU. */
  /* A DTLS listener's last NET_HELLOS accepted ClientHellos, by their random bytes, so that one
   * resent before its socket opened opens no second; NULL before its first. */
  uint64_t* hellos;
  uint32_t hellos_next;
} proc_socket;

struct proc_socket_list {
  struct proc_socket_list* next;
  uint32_t len;
  uint32_t cap;
  proc_socket* at[];
};

static pthread_mutex_t net_lock = PTHREAD_MUTEX_INITIALIZER;

static _Thread_local uint8_t* read_buf;
static _Thread_local uint32_t read_buf_cap;

static __attribute__((noinline)) uint8_t* read_buffer(uint32_t max) {
  if(read_buf_cap < max) {
    uint8_t* grown = (uint8_t*)realloc(read_buf, max);
    if(!grown) return NULL;
    read_buf = grown;
    read_buf_cap = max;
  }
  return read_buf;
}

static jello_process* owner_of(const proc_socket* k) {
  return __atomic_load_n(&k->owner, __ATOMIC_ACQUIRE);
}

static void set_owner(proc_socket* k, jello_process* p) {
  __atomic_store_n(&k->owner, p, __ATOMIC_RELEASE);
}

static void adopt(proc_socket* k, jello_process* p) {
  proc_retain(p);
  k->owned_prev = NULL;
  k->owned_next = p->sockets;
  if(p->sockets) p->sockets->owned_prev = k;
  p->sockets = k;
  set_owner(k, p);
}

static void disown(proc_socket* k) {
  if(k->owned_prev) k->owned_prev->owned_next = k->owned_next;
  else k->owner->sockets = k->owned_next;
  if(k->owned_next) k->owned_next->owned_prev = k->owned_prev;
  k->owned_prev = k->owned_next = NULL;
  set_owner(k, NULL);
}

static const net_tls_ops* tls_library(const jello_bc_module* m) {
  const jello_jdll_handle* const* handles = (const jello_jdll_handle* const*)m->jdll_handles;
  for(uint32_t i = 0; i < m->njdll_handles; i++) {
    const net_tls_ops* ops = (const net_tls_ops*)jello_jdll_symbol(handles[i], "jello_tls_ops");
    if(ops && ops->version == NET_TLS_OPS_VERSION) return ops;
  }
  return NULL;
}

static void free_socket(void* payload) {
  if(!jdl_release(payload)) return;
  proc_socket* k = (proc_socket*)payload;
  pthread_mutex_lock(&net_lock);
  jello_process* owner = k->owner;
  if(owner) disown(k);
  pthread_mutex_unlock(&net_lock);
  if(owner && k->fd >= 0) proc_poll_leave(owner->sched, k->fd);
  if(k->tls) k->tls_ops->close(k->tls, 0);
  if(k->fd >= 0) jello_sock_close(k->fd);
  if(owner) proc_release(owner);
  free(k->hellos);
  free(k);
}

const jello_jdll_handle_class proc_socket_class = {"socket", free_socket, jdl_retain};

int proc_socket_note(struct proc_socket_list** list, void* payload) {
  struct proc_socket_list* l = *list;
  if(!l || l->len == l->cap) {
    uint32_t cap = l ? l->cap * 2 : 4;
    l = (struct proc_socket_list*)realloc(l, sizeof *l + sizeof(proc_socket*) * cap);
    if(!l) return 0;
    if(!*list) {
      l->next = NULL;
      l->len = 0;
    }
    l->cap = cap;
    *list = l;
  }
  l->at[l->len++] = (proc_socket*)payload;
  return 1;
}

void proc_sockets_pack(const jello_vm* vm, struct proc_socket_list** list) {
  struct proc_socket_list* l = *list;
  jello_process* from = vm ? vm->proc : NULL;
  uint32_t kept = 0;
  pthread_mutex_lock(&net_lock);
  for(uint32_t i = 0; from && i < l->len; i++) {
    proc_socket* k = l->at[i];
    if(k->owner != from || k->fd < 0) continue;
    disown(k);
    jdl_retain(k);
    l->at[kept++] = k;
  }
  pthread_mutex_unlock(&net_lock);
  /* A socket leaves the sender's poll set as it leaves the sender. */
  for(uint32_t i = 0; i < kept; i++) proc_poll_leave(from->sched, l->at[i]->fd);
  for(uint32_t i = 0; i < kept; i++) proc_release(from);
  l->len = kept;
  if(!kept) {
    free(l);
    *list = NULL;
  }
}

void proc_sockets_take(jello_process* p, struct proc_socket_list** list) {
  struct proc_socket_list* chain = __atomic_exchange_n(list, NULL, __ATOMIC_ACQ_REL);
  if(!chain) return;
  if(p) {
    pthread_mutex_lock(&net_lock);
    for(struct proc_socket_list* l = chain; l; l = l->next) {
      for(uint32_t i = 0; i < l->len; i++) {
        if(l->at[i]->fd >= 0) adopt(l->at[i], p);
      }
    }
    pthread_mutex_unlock(&net_lock);
  }
  while(chain) {
    struct proc_socket_list* l = chain;
    chain = l->next;
    for(uint32_t i = 0; i < l->len; i++) {
      proc_socket* k = l->at[i];
      if(!p && k->fd >= 0) {
        jello_sock_close(k->fd);
        k->fd = -1;
      }
      free_socket(k);
    }
    free(l);
  }
}

void proc_sockets_join(struct proc_socket_list** into, struct proc_socket_list** from) {
  struct proc_socket_list* last = *from;
  while(last->next) last = last->next;
  last->next = *into;
  *into = *from;
  *from = NULL;
}

static void close_locked(proc_socket* k, jello_process* p) {
  disown(k);
  int fd = k->fd;
  net_tls* tls = k->tls;
  const net_tls_ops* ops = k->tls_ops;
  k->fd = -1;
  k->tls = NULL;
  pthread_mutex_unlock(&net_lock);
  if(tls) ops->close(tls, 1);
  proc_poll_close(p->vm, fd);
  jello_sock_close(fd);
  proc_release(p);
}

void proc_sockets_end(jello_process* p) {
  for(;;) {
    pthread_mutex_lock(&net_lock);
    if(!p->sockets) break;
    close_locked(p->sockets, p);
  }
  pthread_mutex_unlock(&net_lock);
}

static void failed(jdlo_ctx* c, int32_t err) { c->vm->net_error = err; }

/* Whether P may read K: P owns it, it is open, and it is not a send-only copy. */
static int readable_by(const proc_socket* k, const jello_process* p) {
  return owner_of(k) == p && k->fd >= 0 && !k->sender;
}

/* The descriptor of argument 0, when this process owns that socket; a send-only duplicate counts
 * only when SENDING. */
static int arg_fd_of(jdlo_ctx* c, jello_process** p, proc_socket** k, int sending) {
  failed(c, 0);
  *p = proc_self_or_fail(c);
  *k = *p ? (proc_socket*)proc_arg_handle(c, 0, &proc_socket_class) : NULL;
  if(!*k) return -1;
  int fd = owner_of(*k) == *p && (sending || !(*k)->sender) ? (*k)->fd : -1;
  if(fd < 0) failed(c, NET_CLOSED);
  return fd;
}

static int arg_fd(jdlo_ctx* c, jello_process** p, proc_socket** k) { return arg_fd_of(c, p, k, 0); }

/* As arg_fd, but a send-only copy counts too. */
static int arg_send_fd(jdlo_ctx* c, jello_process** p, proc_socket** k) {
  return arg_fd_of(c, p, k, 1);
}

void vm_net_wait_any(jdlo_ctx* c) {
  jello_process* p = proc_self_or_fail(c);
  jello_value value = jdl_arg_value(c, 0);
  jello_array* sources = jello_is_ptr(value) ? (jello_array*)jello_as_ptr(value) : NULL;
  if(!p || !sources || sources->h.kind != JELLO_OBJ_ARRAY) {
    if(!c->failed) jdl_fail(c, "net_wait_any needs sources");
    return;
  }
  int* fds = sources->length ? (int*)malloc((size_t)sources->length * sizeof *fds) : NULL;
  if(sources->length && !fds) {
    jdl_fail(c, "out of memory");
    return;
  }
  for(uint32_t i = 0; i < sources->length; i++) {
    jello_value source = ((jello_value*)sources->data)[i];
    jello_enum* e = jello_is_ptr(source) ? (jello_enum*)jello_as_ptr(source) : NULL;
    if(!e || e->h.kind != JELLO_OBJ_ENUM || e->nfields != 1) {
      free(fds);
      jdl_fail(c, "net_wait_any source is not an enum");
      return;
    }
    jello_value handle = e->fields[0];
    jello_handle* h = jello_is_ptr(handle) ? (jello_handle*)jello_as_ptr(handle) : NULL;
    proc_socket* k = h && h->h.kind == JELLO_OBJ_HANDLE && h->cls == &proc_socket_class
                         ? (proc_socket*)h->payload
                         : NULL;
    if(!k || !readable_by(k, p)) {
      free(fds);
      jdl_fail(c, "net_wait_any source is closed");
      return;
    }
    if(k->tls && k->tls_ops->pending(k->tls)) { /* Data its session holds needs no wait. */
      free(fds);
      jdl_return_i32(c, (int32_t)i);
      return;
    }
    fds[i] = k->fd;
  }
  uint32_t index = 0, ready = 0;
  jello_trap_code trap = proc_poll_wait_any(c->vm, fds, sources->length,
                                            proc_deadline(jdl_arg_i32(c, 1)), &index, &ready);
  free(fds);
  if(trap) proc_trap(c, trap);
  else jdl_return_i32(c, ready & PROC_FD_MESSAGE ? -1 : ready ? (int32_t)index : -2);
}

static void free_pollset(void* payload) {
  if(jdl_release(payload)) proc_pollset_free((proc_pollset*)payload);
}

static const jello_jdll_handle_class proc_pollset_class = {"poll", free_pollset, jdl_retain};

/* Argument 0 as the caller's own poll set; NULL, having failed, otherwise. */
static proc_pollset* arg_pollset(jdlo_ctx* c, jello_process** p) {
  *p = proc_self_or_fail(c);
  proc_pollset* set = *p ? (proc_pollset*)proc_arg_handle(c, 0, &proc_pollset_class) : NULL;
  if(set && set->owner != *p) {
    jdl_fail(c, "net_poll: the poll set is another process's");
    return NULL;
  }
  return set;
}

/* The descriptor of argument 1, a socket of P's that may be in a poll set: neither a send-only
 * copy nor secured, since a TLS session can hold data its socket no longer reports; -1, having
 * failed, otherwise. */
static int member_fd(jdlo_ctx* c, jello_process* p) {
  proc_socket* k = (proc_socket*)proc_arg_handle(c, 1, &proc_socket_class);
  if(!k) return -1;
  if(!readable_by(k, p) || k->tls) {
    jdl_fail(c, "net_poll: the socket is closed, secured, a send-only copy or another process's");
    return -1;
  }
  return k->fd;
}

void vm_net_poll_new(jdlo_ctx* c) {
  if(!proc_self_or_fail(c)) return;
  proc_pollset* set = proc_pollset_new(c->vm);
  if(set) jdl_return_handle(c, &proc_pollset_class, set, (uint32_t)sizeof *set);
  else jdl_fail(c, "out of memory");
}

/* Adds the socket under argument 2, the key the set's waits report it by. */
void vm_net_poll_add(jdlo_ctx* c) {
  jello_process* p;
  proc_pollset* set = arg_pollset(c, &p);
  int fd = set ? member_fd(c, p) : -1;
  int32_t key = jdl_arg_i32(c, 2);
  if(fd < 0) return;
  if(key < 0) jdl_fail(c, "net_poll_add: a key is never negative");
  else if(proc_pollset_add(c->vm, set, fd, key)) jdl_return_bool(c, 1);
  else jdl_fail(c, "net_poll_add: the socket is in a poll set already, or cannot join one");
}

/* A closed or secured socket has left every set already, so taking it out is false rather than a
 * misuse. */
void vm_net_poll_remove(jdlo_ctx* c) {
  jello_process* p;
  proc_pollset* set = arg_pollset(c, &p);
  proc_socket* k = set ? (proc_socket*)proc_arg_handle(c, 1, &proc_socket_class) : NULL;
  if(k && (k->fd < 0 || k->tls)) jdl_return_bool(c, 0);
  else if(k && member_fd(c, p) >= 0) jdl_return_bool(c, proc_pollset_remove(c->vm, set, k->fd));
}

/* Returns the key of a readable socket, -1 when a message reached the inbox first, or -2 when
 * argument 1's milliseconds passed first. */
void vm_net_poll_wait(jdlo_ctx* c) {
  jello_process* p;
  proc_pollset* set = arg_pollset(c, &p);
  if(!set) return;
  int32_t key;
  jello_trap_code trap = proc_pollset_wait(c->vm, set, proc_deadline(jdl_arg_i32(c, 1)), &key);
  if(trap) proc_trap(c, trap);
  else jdl_return_i32(c, key);
}

static int watch_fd(jello_vm* vm, int fd, int stream) {
  int watched = 0;
#ifdef SO_NOSIGPIPE
  int one = 1;
  int quiet = setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one) == 0;
#else
  int quiet = 1;
#endif
  if(quiet && jello_sock_nonblocking(fd) == 0) {
    if(stream) jello_sock_nodelay(fd);
    proc_poll_open(vm, fd, &watched);
  }
  if(!watched) {
    int err = errno ? errno : EMFILE;
    jello_sock_close(fd);
    errno = err;
  }
  return watched;
}

static int open_fd(jello_vm* vm, int family, int type) {
  int fd = jello_sock_open(family, type);
  if(fd >= 0 && type == SOCK_DGRAM) jello_sock_datagram(fd);
  return fd >= 0 && watch_fd(vm, fd, type == SOCK_STREAM) ? fd : -1;
}

static void close_fd(jello_vm* vm, int fd) {
  proc_poll_close(vm, fd);
  jello_sock_close(fd);
}

/* A socket for FD, to PEER when it has one, or NULL with FD closed. */
static proc_socket* new_socket(jdlo_ctx* c, int fd, const struct sockaddr* peer,
                               socklen_t peer_len) {
  proc_socket* k = (proc_socket*)calloc(1, sizeof(proc_socket));
  if(!k) {
    close_fd(c->vm, fd);
    jdl_fail(c, "out of memory");
    return NULL;
  }
  k->refs = 1;
  k->fd = fd;
  if(peer && (size_t)peer_len <= sizeof k->peer) {
    memcpy(&k->peer, peer, (size_t)peer_len);
    k->peer_len = peer_len;
  }
  return k;
}

/* Gives K to P and returns its handle. */
static void return_new(jdlo_ctx* c, jello_process* p, proc_socket* k) {
  pthread_mutex_lock(&net_lock);
  adopt(k, p);
  pthread_mutex_unlock(&net_lock);
  jdl_return_handle(c, &proc_socket_class, k, (uint32_t)sizeof(proc_socket));
}

static void return_socket(jdlo_ctx* c, jello_process* p, int fd, const struct sockaddr* peer,
                          socklen_t peer_len) {
  proc_socket* k = new_socket(c, fd, peer, peer_len);
  if(k) return_new(c, p, k);
}

static int await(jdlo_ctx* c, int fd, uint32_t events, uint64_t deadline) {
  uint32_t ready = 0;
  jello_trap_code trap = proc_poll_wait(c->vm, fd, events, deadline, &ready);
  if(trap) proc_trap(c, trap);
  else if(ready & PROC_FD_CLOSED) failed(c, NET_CLOSED);
  else if(ready & PROC_FD_MESSAGE) failed(c, NET_MESSAGE);
  else if(!ready) failed(c, NET_TIMEOUT);
  return !trap && ready && !(ready & (PROC_FD_CLOSED | PROC_FD_MESSAGE));
}

static int retry(jdlo_ctx* c, int fd, uint32_t events, uint64_t deadline) {
  if(errno == EINTR) return 1;
  if(errno == EAGAIN || errno == EWOULDBLOCK) return await(c, fd, events, deadline);
  failed(c, errno);
  return 0;
}

/* Linux makes each ICMP error reaching a socket that takes them its pending error, which the next
 * call returns once in place of its own result: so a send failing otherwise than by waiting is
 * made once more, failing again only for a cause of its own. */
static int send_retry(jdlo_ctx* c, const proc_socket* k, int fd, int* again) {
  if(k->icmp && !*again && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
    *again = 1;
    return 1;
  }
  return retry(c, fd, PROC_FD_WRITE, 0);
}

/* `also` adds PROC_FD_MESSAGE to the wait, or nothing. The wait ends by DTLS's retransmission
 * timer too, when sooner than DEADLINE, and then goes on, so that the session runs again and
 * resends its flight. */
static int tls_retry(jdlo_ctx* c, const proc_socket* k, int fd, int r, uint64_t deadline,
                     uint32_t also) {
  uint64_t timer = k->tls_ops->deadline(k->tls);
  uint64_t until = !deadline ? timer : !timer ? deadline : timer < deadline ? timer : deadline;
  uint32_t events = r == NET_TLS_WANT_READ    ? PROC_FD_READ
                    : r == NET_TLS_WANT_WRITE ? PROC_FD_WRITE
                                              : 0;
  if(events) {
    if(await(c, fd, events | also, until)) return 1;
    uint64_t now = proc_now();
    if(c->vm->net_error == NET_TIMEOUT && timer && now >= timer && (!deadline || now < deadline)) {
      failed(c, 0);
      return 1;
    }
    return 0;
  }
  failed(c, k->tls_ops->error(k->tls));
  return 0;
}

typedef struct net_addrs {
  struct addrinfo* list;
  struct addrinfo one;
  struct sockaddr_storage addr;
} net_addrs;

static void addrs_free(net_addrs* a) {
  if(a->list != &a->one) freeaddrinfo(a->list);
}

/* Completes ADDRESS, zeroed with its host in place, with FAMILY and PORT as a received one has
 * them, the length byte included where there is one; returns its length. */
static socklen_t fill_address(struct sockaddr_storage* address, int family, int32_t port) {
  socklen_t len;
  if(family == AF_INET) {
    struct sockaddr_in* in = (struct sockaddr_in*)address;
    in->sin_family = AF_INET;
    in->sin_port = htons((uint16_t)port);
    len = (socklen_t)sizeof *in;
  } else {
    struct sockaddr_in6* in6 = (struct sockaddr_in6*)address;
    in6->sin6_family = AF_INET6;
    in6->sin6_port = htons((uint16_t)port);
    len = (socklen_t)sizeof *in6;
  }
#ifdef SIN6_LEN
  address->ss_len = (uint8_t)len;
#endif
  return len;
}

static int numeric(net_addrs* a, const char* host, int32_t port, int type) {
  memset(&a->addr, 0, sizeof a->addr);
  memset(&a->one, 0, sizeof a->one);
  if(inet_pton(AF_INET, host, &((struct sockaddr_in*)&a->addr)->sin_addr) == 1)
    a->one.ai_addrlen = fill_address(&a->addr, AF_INET, port);
  else if(inet_pton(AF_INET6, host, &((struct sockaddr_in6*)&a->addr)->sin6_addr) == 1)
    a->one.ai_addrlen = fill_address(&a->addr, AF_INET6, port);
  else return 0;
  a->one.ai_family = a->addr.ss_family;
  a->one.ai_socktype = type;
  a->one.ai_addr = (struct sockaddr*)&a->addr;
  a->list = &a->one;
  return 1;
}

static int resolve(jdlo_ctx* c, int hi, int pi, int type, int passive, net_addrs* a) {
  uint32_t len = jdl_arg_bytes_len(c, hi);
  const uint8_t* data = jdl_arg_bytes_data(c, hi);
  int32_t port = jdl_arg_i32(c, pi);
  char host[256];
  if(len >= sizeof host || (len && memchr(data, '\0', len)) || port < 0 || port > 65535) {
    failed(c, EINVAL);
    return 0;
  }
  if(len) memcpy(host, data, len);
  host[len] = '\0';
  if(len && numeric(a, host, port, type)) return 1;
  if(!jello_sockets_start()) {
    failed(c, EIO);
    return 0;
  }
  char service[16];
  snprintf(service, sizeof service, "%d", (int)port);
  struct addrinfo hints;
  memset(&hints, 0, sizeof hints);
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = type;
  hints.ai_flags = AI_NUMERICSERV | (passive ? AI_PASSIVE : 0);
  int err = getaddrinfo(len ? host : NULL, service, &hints, &a->list);
  if(err) {
#ifdef EAI_SYSTEM
    failed(c, err == EAI_SYSTEM ? errno : NET_GAI + err);
#else
    failed(c, NET_GAI + err);
#endif
    return 0;
  }
  return 1;
}

/* Whether ADDRESS is an IPv4 address in IPv6 form. */
static int v4_mapped(const struct sockaddr* address) {
  return address->sa_family == AF_INET6 &&
         IN6_IS_ADDR_V4MAPPED(&((const struct sockaddr_in6*)address)->sin6_addr);
}

/* A socket of TYPE bound to A, taking IPv6 only when V6ONLY, or -1 with *ERR set. */
static int bind_one(jdlo_ctx* c, const struct addrinfo* a, int type, int v6only, int* err) {
  int fd = open_fd(c->vm, a->ai_family, type);
  if(fd < 0) {
    *err = errno;
    return -1;
  }
  jello_sock_reuse_addr(fd, type);
  if((a->ai_family == AF_INET6 && jello_sock_v6only(fd, v6only) < 0) ||
     (jdl_arg_bool(c, 2) && jello_sock_reuse_port(fd) < 0) ||
     jello_bind(fd, a->ai_addr, (socklen_t)a->ai_addrlen) < 0 ||
     (type == SOCK_STREAM && jello_listen(fd, 1024) < 0)) {
    *err = errno;
    close_fd(c->vm, fd);
    return -1;
  }
  return fd;
}

static void bound(jdlo_ctx* c, int type) {
  failed(c, 0);
  jello_process* p = proc_self_or_fail(c);
  net_addrs ai;
  if(!p) return;
  if(!resolve(c, 0, 1, type, 1, &ai)) {
    jdl_return_null(c);
    return;
  }
  int fd = -1;
  int err = EADDRNOTAVAIL;
  /* An IPv6 host takes IPv6 only, so an IPv4 socket may share its port; with no host, the first
   * wildcard keeps the platform's reach, IPv4 included where it is IPv6. */
  int v6only = jdl_arg_bytes_len(c, 0) != 0;
  for(struct addrinfo* a = ai.list; a && fd < 0; a = a->ai_next)
    fd = bind_one(c, a, type, v6only, &err);
  addrs_free(&ai);
  if(fd >= 0) {
    return_socket(c, p, fd, NULL, 0);
    return;
  }
  failed(c, err);
  jdl_return_null(c);
}

void vm_net_tcp_listen(jdlo_ctx* c) { bound(c, SOCK_STREAM); }

void vm_net_udp_bind(jdlo_ctx* c) { bound(c, SOCK_DGRAM); }

/* Sets option NAME at LEVEL on socket FD to VALUE, returning whether it took. */
static void udp_option(jdlo_ctx* c, int fd, int level, int name, int value) {
#ifdef _WIN32
  int ok = setsockopt(JELLO_SOCKET(fd), level, name, (const char*)&value, sizeof value) == 0;
#else
  int ok = setsockopt(fd, level, name, &value, sizeof value) == 0;
#endif
  jdl_return_bool(c, ok);
}

/* Socket argument 0's address family, or 0 when it is closed or has none. */
static int udp_family(jdlo_ctx* c, int* fd, proc_socket** k) {
  jello_process* p;
  struct sockaddr_storage address;
  socklen_t len = sizeof address;
  *fd = arg_fd(c, &p, k);
  if(*fd < 0 || jello_getsockname(*fd, (struct sockaddr*)&address, &len) < 0) return 0;
  return address.ss_family;
}

void vm_net_udp_dont_fragment(jdlo_ctx* c) {
  proc_socket* k;
  int fd, family = udp_family(c, &fd, &k), on = jdl_arg_bool(c, 1);
#if defined(IP_MTU_DISCOVER) && defined(IP_PMTUDISC_DO)
  if(family == AF_INET) {
    udp_option(c, fd, IPPROTO_IP, IP_MTU_DISCOVER, on ? IP_PMTUDISC_DO : IP_PMTUDISC_DONT);
    return;
  }
#elif defined(IP_DONTFRAG)
  if(family == AF_INET) {
    udp_option(c, fd, IPPROTO_IP, IP_DONTFRAG, on);
    return;
  }
#elif defined(IP_DONTFRAGMENT)
  if(family == AF_INET) {
    udp_option(c, fd, IPPROTO_IP, IP_DONTFRAGMENT, on);
    return;
  }
#endif
#ifdef IPV6_DONTFRAG
  if(family == AF_INET6) {
    udp_option(c, fd, IPPROTO_IPV6, IPV6_DONTFRAG, on);
    return;
  }
#endif
  jdl_return_bool(c, 0);
}

void vm_net_udp_hop_limit(jdlo_ctx* c) {
  proc_socket* k;
  int fd, family = udp_family(c, &fd, &k), n = jdl_arg_i32(c, 1);
  if(!family || n < 1 || n > 255) jdl_return_bool(c, 0);
  else if(family == AF_INET6) udp_option(c, fd, IPPROTO_IPV6, IPV6_UNICAST_HOPS, n);
  else udp_option(c, fd, IPPROTO_IP, IP_TTL, n);
}

void vm_net_udp_traffic_class(jdlo_ctx* c) {
  proc_socket* k;
  int fd, family = udp_family(c, &fd, &k), n = jdl_arg_i32(c, 1);
  if(!family || n < 0 || n > 255) jdl_return_bool(c, 0);
#ifdef IPV6_TCLASS
  else if(family == AF_INET6) udp_option(c, fd, IPPROTO_IPV6, IPV6_TCLASS, n);
#else
  else if(family == AF_INET6) jdl_return_bool(c, 0);
#endif
  else udp_option(c, fd, IPPROTO_IP, IP_TOS, n);
}

#ifndef _WIN32
/* The room a datagram's TTL and TOS, or hop limit and traffic class, take in its control data. */
#define NET_CONTROL (CMSG_SPACE(sizeof(int)) * 2)

/* Notes in TTL and TOS the TTL and TOS, or the hop limit and traffic class, that the datagram MSG
 * describes came with: -1 for one it came without. */
static void note_headers(struct msghdr* msg, int* ttl, int* tos) {
  *ttl = *tos = -1;
  for(struct cmsghdr* m = CMSG_FIRSTHDR(msg); m; m = CMSG_NXTHDR(msg, m)) {
    size_t size = m->cmsg_len - CMSG_LEN(0);
    int value;
    if(size == 1) value = *CMSG_DATA(m);
    else if(size >= sizeof value) memcpy(&value, CMSG_DATA(m), sizeof value);
    else continue;
    /* Linux names the IPv4 values by the option, the BSDs by the option that asked for them. */
    if(m->cmsg_level == IPPROTO_IP) {
      if(m->cmsg_type == IP_TTL || m->cmsg_type == IP_RECVTTL) *ttl = value;
      else if(m->cmsg_type == IP_TOS || m->cmsg_type == IP_RECVTOS) *tos = value;
    }
#if defined(IPV6_HOPLIMIT) && defined(IPV6_TCLASS)
    else if(m->cmsg_level == IPPROTO_IPV6) {
      if(m->cmsg_type == IPV6_HOPLIMIT) *ttl = value;
      else if(m->cmsg_type == IPV6_TCLASS) *tos = value;
    }
#endif
  }
}

/* Receives a datagram on FD as recvfrom does, and notes in TTL and TOS the TTL and TOS, or the hop
 * limit and traffic class, it came with: -1 for one it came without. */
static ssize_t recv_headers(int fd, void* buf, size_t len, struct sockaddr* from,
                            socklen_t* from_len, int* ttl, int* tos) {
  union {
    struct cmsghdr align;
    char bytes[NET_CONTROL];
  } control;
  struct iovec io = {buf, len};
  struct msghdr msg;
  memset(&msg, 0, sizeof msg);
  msg.msg_name = from;
  msg.msg_namelen = *from_len;
  msg.msg_iov = &io;
  msg.msg_iovlen = 1;
  msg.msg_control = control.bytes;
  msg.msg_controllen = sizeof control.bytes;
  ssize_t n = recvmsg(fd, &msg, 0);
  if(n < 0) return n;
  *from_len = msg.msg_namelen;
  note_headers(&msg, ttl, tos);
  return n;
}
#endif

/* Takes the oldest ICMP error from FD's Linux error queue into K's slot; 0 when there is none. */
static int udp_unreachable(proc_socket* k, int fd) {
#ifdef __linux__
  char control[CMSG_SPACE(sizeof(struct sock_extended_err) + sizeof(struct sockaddr_in6))];
  struct sockaddr_storage to;
  struct msghdr msg;
  memset(&msg, 0, sizeof msg);
  msg.msg_name = &to;
  msg.msg_namelen = sizeof to;
  msg.msg_control = control;
  msg.msg_controllen = sizeof control;
  if(recvmsg(fd, &msg, MSG_ERRQUEUE | MSG_DONTWAIT) < 0) return 0;
  for(struct cmsghdr* m = CMSG_FIRSTHDR(&msg); m; m = CMSG_NXTHDR(&msg, m)) {
    if((m->cmsg_level != IPPROTO_IP || m->cmsg_type != IP_RECVERR) &&
       (m->cmsg_level != IPPROTO_IPV6 || m->cmsg_type != IPV6_RECVERR))
      continue;
    const struct sock_extended_err* error = (const struct sock_extended_err*)CMSG_DATA(m);
    if(error->ee_origin != SO_EE_ORIGIN_ICMP && error->ee_origin != SO_EE_ORIGIN_ICMP6) continue;
    memcpy(&k->unreachable, &to, msg.msg_namelen);
    k->unreachable_len = msg.msg_namelen;
    k->unreachable_type = error->ee_type;
    k->unreachable_code = error->ee_code;
    k->unreachable_info = error->ee_info;
    return 1;
  }
  return 1; /* An entry of another origin, taken all the same. */
#else
  (void)k;
  (void)fd;
  return 0;
#endif
}

/* Lets ICMP errors for the datagrams an unconnected socket sends reach it, or stops them, dropping
 * any waiting; false where Linux's error queue is missing, and for connected or secured sockets. */
void vm_net_udp_report_unreachable(jdlo_ctx* c) {
  proc_socket* k;
  int fd, family = udp_family(c, &fd, &k), on = jdl_arg_bool(c, 1);
#ifdef __linux__
  struct sockaddr_storage peer;
  socklen_t peer_len = sizeof peer;
  if(family && !k->tls && getpeername(fd, (struct sockaddr*)&peer, &peer_len) < 0 &&
     setsockopt(fd, family == AF_INET6 ? IPPROTO_IPV6 : IPPROTO_IP,
                family == AF_INET6 ? IPV6_RECVERR : IP_RECVERR, &on, sizeof on) == 0) {
    k->icmp = on;
    if(!on) {
      while(udp_unreachable(k, fd)) {}
      k->unreachable_len = 0;
    }
    jdl_return_bool(c, 1);
    return;
  }
#else
  (void)k;
  (void)fd;
  (void)family;
  (void)on;
#endif
  jdl_return_bool(c, 0);
}

/* Has a plain UDP socket note the TTL and TOS, or hop limit and traffic class, of each datagram
 * it receives, or stop; false where the platform cannot, for a secured socket, and on Windows. */
void vm_net_udp_report_headers(jdlo_ctx* c) {
  proc_socket* k;
  int fd, family = udp_family(c, &fd, &k), on = jdl_arg_bool(c, 1), ok = 0;
#ifndef _WIN32
  if(family && !k->tls) {
    if(family == AF_INET6) {
#if defined(IPV6_RECVHOPLIMIT) && defined(IPV6_RECVTCLASS)
      ok = setsockopt(fd, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, &on, sizeof on) == 0 &&
           setsockopt(fd, IPPROTO_IPV6, IPV6_RECVTCLASS, &on, sizeof on) == 0;
#endif
    } else {
      ok = setsockopt(fd, IPPROTO_IP, IP_RECVTTL, &on, sizeof on) == 0 &&
           setsockopt(fd, IPPROTO_IP, IP_RECVTOS, &on, sizeof on) == 0;
    }
    if(ok) {
      k->headers = on;
      k->ttl = k->tos = -1;
    }
  }
#else
  (void)k;
  (void)fd;
  (void)family;
  (void)on;
#endif
  jdl_return_bool(c, ok);
}

/* The last datagram received's TTL and TOS, or hop limit and traffic class, as two bytes; none
 * for a socket not noting them or a datagram that came without. */
void vm_net_udp_headers(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  if(fd < 0 || !k->headers || k->ttl < 0 || k->tos < 0) {
    jdl_return_bytes_copy(c, NULL, 0);
    return;
  }
  uint8_t data[2] = {(uint8_t)k->ttl, (uint8_t)k->tos};
  jdl_return_bytes_copy(c, data, 2);
}

void vm_net_udp_unreachable(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  if(fd >= 0 && k->icmp && !k->unreachable_len) udp_unreachable(k, fd);
  if(fd < 0 || !k->unreachable_len) {
    jdl_return_bytes_copy(c, NULL, 0);
    return;
  }
  uint8_t data[sizeof k->unreachable + 7];
  data[0] = (uint8_t)k->unreachable_len;
  memcpy(data + 1, &k->unreachable, (size_t)k->unreachable_len);
  data[1 + k->unreachable_len] = k->unreachable_type;
  data[2 + k->unreachable_len] = k->unreachable_code;
  for(uint32_t i = 0; i < 4; i++)
    data[3 + k->unreachable_len + i] = (uint8_t)(k->unreachable_info >> (24 - 8 * i));
  k->unreachable_len = 0;
  jdl_return_bytes_copy(c, data, (uint32_t)(7 + data[0]));
}

/* Opens a datagram socket at optional local arguments 2 and 3, then connects it to arguments 0
 * and 1. Connecting filters received datagrams to that peer and lets net_send send without an
 * address lookup. */
void vm_net_udp_connect(jdlo_ctx* c) {
  failed(c, 0);
  jello_process* p = proc_self_or_fail(c);
  net_addrs peer;
  net_addrs local;
  if(!p) return;
  if(!resolve(c, 0, 1, SOCK_DGRAM, 0, &peer)) {
    jdl_return_null(c);
    return;
  }
  if(!resolve(c, 2, 3, SOCK_DGRAM, 1, &local)) {
    addrs_free(&peer);
    jdl_return_null(c);
    return;
  }
  int fd = -1;
  int err = EADDRNOTAVAIL;
  struct addrinfo* chosen = NULL;
  for(struct addrinfo* remote = peer.list; remote && fd < 0; remote = remote->ai_next) {
    for(struct addrinfo* at = local.list; at && fd < 0; at = at->ai_next) {
      if(remote->ai_family != at->ai_family) continue;
      fd = open_fd(c->vm, remote->ai_family, SOCK_DGRAM);
      if(fd < 0) {
        err = errno;
        continue;
      }
      jello_sock_reuse_addr(fd, SOCK_DGRAM);
      if((remote->ai_family == AF_INET6 &&
          jello_sock_v6only(fd, !v4_mapped(remote->ai_addr)) < 0) ||
         (jdl_arg_bool(c, 4) && jello_sock_reuse_port(fd) < 0) ||
         jello_bind(fd, at->ai_addr, (socklen_t)at->ai_addrlen) < 0 ||
         jello_connect(fd, remote->ai_addr, (socklen_t)remote->ai_addrlen) < 0) {
        err = errno;
        close_fd(c->vm, fd);
        fd = -1;
        continue;
      }
      chosen = remote;
    }
  }
  if(fd >= 0) {
    proc_socket* k = new_socket(c, fd, chosen->ai_addr, (socklen_t)chosen->ai_addrlen);
    if(k) {
      k->connected = 1;
      return_new(c, p, k);
    }
  } else {
    failed(c, err);
    jdl_return_null(c);
  }
  addrs_free(&local);
  addrs_free(&peer);
}

void vm_net_tcp_accept(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  uint64_t deadline = proc_deadline(jdl_arg_i32(c, 1));
  while(fd >= 0) {
    struct sockaddr_storage peer;
    memset(&peer, 0, sizeof peer);
    socklen_t peer_len = sizeof peer;
    int nfd = jello_accept(fd, (struct sockaddr*)&peer, &peer_len);
    if(nfd >= 0) {
      if(watch_fd(c->vm, nfd, 1)) {
        return_socket(c, p, nfd, (struct sockaddr*)&peer, peer_len);
        return;
      }
      failed(c, errno);
      break;
    }
    if(errno != ECONNABORTED && !retry(c, fd, PROC_FD_READ, deadline)) break;
  }
  if(!c->failed) jdl_return_null(c);
}

/* Opens a socket of A's family, bound to the local address in LOCAL of that family when LOCAL has
 * a list, sharing its port with other sockets bound to it; -1 with *ERR set, or with errno left
 * alone when LOCAL has none of the family. */
static int connecting_fd(jdlo_ctx* c, const struct addrinfo* a, const net_addrs* local, int* err) {
  const struct addrinfo* at = NULL;
  if(local) {
    for(at = local->list; at && at->ai_family != a->ai_family; at = at->ai_next) {}
    if(!at) {
      *err = EADDRNOTAVAIL;
      return -1;
    }
  }
  int fd = open_fd(c->vm, a->ai_family, SOCK_STREAM);
  if(fd < 0) {
    *err = errno;
    return -1;
  }
  if(at) {
    jello_sock_reuse_addr(fd, SOCK_STREAM);
    if((a->ai_family == AF_INET6 && jello_sock_v6only(fd, !v4_mapped(a->ai_addr)) < 0) ||
       jello_sock_reuse_port(fd) < 0 ||
       jello_bind(fd, at->ai_addr, (socklen_t)at->ai_addrlen) < 0) {
      *err = errno;
      close_fd(c->vm, fd);
      return -1;
    }
  }
  return fd;
}

/* Connects to arguments 0 and 1 within argument 2 milliseconds, from the address at arguments 3
 * and 4 when WITH_LOCAL. */
static void tcp_connect(jdlo_ctx* c, int with_local) {
  failed(c, 0);
  jello_process* p = proc_self_or_fail(c);
  net_addrs ai;
  net_addrs local;
  if(!p) return;
  if(!resolve(c, 0, 1, SOCK_STREAM, 0, &ai)) {
    jdl_return_null(c);
    return;
  }
  if(with_local && !resolve(c, 3, 4, SOCK_STREAM, 1, &local)) {
    addrs_free(&ai);
    jdl_return_null(c);
    return;
  }
  uint64_t deadline = proc_deadline(jdl_arg_i32(c, 2));
  int err = ECONNREFUSED;
  for(struct addrinfo* a = ai.list; a; a = a->ai_next) {
    int fd = connecting_fd(c, a, with_local ? &local : NULL, &err);
    if(fd < 0) continue;
    int r = jello_connect(fd, a->ai_addr, (socklen_t)a->ai_addrlen);
    if(r < 0 && errno == EINPROGRESS) {
      if(await(c, fd, PROC_FD_WRITE, deadline)) {
        err = jello_sock_connect_error(fd);
        r = err ? -1 : 0;
      } else {
        err = c->vm->net_error;
      }
    } else if(r < 0) {
      err = errno;
    }
    if(r == 0) {
      return_socket(c, p, fd, a->ai_addr, (socklen_t)a->ai_addrlen);
      addrs_free(&ai);
      if(with_local) addrs_free(&local);
      return;
    }
    close_fd(c->vm, fd);
    if(c->failed || err == NET_TIMEOUT) break;
  }
  addrs_free(&ai);
  if(with_local) addrs_free(&local);
  if(c->failed) return;
  failed(c, err);
  jdl_return_null(c);
}

void vm_net_tcp_connect(jdlo_ctx* c) { tcp_connect(c, 0); }

/* As net_tcp_connect, from the local address at arguments 3 and 4, which another socket bound with
 * net_tcp_listen's sharing argument may hold. */
void vm_net_tcp_connect_from(jdlo_ctx* c) { tcp_connect(c, 1); }

/* Receives a datagram on K's FD as recvfrom does, noting in TTL and TOS what it came with when K
 * reports them. */
static ssize_t recv_datagram(proc_socket* k, int fd, void* buf, size_t len,
                             struct sockaddr_storage* peer, socklen_t* peer_len, int* ttl,
                             int* tos) {
#ifndef _WIN32
  if(k->headers) return recv_headers(fd, buf, len, (struct sockaddr*)peer, peer_len, ttl, tos);
#else
  (void)k;
  (void)ttl;
  (void)tos;
#endif
  return jello_recvfrom(fd, buf, len, (struct sockaddr*)peer, peer_len);
}

/* Whether a receive on K's FD that failed with ERR failed for a pending ICMP error, now taken into
 * K's slot, so that another call should follow. Each queued error fails one call, so one call more,
 * counted in AGAIN, is allowed after the queue is empty. */
static int unreachable_pending(proc_socket* k, int fd, int err, int* again) {
  return k->icmp && err != EINTR && err != EAGAIN && err != EWOULDBLOCK &&
         (udp_unreachable(k, fd) || !(*again)++);
}

static void receive(jdlo_ctx* c, int from) {
  uint32_t also = jdl_arg_i32(c, 3) ? PROC_FD_MESSAGE : 0u;
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  int32_t max = jdl_arg_i32(c, 1);
  if(fd >= 0 && max <= 0) {
    failed(c, EINVAL);
    fd = -1;
  }
  if(fd >= 0 && k->pending) {
    failed(c, k->pending);
    k->pending = 0;
    fd = -1;
  }
  if((uint32_t)max > NET_READ_MAX) max = (int32_t)NET_READ_MAX;
  uint64_t deadline = proc_deadline(jdl_arg_i32(c, 2));
  int again = 0;
  /* A DTLS read takes a whole record, as a datagram socket's does, and keeps MAX bytes of it. */
  uint32_t room = fd >= 0 && k->datagram && (uint32_t)max < NET_DATAGRAM_MAX ? NET_DATAGRAM_MAX
                                                                             : (uint32_t)max;
  while(fd >= 0) {
    uint8_t* buf = read_buffer(room);
    if(!buf) {
      jdl_fail(c, "out of memory");
      return;
    }
    if(k->tls) {
      int r = k->tls_ops->read(k->tls, buf, room);
      if(r >= 0) {
        jdl_return_bytes_copy(c, buf, r < max ? (uint32_t)r : (uint32_t)max);
        return;
      }
      if(!tls_retry(c, k, fd, r, deadline, also)) break;
      continue;
    }
    struct sockaddr_storage peer;
    memset(&peer, 0, sizeof peer);
    socklen_t peer_len = sizeof peer;
    ssize_t n = from ? recv_datagram(k, fd, buf, (size_t)max, &peer, &peer_len, &k->ttl, &k->tos)
                     : jello_recv(fd, buf, (size_t)max);
    if(n >= 0) {
      if(from) {
        memcpy(&k->peer, &peer, (size_t)peer_len);
        k->peer_len = peer_len;
      }
      jdl_return_bytes_copy(c, buf, (uint32_t)n);
      return;
    }
    /* A pending ICMP error: receiveOr gives it, other receives drop it and go on. */
    if(unreachable_pending(k, fd, errno, &again)) {
      if(also && k->unreachable_len) {
        failed(c, NET_UNREACHABLE);
        break;
      }
      k->unreachable_len = 0;
      continue;
    }
    if(!retry(c, fd, PROC_FD_READ | also, deadline)) break;
  }
  if(!c->failed) jdl_return_bytes_copy(c, NULL, 0);
}

void vm_net_read(jdlo_ctx* c) { receive(c, 0); }

void vm_net_receive_from(jdlo_ctx* c) { receive(c, 1); }

/* The most datagrams net_receive_many takes in one call. */
#define NET_BATCH_MAX 64u
/* The most a packed datagram's sender, TTL, TOS and length take before its bytes. */
#define NET_PACKED_HEAD (1u + (uint32_t)sizeof(struct sockaddr_storage) + 5u)

/* A datagram net_receive_many took: who sent it, the TTL and TOS it came with, and its length. */
typedef struct {
  struct sockaddr_storage peer;
  socklen_t peer_len;
  int ttl;
  int tos;
  uint32_t len;
} net_taken;

static _Thread_local net_taken taken_buf[NET_BATCH_MAX];

#ifdef __linux__
static _Thread_local struct {
  struct mmsghdr msgs[NET_BATCH_MAX];
  struct iovec io[NET_BATCH_MAX];
  /* CMSG_SPACE rounds each row to the alignment a control header needs. */
  _Alignas(struct cmsghdr) char control[NET_BATCH_MAX][NET_CONTROL];
} batch;
#endif

/* Receives, without waiting, up to WANT datagrams of at most MAX bytes on K's FD into the slots of
 * SLOT bytes at BUF, each noted in TAKEN at the same index; how many. STOP is set to what ended the
 * batch: the errno of the call that failed, EAGAIN too when a short batch shows none more was
 * waiting, or 0 when more may be waiting. */
static uint32_t receive_some(proc_socket* k, int fd, uint8_t* buf, uint32_t slot, uint32_t max,
                             uint32_t want, net_taken* taken, int* stop) {
#ifdef __linux__
  for(uint32_t i = 0; i < want; i++) {
    struct msghdr* m = &batch.msgs[i].msg_hdr;
    memset(m, 0, sizeof *m);
    batch.io[i].iov_base = buf + (size_t)i * slot + NET_PACKED_HEAD;
    batch.io[i].iov_len = max;
    m->msg_name = &taken[i].peer;
    m->msg_namelen = sizeof taken[i].peer;
    m->msg_iov = &batch.io[i];
    m->msg_iovlen = 1;
    if(k->headers) {
      m->msg_control = batch.control[i];
      m->msg_controllen = sizeof batch.control[i];
    }
  }
  int n = recvmmsg(fd, batch.msgs, want, MSG_DONTWAIT, NULL);
  if(n < 0) {
    *stop = errno;
    return 0;
  }
  for(int i = 0; i < n; i++) {
    taken[i].peer_len = batch.msgs[i].msg_hdr.msg_namelen;
    taken[i].len = batch.msgs[i].msg_len;
    note_headers(&batch.msgs[i].msg_hdr, &taken[i].ttl, &taken[i].tos);
  }
  /* A batch is also cut short by an error pending on the socket, which only a socket that hears
   * of ICMP errors, or is connected, can have; the next call reports it. */
  *stop = (uint32_t)n < want && !k->icmp && !k->connected ? EAGAIN : 0;
  return (uint32_t)n;
#else
  for(uint32_t n = 0; n < want; n++) {
    net_taken* t = &taken[n];
    t->peer_len = sizeof t->peer;
    t->ttl = t->tos = -1;
    ssize_t r = recv_datagram(k, fd, buf + (size_t)n * slot + NET_PACKED_HEAD, max, &t->peer,
                              &t->peer_len, &t->ttl, &t->tos);
    if(r < 0) {
      *stop = errno;
      return n;
    }
    t->len = (uint32_t)r;
  }
  *stop = 0;
  return want;
#endif
}

/* Takes, without waiting, the datagrams waiting on a UDP socket, up to argument 2 of them and at
 * most NET_BATCH_MAX, each of at most argument 1 bytes, packed one after another as: the length of
 * the sender's address, one byte, and the address; a byte that is 1 when it came with both a TTL
 * and a TOS, or a hop limit and a traffic class, as net_udp_headers gives them, then those as a
 * byte each; and the datagram's length, 16-bit big-endian, as a UDP datagram's always fits, and
 * bytes. It takes fewer than that only when no more were waiting, and gives empty bytes for none.
 * An error met after taking some is reported by the next receive. A pending ICMP error is dropped,
 * as net_receive_from drops it. */
void vm_net_receive_many(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  int32_t max = jdl_arg_i32(c, 1);
  int32_t count = jdl_arg_i32(c, 2);
  if(fd >= 0 && (max <= 0 || count <= 0 || k->tls)) {
    failed(c, EINVAL);
    fd = -1;
  }
  if(fd >= 0 && k->pending) {
    failed(c, k->pending);
    k->pending = 0;
    fd = -1;
  }
  if(fd < 0) {
    jdl_return_bytes_copy(c, NULL, 0);
    return;
  }
  uint32_t room = (uint32_t)max < NET_DATAGRAM_MAX ? (uint32_t)max : NET_DATAGRAM_MAX;
  uint32_t want = (uint32_t)count < NET_BATCH_MAX ? (uint32_t)count : NET_BATCH_MAX;
  uint32_t slot = NET_PACKED_HEAD + room;
  uint8_t* buf = read_buffer(slot * want);
  if(!buf) {
    jdl_fail(c, "out of memory");
    return;
  }
  uint32_t taken = 0;
  int again = 0;
  while(taken < want) {
    int stop = 0;
    taken += receive_some(k, fd, buf + (size_t)taken * slot, slot, room, want - taken,
                          taken_buf + taken, &stop);
    if(!stop || stop == EINTR) continue;
    if(stop == EAGAIN || stop == EWOULDBLOCK) break;
    if(unreachable_pending(k, fd, stop, &again)) {
      k->unreachable_len = 0;
      continue;
    }
    /* With datagrams already taken, the error waits for the next receive while the rest are
     * taken; one that comes again ends the batch. */
    if(taken && !k->pending) {
      k->pending = stop;
      continue;
    }
    if(!taken) failed(c, stop);
    break;
  }
  /* Each datagram moves down over the room its slot kept for a longer head than its own. */
  uint32_t used = 0;
  for(uint32_t i = 0; i < taken; i++) {
    const net_taken* t = &taken_buf[i];
    uint8_t* at = buf + used;
    at[0] = (uint8_t)t->peer_len;
    memcpy(at + 1, &t->peer, (size_t)t->peer_len);
    uint32_t head = 1u + (uint32_t)t->peer_len;
    int both = t->ttl >= 0 && t->tos >= 0;
    at[head] = (uint8_t)both;
    at[head + 1] = (uint8_t)(both ? t->ttl : 0);
    at[head + 2] = (uint8_t)(both ? t->tos : 0);
    at[head + 3] = (uint8_t)(t->len >> 8);
    at[head + 4] = (uint8_t)t->len;
    head += 5u;
    memmove(at + head, buf + (size_t)i * slot + NET_PACKED_HEAD, t->len);
    used += head + t->len;
  }
  if(taken) {
    memcpy(&k->peer, &taken_buf[taken - 1].peer, (size_t)taken_buf[taken - 1].peer_len);
    k->peer_len = taken_buf[taken - 1].peer_len;
  }
  jdl_return_bytes_copy(c, buf, used);
}

void vm_net_write(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  const uint8_t* data = fd >= 0 ? jdl_arg_bytes_data(c, 1) : NULL;
  uint32_t len = fd >= 0 ? jdl_arg_bytes_len(c, 1) : 0;
  uint32_t done = 0;
  while(fd >= 0 && done < len && k->tls) {
    int r = k->tls_ops->write(k->tls, data + done, len - done);
    if(r >= 0) done += (uint32_t)r;
    else if(!tls_retry(c, k, fd, r, 0, 0)) break;
  }
  while(fd >= 0 && done < len && !k->tls) {
    ssize_t n = jello_send(fd, data + done, len - done);
    if(n > 0) {
      done += (uint32_t)n;
      continue;
    }
    if(n == 0) errno = EAGAIN;
    if(!retry(c, fd, PROC_FD_WRITE, 0)) break;
  }
  if(!c->failed) jdl_return_bool(c, fd >= 0 && done == len);
}

/* Sends argument 1 as one datagram to a connected socket's peer; an empty datagram is one too.
 * A DTLS socket sends it as one record, which must not be empty, since an empty one reads as
 * the end. */
void vm_net_send(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  int sent = 0;
  const uint8_t* data = fd >= 0 ? jdl_arg_bytes_data(c, 1) : NULL;
  uint32_t len = fd >= 0 ? jdl_arg_bytes_len(c, 1) : 0;
  if(fd >= 0 && k->tls && !len) {
    failed(c, EINVAL);
  } else if(fd >= 0 && k->tls) {
    int r;
    while((r = k->tls_ops->write(k->tls, data, len)) < 0 && tls_retry(c, k, fd, r, 0, 0)) {}
    sent = r >= 0;
  } else if(fd >= 0) {
    while(!(sent = jello_send(fd, data, len) >= 0) && retry(c, fd, PROC_FD_WRITE, 0)) {}
  }
  if(!c->failed) jdl_return_bool(c, sent);
}

void vm_net_send_to(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_send_fd(c, &p, &k);
  net_addrs ai;
  int sent = 0;
  if(fd >= 0 && k->tls) failed(c, EINVAL);
  else if(fd >= 0 && resolve(c, 2, 3, SOCK_DGRAM, 0, &ai)) {
    const uint8_t* data = jdl_arg_bytes_data(c, 1);
    uint32_t len = jdl_arg_bytes_len(c, 1);
    int again = 0;
    while(!(sent = jello_sendto(fd, data, len, ai.list->ai_addr, (socklen_t)ai.list->ai_addrlen) >=
                   0) &&
          send_retry(c, k, fd, &again)) {}
    addrs_free(&ai);
  }
  if(!c->failed) jdl_return_bool(c, sent);
}

/* Copies an Address's raw bytes into aligned storage; 0 when they are no IPv4 or IPv6 address. */
static int address_from_bytes(jdlo_ctx* c, int index, struct sockaddr_storage* address,
                              socklen_t* address_len) {
  uint32_t len = jdl_arg_bytes_len(c, index);
  const uint8_t* raw = jdl_arg_bytes_data(c, index);
  if(len < sizeof address->ss_family) return 0;
  memset(address, 0, sizeof *address);
  memcpy(address, raw, len <= sizeof *address ? len : sizeof *address);
  socklen_t expected = address->ss_family == AF_INET    ? (socklen_t)sizeof(struct sockaddr_in)
                       : address->ss_family == AF_INET6 ? (socklen_t)sizeof(struct sockaddr_in6)
                                                        : 0;
  if(!expected || len != (uint32_t)expected) return 0;
  *address_len = expected;
  return 1;
}

void vm_net_send_to_address(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_send_fd(c, &p, &k);
  struct sockaddr_storage address;
  socklen_t address_len = 0;
  int sent = 0;
  if(fd >= 0 && (k->tls || !address_from_bytes(c, 2, &address, &address_len))) {
    failed(c, EINVAL);
  } else if(fd >= 0) {
    const uint8_t* data = jdl_arg_bytes_data(c, 1);
    uint32_t len = jdl_arg_bytes_len(c, 1);
    int again = 0;
    while(!(sent = jello_sendto(fd, data, len, (struct sockaddr*)&address, address_len) >= 0) &&
          send_retry(c, k, fd, &again)) {}
  }
  if(!c->failed) jdl_return_bool(c, sent);
}

/* Makes a send-only socket on a duplicate of a datagram socket's descriptor, which the caller owns
 * and may send to another process. It sends from the original's address and port, and stays open
 * when the original closes, and the other way round. */
void vm_net_sender(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  int type = 0;
  proc_socket* sender = NULL;
  if(fd >= 0 && (k->tls || jello_sock_option(fd, SO_TYPE, &type) < 0 || type != SOCK_DGRAM)) {
    failed(c, EINVAL);
  } else if(fd >= 0) {
    int copy = jello_sock_duplicate(fd);
    if(copy < 0 || !watch_fd(c->vm, copy, 0)) failed(c, errno);
    else sender = new_socket(c, copy, NULL, 0);
  }
  if(sender) {
    sender->sender = 1;
    sender->icmp = k->icmp; /* So its sends retry past a pending ICMP error as the socket's do. */
    return_new(c, p, sender);
  } else if(!c->failed) {
    jdl_return_null(c);
  }
}

void vm_net_close(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_send_fd(c, &p, &k);
  if(fd >= 0) {
    pthread_mutex_lock(&net_lock);
    close_locked(k, p);
  }
  if(k) jdl_return_bool(c, fd >= 0);
}

/* Runs socket K's handshake until it is done or MS milliseconds pass, -1 for no limit. Closes K
 * when it fails, as the owner P. */
static int shake(jdlo_ctx* c, jello_process* p, proc_socket* k, int fd, int32_t ms) {
  int r = NET_TLS_FAILED;
  uint64_t deadline = proc_deadline(ms);
  while(k->tls && (r = k->tls_ops->handshake(k->tls)) != 0 &&
        tls_retry(c, k, fd, r, deadline, 0)) {}
  int done = k->tls && r == 0;
  if(!done && owner_of(k) == p) {
    pthread_mutex_lock(&net_lock);
    close_locked(k, p);
  }
  return done;
}

void vm_net_tls_start(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  const net_tls_ops* tls = NULL;
  void* config = NULL;
  if(fd >= 0) {
    tls = tls_library(c->m);
    if(tls) config = proc_arg_handle(c, 1, tls->config_class);
    else jdl_fail(c, "not a TLS configuration");
  }
  if(c->failed) return;
  int type = 0;
  if(fd >= 0 && (k->tls || jello_sock_option(fd, SO_TYPE, &type) != 0 ||
                 type != (tls->datagram(config) ? SOCK_DGRAM : SOCK_STREAM))) {
    failed(c, EINVAL);
    fd = -1;
  }
  int done = 0;
  if(fd >= 0) {
    int32_t err = 0;
    k->tls_ops = tls;
    k->datagram = type == SOCK_DGRAM;
    k->tls = tls->open(config, fd, jdl_arg_bytes_data(c, 2), jdl_arg_bytes_len(c, 2), &err);
    if(!k->tls) failed(c, err);
    else proc_poll_leave(p->sched, fd); /* A session can hold data its socket no longer reports. */
    done = shake(c, p, k, fd, jdl_arg_i32(c, 3));
  }
  if(!c->failed) jdl_return_bool(c, done);
}

/* Finishes the handshake of secured socket argument 0 within argument 1's milliseconds; true at
 * once when it is done already. */
void vm_net_tls_handshake(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  int done = 0;
  if(fd >= 0 && !k->tls) failed(c, EINVAL);
  else if(fd >= 0) done = shake(c, p, k, fd, jdl_arg_i32(c, 1));
  if(!c->failed) jdl_return_bool(c, done);
}

/* The client transport ID DTLS binds cookies to: a peer's address and port; its first 4 or 16
 * bytes are the address alone, which return_ip gives. A must be an IPv4 or IPv6 address. */
static uint32_t transport_id(const struct sockaddr_storage* a, uint8_t id[18]) {
  if(a->ss_family == AF_INET) {
    const struct sockaddr_in* v4 = (const struct sockaddr_in*)a;
    memcpy(id, &v4->sin_addr, 4);
    memcpy(id + 4, &v4->sin_port, 2);
    return 6;
  }
  const struct sockaddr_in6* v6 = (const struct sockaddr_in6*)a;
  memcpy(id, &v6->sin6_addr, 16);
  memcpy(id + 16, &v6->sin6_port, 2);
  return 18;
}

/* Whether listener K accepted the ClientHello whose random bytes are at RANDOM already. Its
 * client resends it until answered, and a copy may wait behind the first. */
static int accepted_before(const proc_socket* k, const uint8_t* random) {
  uint64_t key;
  memcpy(&key, random, sizeof key);
  uint32_t noted = k->hellos_next < NET_HELLOS ? k->hellos_next : NET_HELLOS;
  for(uint32_t i = 0; i < noted; i++) {
    if(k->hellos[i] == key) return 1;
  }
  return 0;
}

/* Notes in listener K that it accepted the ClientHello whose random bytes are at RANDOM. The
 * count stops between NET_HELLOS and twice that, so it never wraps back below NET_HELLOS. */
static void note_accepted(proc_socket* k, const uint8_t* random) {
  if(!k->hellos && !(k->hellos = (uint64_t*)calloc(NET_HELLOS, sizeof *k->hellos))) return;
  memcpy(&k->hellos[k->hellos_next % NET_HELLOS], random, sizeof *k->hellos);
  k->hellos_next = k->hellos_next + 1 < 2 * NET_HELLOS ? k->hellos_next + 1 : NET_HELLOS;
}

/* A socket bound to listener FD's address, shared, and connected to PEER; -1 with errno set. */
static int open_peer(jello_vm* vm, int fd, const struct sockaddr_storage* peer,
                     socklen_t peer_len) {
  struct sockaddr_storage local;
  socklen_t local_len = sizeof local;
  memset(&local, 0, sizeof local);
  if(jello_getsockname(fd, (struct sockaddr*)&local, &local_len) < 0) return -1;
  int nfd = open_fd(vm, peer->ss_family, SOCK_DGRAM);
  if(nfd < 0) return -1;
  jello_sock_reuse_addr(nfd, SOCK_DGRAM);
  if((peer->ss_family == AF_INET6 && jello_sock_v6only(nfd, jello_sock_is_v6only(fd)) < 0) ||
     jello_sock_reuse_port(nfd) < 0 || jello_bind(nfd, (struct sockaddr*)&local, local_len) < 0 ||
     jello_connect(nfd, (const struct sockaddr*)peer, peer_len) < 0) {
    int err = errno;
    close_fd(vm, nfd);
    errno = err;
    return -1;
  }
  return nfd;
}

/* Waits on listener argument 0, within argument 2's milliseconds, for a ClientHello returning a
 * valid cookie for DTLS server configuration argument 1, answering others with a
 * HelloVerifyRequest, and returns a socket for its sender, whose session reads it first. */
void vm_net_dtls_accept(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  const net_tls_ops* tls = NULL;
  void* config = NULL;
  if(fd >= 0) {
    tls = tls_library(c->m);
    if(tls) config = proc_arg_handle(c, 1, tls->config_class);
    else jdl_fail(c, "not a TLS configuration");
  }
  if(c->failed) return;
  uint64_t deadline = proc_deadline(jdl_arg_i32(c, 2));
  if(fd >= 0 && k->tls) {
    failed(c, EINVAL);
    fd = -1;
  }
  while(fd >= 0) {
    uint8_t* buf = read_buffer(NET_DATAGRAM_MAX);
    if(!buf) {
      jdl_fail(c, "out of memory");
      return;
    }
    struct sockaddr_storage peer;
    memset(&peer, 0, sizeof peer);
    socklen_t peer_len = sizeof peer;
    ssize_t n = jello_recvfrom(fd, buf, NET_DATAGRAM_MAX, (struct sockaddr*)&peer, &peer_len);
    if(n < 0) {
      if(!retry(c, fd, PROC_FD_READ, deadline)) break;
      continue;
    }
    if(peer.ss_family != AF_INET && peer.ss_family != AF_INET6) continue;
    uint8_t id[18];
    uint32_t id_len = transport_id(&peer, id);
    uint8_t reply[256];
    uint32_t reply_len = 0;
    int r = tls->hello(config, buf, (uint32_t)n, id, id_len, reply, sizeof reply, &reply_len);
    if(r < 0) {
      failed(c, EINVAL);
      break;
    }
    /* A reply that cannot go now is as if lost: the client sends its hello again. */
    if(!r && reply_len) jello_sendto(fd, reply, reply_len, (struct sockaddr*)&peer, peer_len);
    if(!r || accepted_before(k, buf + 27)) continue;
    int nfd = open_peer(c->vm, fd, &peer, peer_len);
    if(nfd < 0) {
      failed(c, errno);
      break;
    }
    proc_socket* accepted = new_socket(c, nfd, (struct sockaddr*)&peer, peer_len);
    if(!accepted) return;
    int32_t err = 0;
    accepted->tls = tls->accept(config, nfd, id, id_len, buf, (uint32_t)n, &err);
    if(!accepted->tls) {
      failed(c, err);
      close_fd(c->vm, nfd);
      free(accepted);
      break;
    }
    accepted->tls_ops = tls;
    accepted->datagram = 1;
    note_accepted(k, buf + 27);
    return_new(c, p, accepted);
    return;
  }
  if(!c->failed) jdl_return_null(c);
}

static int32_t port_of(const struct sockaddr_storage* a) {
  if(a->ss_family == AF_INET) return ntohs(((const struct sockaddr_in*)a)->sin_port);
  if(a->ss_family == AF_INET6) return ntohs(((const struct sockaddr_in6*)a)->sin6_port);
  return -1;
}

static void return_host(jdlo_ctx* c, const struct sockaddr_storage* address,
                        socklen_t address_len) {
  char host[NI_MAXHOST];
  if(!address_len || getnameinfo((const struct sockaddr*)address, address_len, host, sizeof host,
                                 NULL, 0, NI_NUMERICHOST)) {
    host[0] = '\0';
  }
  jdl_return_bytes_copy(c, (const uint8_t*)host, (uint32_t)strlen(host));
}

/* Returns the 4 bytes of an IPv4 address or the 16 of an IPv6 one, in network order; empty when
 * ADDRESS_LEN is 0. */
static void return_ip(jdlo_ctx* c, const struct sockaddr_storage* address, socklen_t address_len) {
  uint8_t id[18];
  uint32_t len = address_len ? transport_id(address, id) - 2 : 0;
  jdl_return_bytes_copy(c, id, len);
}

/* Reads the address the socket in argument 0 is bound to.
 * @return its length, 0 when the socket is closed, another process's, or the call fails */
static socklen_t local_address(jdlo_ctx* c, struct sockaddr_storage* address) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  socklen_t address_len = sizeof *address;
  memset(address, 0, sizeof *address);
  if(!k || fd < 0) return 0;
  if(jello_getsockname(fd, (struct sockaddr*)address, &address_len) < 0) {
    failed(c, errno);
    return 0;
  }
  return address_len;
}

void vm_net_local_port(jdlo_ctx* c) {
  struct sockaddr_storage address;
  socklen_t address_len = local_address(c, &address);
  if(!c->failed) jdl_return_i32(c, address_len ? port_of(&address) : -1);
}

void vm_net_local_host(jdlo_ctx* c) {
  struct sockaddr_storage address;
  socklen_t address_len = local_address(c, &address);
  if(!c->failed) return_host(c, &address, address_len);
}

void vm_net_local_ip(jdlo_ctx* c) {
  struct sockaddr_storage address;
  socklen_t address_len = local_address(c, &address);
  if(!c->failed) return_ip(c, &address, address_len);
}

void vm_net_peer_host(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  if(!k) return;
  return_host(c, &k->peer, fd >= 0 ? k->peer_len : 0);
}

void vm_net_peer_ip(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  if(k) return_ip(c, &k->peer, fd >= 0 ? k->peer_len : 0);
}

void vm_net_peer_port(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  if(k) jdl_return_i32(c, fd >= 0 && k->peer_len ? port_of(&k->peer) : -1);
}

void vm_net_peer_address(jdlo_ctx* c) {
  jello_process* p;
  proc_socket* k;
  int fd = arg_fd(c, &p, &k);
  if(!k) return;
  if(fd < 0 || !k->peer_len) {
    jdl_return_bytes_copy(c, NULL, 0);
    return;
  }
  jdl_return_bytes_copy(c, (const uint8_t*)&k->peer, (uint32_t)k->peer_len);
}

void vm_net_address_host(jdlo_ctx* c) {
  struct sockaddr_storage address;
  socklen_t address_len = 0;
  if(!address_from_bytes(c, 0, &address, &address_len)) {
    failed(c, EINVAL);
    jdl_return_bytes_copy(c, NULL, 0);
    return;
  }
  return_host(c, &address, address_len);
}

void vm_net_address_ip(jdlo_ctx* c) {
  struct sockaddr_storage address;
  socklen_t address_len = 0;
  if(!address_from_bytes(c, 0, &address, &address_len)) failed(c, EINVAL);
  return_ip(c, &address, address_len);
}

void vm_net_address_port(jdlo_ctx* c) {
  struct sockaddr_storage address;
  socklen_t address_len = 0;
  if(!address_from_bytes(c, 0, &address, &address_len)) {
    failed(c, EINVAL);
    jdl_return_i32(c, -1);
    return;
  }
  jdl_return_i32(c, port_of(&address));
}

/* The socket address of IP, 4 or 16 bytes, and PORT, byte for byte as one received from them;
 * empty, having failed, for any other IP or a port outside 0 to 65535. */
void vm_net_address_of(jdlo_ctx* c) {
  const uint8_t* ip = jdl_arg_bytes_data(c, 0);
  uint32_t len = jdl_arg_bytes_len(c, 0);
  int32_t port = jdl_arg_i32(c, 1);
  struct sockaddr_storage address;
  memset(&address, 0, sizeof address);
  socklen_t address_len = 0;
  if(port < 0 || port > 65535 || (len != 4 && len != 16)) {
    failed(c, EINVAL);
  } else if(len == 4) {
    memcpy(&((struct sockaddr_in*)&address)->sin_addr, ip, 4);
    address_len = fill_address(&address, AF_INET, port);
  } else {
    memcpy(&((struct sockaddr_in6*)&address)->sin6_addr, ip, 16);
    address_len = fill_address(&address, AF_INET6, port);
  }
  jdl_return_bytes_copy(c, (const uint8_t*)&address, (uint32_t)address_len);
}

void vm_net_error(jdlo_ctx* c) { jdl_return_i32(c, c->vm->net_error); }

void vm_net_error_text(jdlo_ctx* c) {
  int32_t code = jdl_arg_i32(c, 0);
  char tls[256];
  const net_tls_ops* ops = code >= NET_TLS_ERRORS ? tls_library(c->m) : NULL;
  if(ops) ops->error_text(code, tls, sizeof tls);
  else if(code >= NET_TLS_ERRORS) snprintf(tls, sizeof tls, "TLS error %d", NET_TLS_ERRORS - code);
  const char* text = code == 0                 ? "no error"
                     : code == NET_TIMEOUT     ? "timed out"
                     : code == NET_CLOSED      ? "socket closed, or another process's"
                     : code == NET_MESSAGE     ? "a message came first"
                     : code == NET_UNREACHABLE ? "an ICMP error came first"
                     : code >= NET_TLS_ERRORS  ? tls
                     : code >= NET_GAI         ? gai_strerror(code - NET_GAI)
                                               : jello_error_text(code);
  jdl_return_bytes_copy(c, (const uint8_t*)text, (uint32_t)strlen(text));
}
