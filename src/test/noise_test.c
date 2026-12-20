/* Checks noise.c against the published test vector for
 * Noise_NNpsk0_25519_ChaChaPoly_BLAKE2b (cacophony's vectors/cacophony.txt),
 * then that tampering and a wrong key or identity are refused.
 */
#include "../noise.h"

#include <stdio.h>
#include <string.h>

static int failures;

#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
            failures++;                                                \
        }                                                              \
    } while (0)

static size_t unhex(const char *hex, uint8_t *out)
{
    size_t n = strlen(hex) / 2;
    for (size_t i = 0; i < n; i++) {
        unsigned v;
        sscanf(hex + 2 * i, "%2x", &v);
        out[i] = (uint8_t)v;
    }
    return n;
}

static int equals_hex(const uint8_t *data, size_t len, const char *hex)
{
    uint8_t want[256];
    return strlen(hex) == 2 * len && unhex(hex, want) == len && !memcmp(data, want, len);
}

static const char *PROLOGUE = "4a6f686e2047616c74";
static const char *PSK = "54686973206973206d7920417573747269616e20706572737065637469766521";
static const char *INIT_E = "893e28b9dc6ca8d611ab664754b8ceb7bac5117349a4439a6b0569da977c464a";
static const char *RESP_E = "bbdb4cdbd309f1a1f2e1456967fe288cadd6f712d65dc7b7793d5e63da6b375b";
static const char *HANDSHAKE_HASH =
    "ed5e9692d0ab507b6c2beec3f584fd5b127817a9d20b26cd50aa72c507260fa31aa7d88dd3723316338af37ce0b4cfb2923aeb848bbf2b"
    "934911306f01ffc963";

/* Payload and ciphertext of each message; initiator and responder alternate. */
static const char *MESSAGES[][2] = {
    {"4c756477696720766f6e204d69736573",
     "ca35def5ae56cec33dc2036731ab14896bc4c75dbb07a61f879f8e3afa4c7944ed63df2f5a12aee1185ee9c50305f2ecf12421dcb53c04"
     "7a63b784cf7c54a105"},
    {"4d757272617920526f746862617264",
     "95ebc60d2b1fa672c1f46a8aa265ef51bfe38e7ccb39ec5be34069f1448088430e0fe7d5c0c9b92f7478716c8852f1b4f389edb75e3ebe"
     "546fafafd5b6f0f7"},
    {"462e20412e20486179656b", "0fe04b26dcfbb69f8a6a94c61f1a26ef88769218d32f5d17c068a6"},
    {"4361726c204d656e676572", "2239e0c540c01f09eb1f4cc5258fd5acfefff18a5a3773f21b7bfe"},
    {"4a65616e2d426170746973746520536179", "f216cb03d30fb8af1e561fe02a07552d09b416e27a75e62c77d193718b0bdaae9f"},
    {"457567656e2042f6686d20766f6e2042617765726b",
     "6e8baf98b944184dd7dc5ef14d8108cbeca626de118a5460f3308e294d61e17238bce29bd9"},
};

static void test_vector(void)
{
    uint8_t prologue[32], psk[32], init_e[32], resp_e[32], payload[64], msg[128], got[128];
    size_t prologue_len = unhex(PROLOGUE, prologue);
    unhex(PSK, psk);
    unhex(INIT_E, init_e);
    unhex(RESP_E, resp_e);

    noise_handshake_t init, resp;
    noise_cipher_t init_tx, init_rx, resp_tx, resp_rx;
    noise_init(&init, prologue, prologue_len, psk);
    noise_init(&resp, prologue, prologue_len, psk);

    size_t n = unhex(MESSAGES[0][0], payload);
    noise_write_1(&init, init_e, payload, n, msg);
    CHECK(equals_hex(msg, n + NOISE_HANDSHAKE_SIZE, MESSAGES[0][1]));
    CHECK(noise_read_1(&resp, msg, n + NOISE_HANDSHAKE_SIZE, got));
    CHECK(!memcmp(got, payload, n));

    n = unhex(MESSAGES[1][0], payload);
    noise_write_2(&resp, resp_e, payload, n, msg, &resp_tx, &resp_rx);
    CHECK(equals_hex(msg, n + NOISE_HANDSHAKE_SIZE, MESSAGES[1][1]));
    CHECK(noise_read_2(&init, msg, n + NOISE_HANDSHAKE_SIZE, got, &init_tx, &init_rx));
    CHECK(!memcmp(got, payload, n));

    CHECK(equals_hex(init.h, NOISE_HASH_SIZE, HANDSHAKE_HASH));
    CHECK(equals_hex(resp.h, NOISE_HASH_SIZE, HANDSHAKE_HASH));

    for (int i = 2; i < 6; i++) {
        noise_cipher_t *tx = i % 2 ? &resp_tx : &init_tx;
        noise_cipher_t *rx = i % 2 ? &init_rx : &resp_rx;
        n = unhex(MESSAGES[i][0], payload);
        noise_encrypt(tx, payload, n, msg);
        CHECK(equals_hex(msg, n + NOISE_TAG_SIZE, MESSAGES[i][1]));
        CHECK(noise_decrypt(rx, msg, n + NOISE_TAG_SIZE, msg)); /* in place */
        CHECK(!memcmp(msg, payload, n));
    }
}

