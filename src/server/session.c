// what travels on a connection: the Noise handshake, then encrypted frames
// whose plaintext is a stream of lines. a connection on the unix socket has
// no handshake, and its frames are a length and the plaintext.
//
// every function that can close the connection returns ERR when it did, and
// its callers stop touching the connection

#define _GNU_SOURCE
#include "all.h"
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>

static void handshake_handler(event_t *rev);
static void frame_handler(event_t *rev);
static void write_handler(event_t *wev);

// why is NULL for a close that is not worth a line in the log
int session_close(connection_t *c, const char *why) {
    if (why) {
        printf("%s %s: closed: %s\n", connection_addr(c), c->id[0] ? c->id : "-", why);
    }

    connection_close(c);
    return ERR;
}

void session_start(connection_t *c) {
    c->write->handler = write_handler;

    if (c->local) {
        c->ctype = CTYPE_COMMANDER;
        c->read->handler = frame_handler;
        return;
    }

    c->read->handler = handshake_handler;
    timer_start(c->read, HANDSHAKE_TIMEOUT_MS);
}

// read what the socket has into the input buffer. OK if there is more to
// process, AGAIN once the socket is drained, ERR if the connection is gone.
// the socket is edge-triggered, so the handlers keep calling this until it
// stops returning OK
static int fill(connection_t *c) {
    buffer_t *b = c->buf;

    for (;;) {
        ssize_t n = recv(c->fd, b->in + b->in_len, sizeof(b->in) - b->in_len, 0);

        if (n > 0) {
            b->in_len += n;
            return OK;
        }

        if (n == 0) {
            // every `lab` command ends this way, and every stream
            return session_close(c, c->stream || (c->local && c->test_id == 0) ? NULL : "peer closed");
        }

        if (errno == EINTR) {
            continue;
        }

        if (errno == EAGAIN) {
            c->read->ready = 0;
            return AGAIN;
        }

        return session_close(c, strerror(errno));
    }
}

// write as much of the output buffer as the socket takes
static int flush(connection_t *c) {
    buffer_t *b = c->buf;

    while (b->out_pos < b->out_len) {
        ssize_t n = send(c->fd, b->out + b->out_pos, b->out_len - b->out_pos, MSG_NOSIGNAL);

        if (n >= 0) {
            b->out_pos += n;
            continue;
        }

        if (errno == EINTR) {
            continue;
        }

        if (errno == EAGAIN) {
            // the write handler carries on when the socket has room
            c->write->ready = 0;
            return OK;
        }

        return session_close(c, strerror(errno));
    }

    b->out_pos = 0;
    b->out_len = 0;

    if (c->finishing) {
        return session_close(c, NULL);
    }

    return OK;
}

// the write event's timer is for an answer the peer owes
static void write_handler(event_t *wev) {
    connection_t *c = wev->connection;

    if (wev->timed_out) {
        wev->timed_out = 0;
        control_timeout(c);
        return;
    }

    if (flush(c) != OK) {
        return;
    }

    // there may be room now for the frame the peer is holding
    if (c->peer && c->peer->blocked) {
        session_resume(c->peer);
    }

    // or for the answers to this connection's own next requests
    if (c->fd != -1 && c->blocked && !c->stream && c->buf->out_pos == c->buf->out_len) {
        session_resume(c);
    }
}

// close once the peer has been sent everything queued for it: the end of a
// stream's output must not be cut off because the other end closed first
int session_finish(connection_t *c) {
    if (c->buf->out_pos == c->buf->out_len) {
        return session_close(c, NULL);
    }

    c->finishing = 1;
    timer_start(c->write, STREAM_FLUSH_TIMEOUT_MS);

    return OK;
}

// room for `size` more bytes at the end of the output buffer, or NULL
static uint8_t *out_reserve(connection_t *c, size_t size) {
    buffer_t *b = c->buf;

    if (sizeof(b->out) - b->out_len < size && b->out_pos > 0) {
        memmove(b->out, b->out + b->out_pos, b->out_len - b->out_pos);
        b->out_len -= b->out_pos;
        b->out_pos = 0;
    }

    if (sizeof(b->out) - b->out_len < size) {
        return NULL;
    }

    return b->out + b->out_len;
}

