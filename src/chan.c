/* The client end of a connection to the lab server. See chan.h. */
#include "chan.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STALL_MS 30000 /* longest wait for the rest of a frame, or for room to send */

static int fail(chan_t *ch, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(ch->error, sizeof ch->error, fmt, ap);
    va_end(ap);
    return CHAN_CLOSED;
}

int chan_parse_addr(const char *text, struct sockaddr_in *addr)
{
    char host[64];
    const char *colon = strrchr(text, ':');
    if (!colon || colon == text || (size_t)(colon - text) >= sizeof host) return 0;
    memcpy(host, text, (size_t)(colon - text));
    host[colon - text] = 0;
    char *end;
    long port = strtol(colon + 1, &end, 10);
    if (end == colon + 1 || *end || port < 1 || port > 65535) return 0;
    memset(addr, 0, sizeof *addr);
    addr->sin_family = AF_INET;
    addr->sin_port = htons((unsigned short)port);
    return inet_pton(AF_INET, host, &addr->sin_addr) == 1;
}

int chan_load_key(const char *path, uint8_t key[NOISE_KEY_SIZE])
{
    char line[128];
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    int ok = fgets(line, sizeof line, f) && noise_parse_key(line, key);
    fclose(f);
    return ok;
}

/* Wait until the socket is readable or writable. 1 ready, 0 timed out, -1 error. */
static int wait_for(chan_t *ch, short events, long long deadline)
{
    for (;;) {
        int ms = -1;
        if (deadline >= 0) {
            long long left = deadline - net_now_ms();
            ms = left > 0 ? (int)left : 0;
        }
        struct pollfd p = {.fd = ch->fd, .events = events};
        int rc = net_poll(&p, 1, ms);
        if (rc > 0) return 1;
        if (rc == 0) return 0;
#ifndef _WIN32
        if (errno == EINTR) continue;
#endif
        return -1;
    }
}

static long long deadline_in(int ms)
{
    return ms < 0 ? -1 : net_now_ms() + ms;
}

static int send_all(chan_t *ch, const uint8_t *data, size_t len)
{
    long long deadline = deadline_in(STALL_MS);
    while (len > 0) {
        int n = (int)send(ch->fd, (const char *)data, (int)len, NET_SEND_FLAGS);
        if (n > 0) {
            data += n;
            len -= (size_t)n;
            deadline = deadline_in(STALL_MS);
            continue;
        }
        if (!net_would_block()) return fail(ch, "send: %s", net_error());
        int rc = wait_for(ch, POLLOUT, deadline);
        if (rc == 0) return fail(ch, "send: the server stopped reading");
        if (rc < 0) return fail(ch, "poll: %s", net_error());
    }
    return CHAN_OK;
}

/* Read exactly `len` bytes. `deadline` covers the first byte; once anything
 * has arrived the rest must follow within STALL_MS. */
static int recv_all(chan_t *ch, uint8_t *out, size_t len, long long deadline, int started)
{
    size_t got = 0;
    while (got < len) {
        int n = (int)recv(ch->fd, (char *)out + got, (int)(len - got), 0);
        if (n > 0) {
            got += (size_t)n;
            if (!started) deadline = deadline_in(STALL_MS);
            started = 1;
            continue;
        }
        if (n == 0) return fail(ch, "the server closed the connection");
        if (!net_would_block()) return fail(ch, "recv: %s", net_error());
        int rc = wait_for(ch, POLLIN, deadline);
        if (rc == 0) return started ? fail(ch, "recv: the server stopped mid-frame") : CHAN_TIMEOUT;
        if (rc < 0) return fail(ch, "poll: %s", net_error());
    }
    return CHAN_OK;
}

