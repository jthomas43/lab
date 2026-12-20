/* Noise_NNpsk0_25519_ChaChaPoly_BLAKE2b: the encryption on every connection
 * to the lab server. See docs/server-design.md.
 *
 *   -> psk, e
 *   <- e, ee
 *
 * An ephemeral X25519 exchange, authenticated on both sides by a 32-byte
 * pre-shared key. Everything here is a pure function over buffers: no
 * sockets, no allocation, no randomness (the caller supplies the ephemeral
 * private key). Shared by the server and the agent.
 *
 * Wire format, as the callers frame it (lengths are 2 bytes, big endian):
 *
 *   client -> server   [len][identity, cleartext][message 1: 48 bytes]
 *   server -> client   [len][message 2: 48 bytes]
 *   then, each way     [len][ciphertext][tag: 16 bytes]
 *
 * The identity is the Noise prologue, so both sides must agree on it for the
 * handshake to succeed. Handshake payloads are empty.
 */
#ifndef LAB_NOISE_H
#define LAB_NOISE_H

#include <stddef.h>
#include <stdint.h>

#define NOISE_KEY_SIZE 32
#define NOISE_TAG_SIZE 16
#define NOISE_HASH_SIZE 64
#define NOISE_HANDSHAKE_SIZE (32 + NOISE_TAG_SIZE) /* either message, with an empty payload */

#define NOISE_FRAME_MAX 16384 /* most plaintext in one transport frame */
#define NOISE_ID_MAX 64       /* longest identity */

/* One direction of a session. */
typedef struct {
    uint8_t k[NOISE_KEY_SIZE];
    uint64_t n;
} noise_cipher_t;

typedef struct {
    uint8_t h[NOISE_HASH_SIZE];
    uint8_t ck[NOISE_HASH_SIZE];
    noise_cipher_t cipher;
    uint8_t e[32]; /* the initiator's ephemeral private key, between messages */
} noise_handshake_t;

/* Both sides start the same way. */
void noise_init(noise_handshake_t *hs, const uint8_t *prologue, size_t prologue_len,
                const uint8_t psk[NOISE_KEY_SIZE]);

/* Message 1, initiator to responder. `out` gets 48 + payload_len bytes.
 * `e` is 32 fresh random bytes. */
void noise_write_1(noise_handshake_t *hs, const uint8_t e[32], const uint8_t *payload, size_t payload_len,
                   uint8_t *out);

/* Returns 1 and the payload (len - 48 bytes) if the message is authentic: the
 * sender holds the same psk and used the same prologue. */
int noise_read_1(noise_handshake_t *hs, const uint8_t *msg, size_t len, uint8_t *payload);

/* Message 2, responder to initiator. `out` gets 48 + payload_len bytes. The
 * handshake is then finished: `tx` encrypts what the responder sends, `rx`
 * decrypts what it receives. */
void noise_write_2(noise_handshake_t *hs, const uint8_t e[32], const uint8_t *payload, size_t payload_len,
                   uint8_t *out, noise_cipher_t *tx, noise_cipher_t *rx);

/* Returns 1, the payload and the initiator's ciphers if the message is authentic. */
int noise_read_2(noise_handshake_t *hs, const uint8_t *msg, size_t len, uint8_t *payload, noise_cipher_t *tx,
                 noise_cipher_t *rx);

/* Transport. `out` gets len + NOISE_TAG_SIZE bytes and may be `plain`. */
void noise_encrypt(noise_cipher_t *c, const uint8_t *plain, size_t len, uint8_t *out);

/* `len` includes the tag. Returns 1 and len - NOISE_TAG_SIZE bytes in `out`
 * (which may be `msg`), or 0 if the message is not authentic, in which case
 * the session is dead: the counters no longer match. */
int noise_decrypt(noise_cipher_t *c, const uint8_t *msg, size_t len, uint8_t *out);

/* 64 hex digits, optionally followed by whitespace -> 32 bytes. Returns 1 if well formed. */
int noise_parse_key(const char *hex, uint8_t key[NOISE_KEY_SIZE]);

/* An identity is a device or user name: a letter or digit, then letters,
 * digits, '.', '_' or '-', at most NOISE_ID_MAX bytes. */
int noise_valid_id(const char *id, size_t len);

#endif
