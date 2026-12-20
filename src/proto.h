/* Reflector protocol, shared by the reflector and the agent's probe.
 *
 * One UDP datagram each way, plain text so it can be poked at with nc:
 *
 *   request:  "LABR1 <nonce> <reply_port>\n"   zero-padded to LABR_REQ_SIZE
 *   reply:    "LABR1 <nonce> <ip> <port>\n"
 *
 * <nonce> is 16 lowercase hex digits chosen by the sender and echoed back.
 * <ip> <port> is the source address the reflector saw on the request, i.e. the
 * sender's public address after any NAT.
 *
 * <reply_port> is normally 0: reply to the address the request came from. A
 * non-zero value asks for the reply to go to that port on the same IP instead,
 * which tests whether the sender accepts packets on a port it never sent from.
 * Only the port can be redirected, never the IP.
 *
 * A reply is always shorter than LABR_REQ_SIZE and shorter requests are
 * dropped, so the reflector cannot be used to amplify traffic.
 */
#ifndef LAB_PROTO_H
#define LAB_PROTO_H

#include <stdio.h>
#include <string.h>

#define LABR_MAGIC "LABR1"
#define LABR_NONCE_LEN 16
#define LABR_REQ_SIZE 64
#define LABR_MAX_DATAGRAM 512

/* Fills buf (LABR_REQ_SIZE bytes) and returns the datagram length. */
static inline int labr_format_request(char *buf, const char *nonce, unsigned reply_port)
{
    memset(buf, 0, LABR_REQ_SIZE);
    snprintf(buf, LABR_REQ_SIZE, LABR_MAGIC " %s %u\n", nonce, reply_port);
    return LABR_REQ_SIZE;
}

/* nonce must hold LABR_NONCE_LEN + 1 bytes. Returns 1 if the datagram is a valid request. */
static inline int labr_parse_request(const char *data, int len, char *nonce, unsigned *reply_port)
{
    char text[LABR_MAX_DATAGRAM + 1];
    if (len < LABR_REQ_SIZE || len > LABR_MAX_DATAGRAM) return 0;
    memcpy(text, data, (size_t)len);
    text[len] = 0;
    if (sscanf(text, LABR_MAGIC " %16[0-9a-f] %u", nonce, reply_port) != 2) return 0;
    return strlen(nonce) == LABR_NONCE_LEN && *reply_port <= 65535;
}

/* buf must hold LABR_REQ_SIZE bytes. Returns the datagram length. */
static inline int labr_format_reply(char *buf, const char *nonce, const char *ip, unsigned port)
{
    return snprintf(buf, LABR_REQ_SIZE, LABR_MAGIC " %s %s %u\n", nonce, ip, port);
}

/* nonce: LABR_NONCE_LEN + 1 bytes, ip: 16 bytes. Returns 1 if the datagram is a valid reply. */
static inline int labr_parse_reply(const char *data, int len, char *nonce, char *ip, unsigned *port)
{
    char text[LABR_MAX_DATAGRAM + 1];
    if (len <= 0 || len > LABR_MAX_DATAGRAM) return 0;
    memcpy(text, data, (size_t)len);
    text[len] = 0;
    if (sscanf(text, LABR_MAGIC " %16[0-9a-f] %15[0-9.] %u", nonce, ip, port) != 3) return 0;
    return strlen(nonce) == LABR_NONCE_LEN && *port <= 65535;
}

#endif