int chan_connect(chan_t *ch, const struct sockaddr_in *addr, const char *id, const uint8_t key[NOISE_KEY_SIZE],
                 int timeout_ms)
{
    size_t id_len = strlen(id);
    memset(ch, 0, sizeof *ch);
    ch->fd = -1;
    if (!noise_valid_id(id, id_len)) return fail(ch, "bad identity: %s", id);

    ch->fd = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (ch->fd < 0) return fail(ch, "socket: %s", net_error());
    int on = 1;
    setsockopt(ch->fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&on, sizeof on);
    setsockopt(ch->fd, SOL_SOCKET, SO_KEEPALIVE, (const char *)&on, sizeof on);
    if (!net_set_nonblocking(ch->fd)) {
        fail(ch, "cannot make the socket non-blocking: %s", net_error());
        goto failed;
    }

    long long deadline = deadline_in(timeout_ms);
    if (connect(ch->fd, (const struct sockaddr *)addr, sizeof *addr) != 0) {
        if (!net_would_block()) {
            fail(ch, "connect: %s", net_error());
            goto failed;
        }
        int rc = wait_for(ch, POLLOUT, deadline);
        int err = rc > 0 ? net_socket_error(ch->fd) : 0;
        if (rc == 0) fail(ch, "connect: timed out");
        else if (rc < 0) fail(ch, "poll: %s", net_error());
        else if (err) fail(ch, "connect: %s", net_strerror(err));
        if (rc <= 0 || err) goto failed;
    }

    /* [len][identity][message 1] */
    uint8_t e[32], out[2 + NOISE_ID_MAX + NOISE_HANDSHAKE_SIZE], in[2 + NOISE_HANDSHAKE_SIZE];
    noise_handshake_t hs;
    if (!net_random(e, sizeof e)) {
        fail(ch, "no random numbers: %s", net_error());
        goto failed;
    }
    size_t len = id_len + NOISE_HANDSHAKE_SIZE;
    out[0] = (uint8_t)(len >> 8);
    out[1] = (uint8_t)len;
    memcpy(out + 2, id, id_len);
    noise_init(&hs, (const uint8_t *)id, id_len, key);
    noise_write_1(&hs, e, NULL, 0, out + 2 + id_len);
    if (send_all(ch, out, 2 + len) != CHAN_OK) goto failed;

    /* [len][message 2] */
    int rc = recv_all(ch, in, sizeof in, deadline, 0);
    if (rc == CHAN_TIMEOUT) fail(ch, "handshake: timed out");
    if (rc != CHAN_OK) {
        /* The server gives no reason, and this is the usual one. */
        if (!strcmp(ch->error, "the server closed the connection"))
            fail(ch, "the server refused the handshake: unknown identity %s or wrong key", id);
        goto failed;
    }
    if (in[0] != 0 || in[1] != NOISE_HANDSHAKE_SIZE || !noise_read_2(&hs, in + 2, NOISE_HANDSHAKE_SIZE, NULL, &ch->tx, &ch->rx)) {
        fail(ch, "handshake: the server does not hold the key for %s", id);
        goto failed;
    }
    return CHAN_OK;

failed:
    net_close(ch->fd);
    ch->fd = -1;
    return CHAN_CLOSED;
}

int chan_send(chan_t *ch, const void *data, size_t len)
{
    uint8_t frame[2 + NOISE_FRAME_MAX + NOISE_TAG_SIZE];
    const uint8_t *p = data;
    do {
        size_t n = len > NOISE_FRAME_MAX ? NOISE_FRAME_MAX : len;
        size_t size = n + NOISE_TAG_SIZE;
        frame[0] = (uint8_t)(size >> 8);
        frame[1] = (uint8_t)size;
        noise_encrypt(&ch->tx, p, n, frame + 2);
        if (send_all(ch, frame, 2 + size) != CHAN_OK) return CHAN_CLOSED;
        p += n;
        len -= n;
    } while (len > 0);
    return CHAN_OK;
}

int chan_recv(chan_t *ch, uint8_t *out, size_t *len, int timeout_ms)
{
    uint8_t frame[NOISE_FRAME_MAX + NOISE_TAG_SIZE];
    uint8_t head[2];
    int rc = recv_all(ch, head, 2, deadline_in(timeout_ms), 0);
    if (rc != CHAN_OK) return rc;
    size_t size = (size_t)head[0] << 8 | head[1];
    if (size < NOISE_TAG_SIZE || size > sizeof frame) return fail(ch, "bad frame length %u", (unsigned)size);
    if (recv_all(ch, frame, size, deadline_in(STALL_MS), 1) != CHAN_OK) return CHAN_CLOSED;
    if (!noise_decrypt(&ch->rx, frame, size, out)) return fail(ch, "bad frame: it does not decrypt");
    *len = size - NOISE_TAG_SIZE;
    return CHAN_OK;
}

void chan_close(chan_t *ch)
{
    if (ch->fd >= 0) net_close(ch->fd);
    ch->fd = -1;
}