/* One handshake with empty payloads, as the lab uses it. Returns 1 if both
 * sides accepted, and then checks that a frame crosses in each direction. */
static int handshake(const char *init_id, const uint8_t *init_psk, const char *resp_id, const uint8_t *resp_psk,
                     int corrupt)
{
    uint8_t init_e[32], resp_e[32], msg1[NOISE_HANDSHAKE_SIZE], msg2[NOISE_HANDSHAKE_SIZE];
    memset(init_e, 0x11, sizeof init_e);
    memset(resp_e, 0x22, sizeof resp_e);

    noise_handshake_t init, resp;
    noise_cipher_t init_tx, init_rx, resp_tx, resp_rx;
    noise_init(&init, (const uint8_t *)init_id, strlen(init_id), init_psk);
    noise_init(&resp, (const uint8_t *)resp_id, strlen(resp_id), resp_psk);

    noise_write_1(&init, init_e, NULL, 0, msg1);
    if (corrupt == 1) msg1[40] ^= 1;
    if (!noise_read_1(&resp, msg1, sizeof msg1, NULL)) return 0;
    noise_write_2(&resp, resp_e, NULL, 0, msg2, &resp_tx, &resp_rx);
    if (corrupt == 2) msg2[5] ^= 1;
    if (!noise_read_2(&init, msg2, sizeof msg2, NULL, &init_tx, &init_rx)) return 0;

    uint8_t frame[5 + NOISE_TAG_SIZE], plain[5];
    noise_encrypt(&init_tx, (const uint8_t *)"hello", 5, frame);
    CHECK(noise_decrypt(&resp_rx, frame, sizeof frame, plain) && !memcmp(plain, "hello", 5));
    noise_encrypt(&resp_tx, (const uint8_t *)"world", 5, frame);
    CHECK(noise_decrypt(&init_rx, frame, sizeof frame, plain) && !memcmp(plain, "world", 5));

    /* A replayed frame fails: the receiver's counter has moved on. */
    CHECK(!noise_decrypt(&init_rx, frame, sizeof frame, plain));
    return 1;
}

static void test_rejections(void)
{
    uint8_t key[32], other[32];
    memset(key, 0xaa, sizeof key);
    memset(other, 0xab, sizeof other);

    CHECK(handshake("dev1", key, "dev1", key, 0));
    CHECK(!handshake("dev1", key, "dev1", other, 0)); /* wrong key */
    CHECK(!handshake("dev1", key, "dev2", key, 0));   /* claims another identity */
    CHECK(!handshake("dev1", key, "dev1", key, 1));   /* message 1 altered */
    CHECK(!handshake("dev1", key, "dev1", key, 2));   /* message 2 altered */
}

static void test_transport_tamper(void)
{
    noise_cipher_t tx = {.k = {1, 2, 3}}, rx = tx;
    uint8_t frame[4 + NOISE_TAG_SIZE], plain[4];
    noise_encrypt(&tx, (const uint8_t *)"data", 4, frame);
    frame[2] ^= 0x80;
    CHECK(!noise_decrypt(&rx, frame, sizeof frame, plain));
    CHECK(!noise_decrypt(&rx, frame, NOISE_TAG_SIZE - 1, plain)); /* shorter than a tag */
}

static void test_parsing(void)
{
    uint8_t key[32];
    CHECK(noise_parse_key("000102030405060708090a0b0c0d0e0f101112131415161718191A1B1C1D1E1F\n", key));
    CHECK(key[0] == 0 && key[10] == 10 && key[31] == 31);
    CHECK(!noise_parse_key("0001", key));
    CHECK(!noise_parse_key("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f00", key));
    CHECK(!noise_parse_key("zz0102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f", key));

    CHECK(noise_valid_id("pixel5", 6));
    CHECK(noise_valid_id("a.b_c-d", 7));
    CHECK(!noise_valid_id("", 0));
    CHECK(!noise_valid_id("-dev", 4));
    CHECK(!noise_valid_id("de v", 4));
    CHECK(!noise_valid_id("dev\n", 4));
}

int main(void)
{
    test_vector();
    test_rejections();
    test_transport_tamper();
    test_parsing();
    if (failures) return 1;
    puts("noise: ok");
    return 0;
}
