/* The client end of a connection to the lab server: connect, Noise
 * handshake, then encrypted frames. Used by the agent.
 * Blocking, with timeouts; one connection per chan_t. The server has its own
 * non-blocking version of the same framing in server/session.c.
 */
#ifndef LAB_CHAN_H
#define LAB_CHAN_H

#include "net.h"
#include "noise.h"

#define CHAN_OK 1
#define CHAN_TIMEOUT 0
#define CHAN_CLOSED (-1)

typedef struct {
    int fd;
    noise_cipher_t tx, rx;
    char error[160]; /* why the last call failed */
} chan_t;

/* "A.B.C.D:PORT" -> addr. Addresses only: the agent is a static binary and
 * cannot resolve names on every platform. */
int chan_parse_addr(const char *text, struct sockaddr_in *addr);

/* The first line of a key file: 64 hex digits. */
int chan_load_key(const char *path, uint8_t key[NOISE_KEY_SIZE]);

/* Connect and authenticate as `id`. CHAN_OK, or CHAN_CLOSED with ch->error
 * set. A server that does not know the identity, or holds a different key
 * for it, closes the connection without a word. */
int chan_connect(chan_t *ch, const struct sockaddr_in *addr, const char *id, const uint8_t key[NOISE_KEY_SIZE],
                 int timeout_ms);

/* Send bytes, split into frames as needed. CHAN_OK or CHAN_CLOSED. */
int chan_send(chan_t *ch, const void *data, size_t len);

/* Receive one frame into `out` (NOISE_FRAME_MAX bytes). CHAN_TIMEOUT if
 * nothing arrived within timeout_ms (-1 waits forever). Never reads past the
 * frame it returns, so the socket polls as readable exactly when another
 * frame has started to arrive. */
int chan_recv(chan_t *ch, uint8_t *out, size_t *len, int timeout_ms);

void chan_close(chan_t *ch);

#endif
