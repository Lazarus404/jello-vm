// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) Jahred Love. All rights reserved.

/** @file
 * Sockets as the VM and tls.jdll use them, the same on every system: a socket is an `int`
 * descriptor, and a call that fails returns -1 with errno set to the POSIX error. On Windows the
 * descriptor is the socket's handle, which, as every handle, fits in 32 bits, and Winsock's errors
 * are mapped to errno's. */

#ifndef JELLO_INTERNAL_SOCKETS_H
#define JELLO_INTERNAL_SOCKETS_H

#include <jello/internal/platform.h>

#include <errno.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

#ifdef _WIN32
#include <mstcpip.h>
#include <ws2tcpip.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#ifdef _WIN32

#define JELLO_SOCKET(fd) ((SOCKET)(uintptr_t)(uint32_t)(fd))

static inline int jello_sock_failed(void) {
  switch(WSAGetLastError()) {
    case WSAEWOULDBLOCK: errno = EWOULDBLOCK; break;
    case WSAEINPROGRESS: errno = EINPROGRESS; break;
    case WSAEALREADY: errno = EALREADY; break;
    case WSAEINTR: errno = EINTR; break;
    case WSAEBADF:
    case WSAENOTSOCK: errno = EBADF; break;
    case WSAEACCES: errno = EACCES; break;
    case WSAEFAULT:
    case WSAEINVAL: errno = EINVAL; break;
    case WSAEMFILE: errno = EMFILE; break;
    case WSAEMSGSIZE: errno = EMSGSIZE; break;
    case WSAEPROTOTYPE: errno = EPROTOTYPE; break;
    case WSAENOPROTOOPT: errno = ENOPROTOOPT; break;
    case WSAEPROTONOSUPPORT: errno = EPROTONOSUPPORT; break;
    case WSAEOPNOTSUPP: errno = EOPNOTSUPP; break;
    case WSAEAFNOSUPPORT: errno = EAFNOSUPPORT; break;
    case WSAEADDRINUSE: errno = EADDRINUSE; break;
    case WSAEADDRNOTAVAIL: errno = EADDRNOTAVAIL; break;
    case WSAENETDOWN: errno = ENETDOWN; break;
    case WSAENETUNREACH: errno = ENETUNREACH; break;
    case WSAENETRESET: errno = ENETRESET; break;
    case WSAECONNABORTED: errno = ECONNABORTED; break;
    case WSAECONNRESET: errno = ECONNRESET; break;
    case WSAENOBUFS: errno = ENOBUFS; break;
    case WSAEISCONN: errno = EISCONN; break;
    case WSAENOTCONN: errno = ENOTCONN; break;
    case WSAESHUTDOWN: errno = EPIPE; break;
    case WSAETIMEDOUT: errno = ETIMEDOUT; break;
    case WSAECONNREFUSED: errno = ECONNREFUSED; break;
    case WSAEHOSTDOWN:
    case WSAEHOSTUNREACH: errno = EHOSTUNREACH; break;
    case WSA_NOT_ENOUGH_MEMORY: errno = ENOMEM; break;
    default: errno = EIO; break;
  }
  return -1;
}