// encrypt and queue, as many frames as it takes. a peer that lets the
// buffer fill up is closed: control lines are small, and a stream's frames
// are only sent when relay() has seen there is room
int session_send(connection_t *c, const void *data, size_t len) {
    const uint8_t *p = data;
    size_t tag = c->local ? 0 : NOISE_TAG_SIZE;

    do {
        size_t n = len > NOISE_FRAME_MAX ? NOISE_FRAME_MAX : len;
        size_t size = n + tag;
        uint8_t *out = out_reserve(c, 2 + size);

        if (out == NULL) {
            return session_close(c, "not reading: output buffer full");
        }

        out[0] = size >> 8;
        out[1] = size & 0xff;
        if (c->local) {
            memcpy(out + 2, p, n);
        } else {
            noise_encrypt(&c->tx, p, n, out + 2);
        }

        c->buf->out_len += 2 + size;

        p += n;
        len -= n;

        // make room for the next frame
        if (len > 0 && flush(c) != OK) {
            return ERR;
        }
    } while (len > 0);

    return flush(c);
}

int session_printf(connection_t *c, const char *fmt, ...) {
    char line[LINE_SIZE];
    va_list ap;

    va_start(ap, fmt);
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);

    if (n < 0 || (size_t)n >= sizeof(line)) {
        return session_close(c, "line too long to send");
    }

    return session_send(c, line, n);
}

// the client's handshake message: [len][identity][message 1]. OK when the
// session is established, AGAIN if it has not all arrived
static int handshake(connection_t *c) {
    buffer_t *b = c->buf;

    if (b->in_len < 2) {
        return AGAIN;
    }

    size_t len = b->in[0] << 8 | b->in[1];

    if (len <= NOISE_HANDSHAKE_SIZE || len > NOISE_ID_MAX + NOISE_HANDSHAKE_SIZE) {
        return session_close(c, "bad handshake length");
    }

    if (b->in_len < 2 + len) {
        return AGAIN;
    }

    // nothing may follow until the client has our reply and the keys
    if (b->in_len > 2 + len) {
        return session_close(c, "data after the handshake message");
    }

    size_t id_len = len - NOISE_HANDSHAKE_SIZE;
    char *id = (char *)b->in + 2;

    if (!noise_valid_id(id, id_len)) {
        return session_close(c, "bad identity");
    }

    memcpy(c->id, id, id_len);
    c->id[id_len] = '\0';

    uint8_t key[NOISE_KEY_SIZE];

    if (db_identity(c->server, c->id, key) != OK) {
        return session_close(c, "unknown identity");
    }

    noise_handshake_t hs;
    uint8_t e[32];
    uint8_t reply[2 + NOISE_HANDSHAKE_SIZE];

    noise_init(&hs, (uint8_t *)c->id, id_len, key);
    explicit_bzero(key, sizeof(key));

    if (!noise_read_1(&hs, b->in + 2 + id_len, NOISE_HANDSHAKE_SIZE, NULL)) {
        return session_close(c, "wrong key");
    }

    if (getrandom(e, sizeof(e), 0) != sizeof(e)) {
        return session_close(c, "getrandom failed");
    }

    reply[0] = 0;
    reply[1] = NOISE_HANDSHAKE_SIZE;
    noise_write_2(&hs, e, NULL, 0, reply + 2, &c->tx, &c->rx);
    explicit_bzero(e, sizeof(e));
    explicit_bzero(&hs, sizeof(hs));

    b->in_len = 0;

    // the reply is the one thing sent unencrypted. the output buffer is
    // empty, so it fits
    memcpy(out_reserve(c, sizeof(reply)), reply, sizeof(reply));
    b->out_len += sizeof(reply);

    if (flush(c) != OK) {
        return ERR;
    }

    c->ctype = CTYPE_AGENT;

    // until its first line says what the connection is for
    timer_start(c->read, HANDSHAKE_TIMEOUT_MS);

    return OK;
}

static void handshake_handler(event_t *rev) {
    connection_t *c = rev->connection;

    if (rev->timed_out) {
        session_close(c, "handshake timed out");
        return;
    }

    for (;;) {
        if (fill(c) != OK) {
            return;
        }

        int rc = handshake(c);

        if (rc == ERR) {
            return;
        }

        if (rc == OK) {
            rev->handler = frame_handler;
            frame_handler(rev);
            return;
        }
    }
}

