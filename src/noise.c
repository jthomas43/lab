/* Noise_NNpsk0_25519_ChaChaPoly_BLAKE2b. See noise.h.
 *
 * Follows the Noise specification (revision 34) section 5, with the names it
 * uses: h is the handshake hash, ck the chaining key, and MixHash, MixKey,
 * MixKeyAndHash, EncryptAndHash and Split are the functions below.
 */
#include "noise.h"
#include "monocypher/monocypher.h"

#include <string.h>

#define HASHLEN NOISE_HASH_SIZE
#define BLOCKLEN 128 /* BLAKE2b's block size, for HMAC */
#define TAG NOISE_TAG_SIZE

static const char PROTOCOL[] = "Noise_NNpsk0_25519_ChaChaPoly_BLAKE2b";

static void hmac(uint8_t out[HASHLEN], const uint8_t key[HASHLEN], const uint8_t *a, size_t a_len, const uint8_t *b,
                 size_t b_len)
{
    uint8_t pad[BLOCKLEN], inner[HASHLEN];
    crypto_blake2b_ctx ctx;

    memset(pad, 0x36, sizeof pad);
    for (size_t i = 0; i < HASHLEN; i++) pad[i] ^= key[i];
    crypto_blake2b_init(&ctx, HASHLEN);
    crypto_blake2b_update(&ctx, pad, sizeof pad);
    crypto_blake2b_update(&ctx, a, a_len);
    crypto_blake2b_update(&ctx, b, b_len);
    crypto_blake2b_final(&ctx, inner);

    memset(pad, 0x5c, sizeof pad);
    for (size_t i = 0; i < HASHLEN; i++) pad[i] ^= key[i];
    crypto_blake2b_init(&ctx, HASHLEN);
    crypto_blake2b_update(&ctx, pad, sizeof pad);
    crypto_blake2b_update(&ctx, inner, sizeof inner);
    crypto_blake2b_final(&ctx, out);

    crypto_wipe(pad, sizeof pad);
    crypto_wipe(inner, sizeof inner);
}

/* The first `count` (1 to 3) outputs of HKDF(ck, input), HASHLEN bytes each. */
static void hkdf(const uint8_t ck[HASHLEN], const uint8_t *input, size_t input_len, int count,
                 uint8_t out[][HASHLEN])
{
    uint8_t temp[HASHLEN];
    hmac(temp, ck, input, input_len, NULL, 0);
    for (int i = 0; i < count; i++) {
        uint8_t counter = (uint8_t)(i + 1);
        if (i == 0) hmac(out[0], temp, NULL, 0, &counter, 1);
        else hmac(out[i], temp, out[i - 1], HASHLEN, &counter, 1);
    }
    crypto_wipe(temp, sizeof temp);
}

static void mix_hash(noise_handshake_t *hs, const uint8_t *data, size_t len)
{
    crypto_blake2b_ctx ctx;
    crypto_blake2b_init(&ctx, HASHLEN);
    crypto_blake2b_update(&ctx, hs->h, HASHLEN);
    crypto_blake2b_update(&ctx, data, len);
    crypto_blake2b_final(&ctx, hs->h);
}

static void set_key(noise_cipher_t *c, const uint8_t *k)
{
    memcpy(c->k, k, NOISE_KEY_SIZE); /* a HASHLEN output truncated to 32 bytes */
    c->n = 0;
}

static void mix_key(noise_handshake_t *hs, const uint8_t *input, size_t len)
{
    uint8_t out[2][HASHLEN];
    hkdf(hs->ck, input, len, 2, out);
    memcpy(hs->ck, out[0], HASHLEN);
    set_key(&hs->cipher, out[1]);
    crypto_wipe(out, sizeof out);
}

static void mix_key_and_hash(noise_handshake_t *hs, const uint8_t *input, size_t len)
{
    uint8_t out[3][HASHLEN];
    hkdf(hs->ck, input, len, 3, out);
    memcpy(hs->ck, out[0], HASHLEN);
    mix_hash(hs, out[1], HASHLEN);
    set_key(&hs->cipher, out[2]);
    crypto_wipe(out, sizeof out);
}

/* ChaCha20-Poly1305 as in RFC 8439. The nonce is 4 zero bytes, then the
 * counter in little endian. Monocypher's context is made for a stream of
 * messages under its own rekeying; used for exactly one message it is the
 * standard construction. */
static void aead_init(crypto_aead_ctx *ctx, noise_cipher_t *c)
{
    uint8_t nonce[12] = {0};
    for (int i = 0; i < 8; i++) nonce[4 + i] = (uint8_t)(c->n >> (8 * i));
    crypto_aead_init_ietf(ctx, c->k, nonce);
    c->n++;
}

static void aead_encrypt(noise_cipher_t *c, const uint8_t *ad, size_t ad_len, const uint8_t *plain, size_t len,
                         uint8_t *out)
{
    crypto_aead_ctx ctx;
    aead_init(&ctx, c);
    crypto_aead_write(&ctx, out, out + len, ad, ad_len, plain, len);
    crypto_wipe(&ctx, sizeof ctx);
}

static int aead_decrypt(noise_cipher_t *c, const uint8_t *ad, size_t ad_len, const uint8_t *msg, size_t len,
                        uint8_t *out)
{
    if (len < TAG) return 0;
    crypto_aead_ctx ctx;
    aead_init(&ctx, c);
    int ok = crypto_aead_read(&ctx, out, msg + len - TAG, ad, ad_len, msg, len - TAG) == 0;
    crypto_wipe(&ctx, sizeof ctx);
    return ok;
}

