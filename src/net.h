/* The few socket calls that differ between Linux and Windows. */
#ifndef LAB_NET_H
#define LAB_NET_H

#include <stdio.h>

#ifdef _WIN32

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>

#define net_close closesocket
#define net_poll(fds, n, ms) WSAPoll((fds), (ULONG)(n), (ms))

static inline int net_init(void)
{
    WSADATA data;
    return WSAStartup(MAKEWORD(2, 2), &data) == 0;
}

static inline int net_random(void *buf, size_t len)
{
    return BCryptGenRandom(NULL, buf, (ULONG)len, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

static inline const char *net_error(void)
{
    static char text[32];
    snprintf(text, sizeof text, "winsock error %d", WSAGetLastError());
    return text;
}

static inline long long net_now_ms(void)
{
    return (long long)GetTickCount64();
}

#define NET_SEND_FLAGS 0

static inline int net_set_nonblocking(int fd)
{
    u_long on = 1;
    return ioctlsocket((SOCKET)fd, FIONBIO, &on) == 0;
}

/* After a failed call on a non-blocking socket: is it just not ready yet? */
static inline int net_would_block(void)
{
    return WSAGetLastError() == WSAEWOULDBLOCK;
}

static inline int net_socket_error(int fd)
{
    int err = 0, len = sizeof err;
    if (getsockopt((SOCKET)fd, SOL_SOCKET, SO_ERROR, (char *)&err, &len) != 0) return WSAGetLastError();
    return err;
}

static inline const char *net_strerror(int err)
{
    static char text[32];
    snprintf(text, sizeof text, "winsock error %d", err);
    return text;
}

static inline void net_sleep_ms(long long ms)
{
    Sleep((DWORD)ms);
}

#else

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define net_close close
#define net_poll(fds, n, ms) poll((fds), (nfds_t)(n), (ms))

static inline int net_init(void)
{
    return 1;
}

static inline int net_random(void *buf, size_t len)
{
    return getrandom(buf, len, 0) == (ssize_t)len;
}

static inline const char *net_error(void)
{
    return strerror(errno);
}

static inline long long net_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

#define NET_SEND_FLAGS MSG_NOSIGNAL /* a closed connection is an error, not a signal */

static inline int net_set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

/* After a failed call on a non-blocking socket: is it just not ready yet? */
static inline int net_would_block(void)
{
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS || errno == EINTR;
}

static inline int net_socket_error(int fd)
{
    int err = 0;
    socklen_t len = sizeof err;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len) != 0) return errno;
    return err;
}

static inline const char *net_strerror(int err)
{
    return strerror(err);
}

/* Returns early if a signal arrives. */
static inline void net_sleep_ms(long long ms)
{
    struct timespec ts = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

#endif
#endif