static inline int jello_sockets_start(void) {
  static volatile LONG started;
  if(started) return 1;
  WSADATA wsa;
  if(WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 0;
  InterlockedExchange(&started, 1);
  return 1;
}

#else

#define JELLO_SOCKET(fd) (fd)

static inline int jello_sock_failed(void) { return -1; }
static inline int jello_sockets_start(void) { return 1; }

#endif

static inline ssize_t jello_sock_check(ssize_t r) { return r < 0 ? jello_sock_failed() : r; }
static inline int jello_sock_open(int family, int type) {
#ifdef _WIN32
  if(!jello_sockets_start()) return jello_sock_failed();
  SOCKET s = WSASocketW(family, type, 0, NULL, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
  return s == INVALID_SOCKET ? jello_sock_failed() : (int)(uint32_t)s;
#else
  return socket(family, type, 0);
#endif
}

/** Whether a read of FD would find data, an end or an error now, without waiting for any.
 *
 * On macOS a zero-timeout poll() of an empty socket is far slower than a peek, which leaves the
 * socket's data and pending error in place there, so a socket is peeked first and what a peek
 * cannot answer is left to poll(). Elsewhere a peek may clear a pending error that poll() leaves.
 */
static inline int jello_sock_readable(int fd) {
#ifdef _WIN32
  WSAPOLLFD p = {JELLO_SOCKET(fd), POLLRDNORM, 0};
  return WSAPoll(&p, 1, 0) > 0;
#else
#ifdef __APPLE__
  char byte;
  ssize_t n = recv(fd, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
  if(n >= 0) return 1;
  if(errno == EAGAIN || errno == EWOULDBLOCK) return 0;
#endif
  struct pollfd p = {fd, POLLIN, 0};
  return poll(&p, 1, 0) > 0;
#endif
}

/** A second descriptor for the socket @p fd, which sends and receives as it does and closes apart
 * from it; -1 with errno set. */
static inline int jello_sock_duplicate(int fd) {
#ifdef _WIN32
  WSAPROTOCOL_INFOW info;
  if(WSADuplicateSocketW(JELLO_SOCKET(fd), GetCurrentProcessId(), &info) != 0) {
    return jello_sock_failed();
  }
  SOCKET s = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &info, 0,
                        WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
  return s == INVALID_SOCKET ? jello_sock_failed() : (int)(uint32_t)s;
#else
  return fcntl(fd, F_DUPFD_CLOEXEC, 0);
#endif
}

static inline int jello_sock_nonblocking(int fd) {
#ifdef _WIN32
  u_long on = 1;
  return ioctlsocket(JELLO_SOCKET(fd), (long)FIONBIO, &on) == 0 ? 0 : jello_sock_failed();
#else
  int flags = fcntl(fd, F_GETFL, 0);
  return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0 &&
                 fcntl(fd, F_SETFD, FD_CLOEXEC) == 0
             ? 0
             : -1;
#endif
}

/**
 * Readies @p fd, of socket @p type, for an exclusive bind: a listener may rebind past TIME_WAIT,
 * but no two sockets share an address. Linux would let two UDP sockets with SO_REUSEADDR share
 * one, so a datagram socket does without it.
 */
static inline void jello_sock_reuse_addr(int fd, int type) {
  int one = 1;
#ifdef _WIN32
  (void)type;
  setsockopt(JELLO_SOCKET(fd), SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char*)&one, sizeof one);
#else
  if(type == SOCK_STREAM) setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#endif
}

/** Lets @p fd share its address with other SO_REUSEPORT sockets; 0, or -1 with errno set. */
static inline int jello_sock_reuse_port(int fd) {
#ifdef SO_REUSEPORT
  int one = 1;
#ifdef _WIN32
  return setsockopt(JELLO_SOCKET(fd), SOL_SOCKET, SO_REUSEPORT, (const char*)&one, sizeof one) == 0
             ? 0
             : jello_sock_failed();
#else
  return setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
#endif
#else
  (void)fd;
  errno = EOPNOTSUPP;
  return -1;
#endif
}

/** Makes an IPv6 socket take IPv6 only when ON, so an IPv4 socket may share its port, or both
 * families when not, whatever the platform's default. */
static inline int jello_sock_v6only(int fd, int on) {
#ifdef IPV6_V6ONLY
#ifdef _WIN32
  return setsockopt(JELLO_SOCKET(fd), IPPROTO_IPV6, IPV6_V6ONLY, (const char*)&on, sizeof on) == 0
             ? 0
             : jello_sock_failed();
#else
  return setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof on);
#endif
#else
  (void)fd;
  if(!on) return 0;
  errno = EOPNOTSUPP;
  return -1;
#endif
}

/** Whether IPv6 socket FD takes IPv6 only, as jello_sock_v6only set it. */
static inline int jello_sock_is_v6only(int fd) {
  int on = 0;
#ifdef IPV6_V6ONLY
  socklen_t len = sizeof on;
#ifdef _WIN32
  getsockopt(JELLO_SOCKET(fd), IPPROTO_IPV6, IPV6_V6ONLY, (char*)&on, &len);
#else
  getsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &on, &len);
#endif
#else
  (void)fd;
#endif
  return on != 0;
}

static inline void jello_sock_datagram(int fd) {
#ifdef _WIN32
  BOOL off = FALSE;
  DWORD bytes = 0;
  WSAIoctl(JELLO_SOCKET(fd), SIO_UDP_CONNRESET, &off, sizeof off, NULL, 0, &bytes, NULL, NULL);
#else
  (void)fd;
#endif
}

#ifdef _WIN32
/** `len`, as much of it as one Winsock call, which counts in `int`, can take. */
static inline int jello_sock_len(size_t len) { return len > INT32_MAX ? INT32_MAX : (int)len; }
#endif

static inline void jello_sock_close(int fd) {
#ifdef _WIN32
  closesocket(JELLO_SOCKET(fd));
#else
  close(fd);
#endif
}

static inline ssize_t jello_send(int fd, const void* buf, size_t len) {
#ifdef _WIN32
  return jello_sock_check(send(JELLO_SOCKET(fd), (const char*)buf, jello_sock_len(len), 0));
#else
  return send(fd, buf, len, MSG_NOSIGNAL);
#endif
}