/* `out` gets len + TAG bytes. */
static void encrypt_and_hash(noise_handshake_t *hs, const uint8_t *plain, size_t len, uint8_t *out)
{
    aead_encrypt(&hs->cipher, hs->h, HASHLEN, plain, len, out);
    mix_hash(hs, out, len + TAG);
}

static int decrypt_and_hash(noise_handshake_t *hs, const uint8_t *msg, size_t len, uint8_t *out)
{
    uint8_t h[HASHLEN];
    memcpy(h, hs->h, HASHLEN);
    mix_hash(hs, msg, len); /* before decrypting: out may be msg */
    return aead_decrypt(&hs->cipher, h, HASHLEN, msg, len, out);
}

static void split(noise_handshake_t *hs, noise_cipher_t *initiator_tx, noise_cipher_t *responder_tx)
{
    uint8_t out[2][HASHLEN];
    hkdf(hs->ck, NULL, 0, 2, out);
    set_key(initiator_tx, out[0]);
    set_key(responder_tx, out[1]);
    crypto_wipe(out, sizeof out);
    crypto_wipe(hs->ck, sizeof hs->ck);
    crypto_wipe(&hs->cipher, sizeof hs->cipher);
    crypto_wipe(hs->e, sizeof hs->e);
}

/* The "e" token of a psk handshake: the public key goes into the hash and the key. */
static void mix_ephemeral(noise_handshake_t *hs, const uint8_t pub[32])
{
    mix_hash(hs, pub, 32);
    mix_key(hs, pub, 32);
}

void noise_init(noise_handshake_t *hs, const uint8_t *prologue, size_t prologue_len,
                const uint8_t psk[NOISE_KEY_SIZE])
{
    memset(hs, 0, sizeof *hs);
    memcpy(hs->h, PROTOCOL, sizeof PROTOCOL - 1); /* shorter than HASHLEN, so zero padded, not hashed */
    memcpy(hs->ck, hs->h, HASHLEN);
    mix_hash(hs, prologue, prologue_len);
    mix_key_and_hash(hs, psk, NOISE_KEY_SIZE); /* the "psk" token, first in message 1 */
}

void noise_write_1(noise_handshake_t *hs, const uint8_t e[32], const uint8_t *payload, size_t payload_len,
                   uint8_t *out)
{
    memcpy(hs->e, e, 32);
    crypto_x25519_public_key(out, e);
    mix_ephemeral(hs, out);
    encrypt_and_hash(hs, payload, payload_len, out + 32);
}

int noise_read_1(noise_handshake_t *hs, const uint8_t *msg, size_t len, uint8_t *payload)
{
    if (len < NOISE_HANDSHAKE_SIZE) return 0;
    memcpy(hs->e, msg, 32); /* the initiator's public key, for "ee" in message 2 */
    mix_ephemeral(hs, msg);
    return decrypt_and_hash(hs, msg + 32, len - 32, payload);
}

void noise_write_2(noise_handshake_t *hs, const uint8_t e[32], const uint8_t *payload, size_t payload_len,
                   uint8_t *out, noise_cipher_t *tx, noise_cipher_t *rx)
{
    uint8_t dh[32];
    crypto_x25519_public_key(out, e);
    mix_ephemeral(hs, out);
    crypto_x25519(dh, e, hs->e);
    mix_key(hs, dh, sizeof dh);
    crypto_wipe(dh, sizeof dh);
    encrypt_and_hash(hs, payload, payload_len, out + 32);
    split(hs, rx, tx);
}

int noise_read_2(noise_handshake_t *hs, const uint8_t *msg, size_t len, uint8_t *payload, noise_cipher_t *tx,
                 noise_cipher_t *rx)
{
    uint8_t dh[32];
    if (len < NOISE_HANDSHAKE_SIZE) return 0;
    mix_ephemeral(hs, msg);
    crypto_x25519(dh, hs->e, msg);
    mix_key(hs, dh, sizeof dh);
    crypto_wipe(dh, sizeof dh);
    if (!decrypt_and_hash(hs, msg + 32, len - 32, payload)) return 0;
    split(hs, tx, rx);
    return 1;
}

void noise_encrypt(noise_cipher_t *c, const uint8_t *plain, size_t len, uint8_t *out)
{
    aead_encrypt(c, NULL, 0, plain, len, out);
}

int noise_decrypt(noise_cipher_t *c, const uint8_t *msg, size_t len, uint8_t *out)
{
    return aead_decrypt(c, NULL, 0, msg, len, out);
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int noise_parse_key(const char *hex, uint8_t key[NOISE_KEY_SIZE])
{
    for (int i = 0; i < NOISE_KEY_SIZE; i++) {
        int hi = hexval((unsigned char)hex[2 * i]);
        int lo = hi < 0 ? -1 : hexval((unsigned char)hex[2 * i + 1]);
        if (lo < 0) return 0;
        key[i] = (uint8_t)(hi << 4 | lo);
    }
    const char *rest = hex + 2 * NOISE_KEY_SIZE;
    return rest[strspn(rest, " \t\r\n")] == '\0';
}

int noise_valid_id(const char *id, size_t len)
{
    if (len < 1 || len > NOISE_ID_MAX) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)id[i];
        int alnum = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!alnum && (i == 0 || (c != '.' && c != '_' && c != '-'))) return 0;
    }
    return 1;
}