// decrypted bytes are a stream of lines: a line may span frames and a frame
// may hold several
static int lines(connection_t *c, const uint8_t *data, size_t len) {
    buffer_t *b = c->buf;

    for (size_t i = 0; i < len; i++) {
        if (data[i] != '\n') {
            if (b->line_len == sizeof(b->line) - 1) {
                return session_close(c, "line too long");
            }

            b->line[b->line_len++] = data[i];
            continue;
        }

        b->line[b->line_len] = '\0';
        b->line_len = 0;

        if (control_line(c, b->line) != OK) {
            return ERR;
        }

        // that line made the connection a stream: frames from here on
        if (c->stream && i + 1 < len) {
            return session_close(c, "data after the line that opened a stream");
        }
    }

    return OK;
}

// whether a stream's next frame can go to its peer now
static int relay_ready(connection_t *c, size_t len) {
    connection_t *p = c->peer;

    if (c->finishing) {
        return OK; // to be dropped
    }

    // the agent has yet to connect for it
    if (p == NULL) {
        return AGAIN;
    }

    if (out_reserve(p, 2 + len + (p->local ? 0 : NOISE_TAG_SIZE)) == NULL) {
        c->blocked = 1;
        return AGAIN;
    }

    return OK;
}

// pass a stream's frame on as it came. ERR if this connection was closed
static int relay(connection_t *c, const uint8_t *data, size_t len) {
    if (c->finishing) {
        return OK;
    }

    // if the peer goes, so does this connection, or it is left finishing
    session_send(c->peer, data, len);

    return c->fd == -1 ? ERR : OK;
}

// consume every whole frame in the input buffer. AGAIN if a stream's frame
// has to wait for its peer, ERR if the connection was closed
static int frames(connection_t *c) {
    buffer_t *b = c->buf;
    size_t pos = 0;
    size_t tag = c->local ? 0 : NOISE_TAG_SIZE;
    int rc = OK;

    while (b->in_len - pos >= 2) {
        uint8_t *frame = b->in + pos;
        size_t size = frame[0] << 8 | frame[1];

        if (size < tag || size > NOISE_FRAME_MAX + tag) {
            return session_close(c, "bad frame length");
        }

        if (b->in_len - pos < 2 + size) {
            break;
        }

        // a frame that cannot be passed on stays here, still encrypted, and
        // nothing more is read: that is the backpressure
        if (c->stream && relay_ready(c, size - tag) != OK) {
            rc = AGAIN;
            break;
        }

        // likewise a peer that is behind on reading its answers is not
        // asked what it wants next until it has caught up
        if (!c->stream && b->out_len > b->out_pos) {
            c->blocked = 1;
            rc = AGAIN;
            break;
        }

        // in place, over the ciphertext
        if (!c->local && !noise_decrypt(&c->rx, frame + 2, size, frame + 2)) {
            return session_close(c, "bad frame: it does not decrypt");
        }

        if (c->stream) {
            if (relay(c, frame + 2, size - tag) != OK) {
                return ERR;
            }
        } else if (lines(c, frame + 2, size - tag) != OK) {
            return ERR;
        }

        pos += 2 + size;
    }

    memmove(b->in, b->in + pos, b->in_len - pos);
    b->in_len -= pos;

    return rc;
}

static void frame_handler(event_t *rev) {
    connection_t *c = rev->connection;

    if (rev->timed_out) {
        // on a test the read event's timer is the test's time limit
        if (c->ctype == CTYPE_COMMANDER) {
            rev->timed_out = 0;
            control_limit(c);
            return;
        }

        session_close(c, c->control ? "timed out: no ping" : "timed out: it never said what it is for");
        return;
    }

    do {
        if (frames(c) != OK) {
            return;
        }
    } while (fill(c) == OK);
}

// carry on with a stream that was waiting for its peer. the socket is
// edge-triggered and may have nothing new to report, so nothing else would
void session_resume(connection_t *c) {
    c->blocked = 0;
    frame_handler(c->read);
}