static inline ssize_t jello_sendto(int fd, const void* buf, size_t len, const struct sockaddr* to,
                                   socklen_t to_len) {
#ifdef _WIN32
  return jello_sock_check(
      sendto(JELLO_SOCKET(fd), (const char*)buf, jello_sock_len(len), 0, to, to_len));
#else
  return sendto(fd, buf, len, MSG_NOSIGNAL, to, to_len);
#endif
}

static inline ssize_t jello_recv(int fd, void* buf, size_t len) {
#ifdef _WIN32
  return jello_sock_check(recv(JELLO_SOCKET(fd), (char*)buf, jello_sock_len(len), 0));
#else
  return recv(fd, buf, len, 0);
#endif
}

static inline ssize_t jello_recvfrom(int fd, void* buf, size_t len, struct sockaddr* from,
                                     socklen_t* from_len) {
#ifdef _WIN32
  return jello_sock_check(
      recvfrom(JELLO_SOCKET(fd), (char*)buf, jello_sock_len(len), 0, from, from_len));
#else
  return recvfrom(fd, buf, len, 0, from, from_len);
#endif
}

static inline int jello_accept(int fd, struct sockaddr* peer, socklen_t* peer_len) {
#ifdef _WIN32
  SOCKET s = accept(JELLO_SOCKET(fd), peer, peer_len);
  return s == INVALID_SOCKET ? jello_sock_failed() : (int)(uint32_t)s;
#else
  return accept(fd, peer, peer_len);
#endif
}

static inline int jello_connect(int fd, const struct sockaddr* to, socklen_t to_len) {
#ifdef _WIN32
  if(connect(JELLO_SOCKET(fd), to, to_len) == 0) return 0;
  jello_sock_failed();
  if(errno == EWOULDBLOCK) errno = EINPROGRESS;
  return -1;
#else
  return connect(fd, to, to_len);
#endif
}

static inline int jello_bind(int fd, const struct sockaddr* at, socklen_t at_len) {
  return (int)jello_sock_check(bind(JELLO_SOCKET(fd), at, at_len));
}

static inline int jello_listen(int fd, int backlog) {
  return (int)jello_sock_check(listen(JELLO_SOCKET(fd), backlog));
}

static inline int jello_getsockname(int fd, struct sockaddr* at, socklen_t* at_len) {
  return (int)jello_sock_check(getsockname(JELLO_SOCKET(fd), at, at_len));
}

static inline int jello_sock_option(int fd, int name, int* value) {
  socklen_t len = sizeof *value;
  return (int)jello_sock_check(getsockopt(JELLO_SOCKET(fd), SOL_SOCKET, name, (char*)value, &len));
}

static inline int jello_sock_connect_error(int fd) {
  int err = 0;
  if(jello_sock_option(fd, SO_ERROR, &err) < 0) return errno;
#ifdef _WIN32
  if(err) {
    WSASetLastError(err);
    jello_sock_failed();
    err = errno;
  }
#endif
  return err;
}

static inline const char* jello_error_text(int code) {
#ifdef _WIN32
  switch(code) {
    case EWOULDBLOCK: return "Resource temporarily unavailable";
    case EINPROGRESS: return "Operation now in progress";
    case EALREADY: return "Operation already in progress";
    case EPROTOTYPE: return "Protocol wrong type for socket";
    case ENOPROTOOPT: return "Protocol not available";
    case EPROTONOSUPPORT: return "Protocol not supported";
    case EOPNOTSUPP: return "Operation not supported";
    case EAFNOSUPPORT: return "Address family not supported by protocol";
    case EADDRINUSE: return "Address already in use";
    case EADDRNOTAVAIL: return "Cannot assign requested address";
    case ENETDOWN: return "Network is down";
    case ENETUNREACH: return "Network is unreachable";
    case ENETRESET: return "Network dropped connection on reset";
    case ECONNABORTED: return "Software caused connection abort";
    case ECONNRESET: return "Connection reset by peer";
    case ENOBUFS: return "No buffer space available";
    case EISCONN: return "Transport endpoint is already connected";
    case ENOTCONN: return "Transport endpoint is not connected";
    case ETIMEDOUT: return "Connection timed out";
    case ECONNREFUSED: return "Connection refused";
    case EHOSTUNREACH: return "No route to host";
    case EMSGSIZE: return "Message too long";
    default: break;
  }
#endif
  return strerror(code);
}

static inline void jello_sock_nodelay(int fd) {
  int one = 1;
  setsockopt(JELLO_SOCKET(fd), IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof one);
}

#endif /* JELLO_INTERNAL_SOCKETS_H */
