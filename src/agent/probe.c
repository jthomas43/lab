/* lab-agent probe: how does this device look from outside?
 *
 * Sends one request to each reflector from a single UDP socket and compares
 * the source addresses they report. The classification follows what hyperdht
 * cares about when it decides whether two peers can holepunch:
 *
 *   open        packets reach a port we never sent from: no NAT or firewall
 *   consistent  the NAT gives this socket the same public port whoever it talks to
 *   random      the public port changes per destination
 *   unknown     not enough answers to tell
 *
 * Output is one line of JSON on stdout. Exit status is 0 if at least one
 * reflector answered.
 */
#include "agent.h"
#include "../net.h"
#include "../proto.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef SO_BINDTODEVICE
#include <errno.h>
#include <net/if.h>
#include <sys/ioctl.h>
#endif

#define MAX_REFLECTORS 16
#define ATTEMPTS 3

struct reflector {
    const char *name; /* as given on the command line */
    struct sockaddr_in addr;
    char nonce[LABR_NONCE_LEN + 1];      /* mapping request */
    char open_nonce[LABR_NONCE_LEN + 1]; /* open-port request */
    int sampled, open_reply;
    char ip[INET_ADDRSTRLEN]; /* our address as this reflector saw it */
    unsigned port;
};

static struct reflector refl[MAX_REFLECTORS];
static int nrefl;

static void make_nonce(char *out)
{
    unsigned char raw[LABR_NONCE_LEN / 2];
    if (!net_random(raw, sizeof raw)) {
        for (size_t i = 0; i < sizeof raw; i++) raw[i] = (unsigned char)rand();
    }
    for (size_t i = 0; i < sizeof raw; i++) sprintf(out + 2 * i, "%02x", raw[i]);
}

static int parse_reflector(const char *arg, struct reflector *r)
{
    char host[64];
    const char *colon = strrchr(arg, ':');
    if (!colon || colon == arg || (size_t)(colon - arg) >= sizeof host) return 0;
    memcpy(host, arg, (size_t)(colon - arg));
    host[colon - arg] = 0;
    char *end;
    long port = strtol(colon + 1, &end, 10);
    if (*end || port < 1 || port > 65535) return 0;
    memset(r, 0, sizeof *r);
    r->name = arg;
    r->addr.sin_family = AF_INET;
    r->addr.sin_port = htons((unsigned short)port);
    /* Addresses only: a static binary cannot resolve names on every platform. */
    return inet_pton(AF_INET, host, &r->addr.sin_addr) == 1;
}

static int open_socket(const char *iface)
{
    int fd = (int)socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in from = {.sin_family = AF_INET};
#ifdef SO_BINDTODEVICE
    if (iface && setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, iface, (socklen_t)strlen(iface) + 1) < 0) {
        /* Binding to a device needs a privilege an Android app does not have.
         * Binding to the interface's address is the next best thing: packets
         * leave with that source address, and Android routes by it. */
        struct ifreq req;
        memset(&req, 0, sizeof req);
        snprintf(req.ifr_name, sizeof req.ifr_name, "%s", iface);
        if (errno != EPERM || ioctl(fd, SIOCGIFADDR, &req) < 0 || req.ifr_addr.sa_family != AF_INET) {
            fprintf(stderr, "lab-agent probe: cannot bind to interface %s: %s\n", iface, net_error());
            net_close(fd);
            return -1;
        }
        from.sin_addr = ((struct sockaddr_in *)&req.ifr_addr)->sin_addr;
    }
#else
    if (iface) {
        fprintf(stderr, "lab-agent probe: --iface is not supported on this platform\n");
        net_close(fd);
        return -1;
    }
#endif
    if (bind(fd, (struct sockaddr *)&from, sizeof from) < 0) {
        net_close(fd);
        return -1;
    }
    return fd;
}

static unsigned local_port(int fd)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof addr;
    return getsockname(fd, (struct sockaddr *)&addr, &len) == 0 ? ntohs(addr.sin_port) : 0;
}

/* The source address the kernel would use to reach the first reflector. */
static void local_address(const char *iface, char *out)
{
    out[0] = 0;
    int fd = open_socket(iface);
    if (fd < 0) return;
    struct sockaddr_in addr;
    socklen_t len = sizeof addr;
    if (connect(fd, (struct sockaddr *)&refl[0].addr, sizeof refl[0].addr) == 0 &&
        getsockname(fd, (struct sockaddr *)&addr, &len) == 0)
        inet_ntop(AF_INET, &addr.sin_addr, out, INET_ADDRSTRLEN);
    net_close(fd);
}

/* Read replies on fd until `deadline`; returns early once `want` have arrived. */
static void collect(int fd, long long deadline, int open_phase, int want)
{
    int got = 0;
    while (got < want) {
        long long left = deadline - net_now_ms();
        if (left <= 0) return;
        struct pollfd p = {.fd = fd, .events = POLLIN};
        if (net_poll(&p, 1, (int)left) <= 0) return;

        char buf[LABR_MAX_DATAGRAM + 1], nonce[LABR_NONCE_LEN + 1], ip[INET_ADDRSTRLEN];
        unsigned port;
        int n = (int)recv(fd, buf, sizeof buf, 0);
        if (n <= 0 || !labr_parse_reply(buf, n, nonce, ip, &port)) continue;
        for (int i = 0; i < nrefl; i++) {
            struct reflector *r = &refl[i];
            if (open_phase) {
                if (!r->open_reply && !strcmp(nonce, r->open_nonce)) r->open_reply = 1, got++;
            } else if (!r->sampled && !strcmp(nonce, r->nonce)) {
                r->sampled = 1, got++;
                snprintf(r->ip, sizeof r->ip, "%s", ip);
                r->port = port;
            }
        }
    }
}

/* Send to every reflector still missing an answer, a few times, since UDP drops. */
static void exchange(int send_fd, int recv_fd, int open_phase, unsigned reply_port, long timeout_ms)
{
    for (int attempt = 0; attempt < ATTEMPTS; attempt++) {
        int waiting = 0;
        for (int i = 0; i < nrefl; i++) {
            struct reflector *r = &refl[i];
            if (open_phase ? (!r->sampled || r->open_reply) : r->sampled) continue;
            char req[LABR_REQ_SIZE];
            int len = labr_format_request(req, open_phase ? r->open_nonce : r->nonce, reply_port);
            sendto(send_fd, req, len, 0, (struct sockaddr *)&r->addr, sizeof r->addr);
            waiting++;
        }
        if (!waiting) return;
        collect(recv_fd, net_now_ms() + timeout_ms / ATTEMPTS, open_phase, waiting);
    }
}

/* Same rules as hyperdht's Nat._updateFirewall, except that two agreeing or
 * two disagreeing samples are accepted where hyperdht would wait for a third. */
static const char *classify(int sampled, int open_replies, int top, int second, int hosts)
{
    if (sampled == 0) return "unknown";
    if (top == sampled && open_replies >= (sampled >= 5 ? 3 : 1)) return "open";
    if (sampled < 2) return "unknown";
    if (sampled == 2) return top == 2 ? "consistent" : "random";
    if (top >= 3) return "consistent";
    if (top == 1) return "random";
    /* top == 2 */
    if (hosts == 1 && sampled > 3) return "random";
    if (hosts > 1 && second > 1) return "consistent"; /* double hit on two different IPs */
    if (sampled > 4) return "random";
    return "unknown";
}

int probe_main(int argc, char **argv)
{
    const char *iface = NULL;
    long timeout_ms = 3000;

    int i = 0;
    for (; i < argc && argv[i][0] == '-'; i++) {
        if (!strcmp(argv[i], "--iface") && i + 1 < argc) {
            iface = argv[++i];
        } else if (!strcmp(argv[i], "--timeout") && i + 1 < argc) {
            timeout_ms = strtol(argv[++i], NULL, 10);
        } else {
            fprintf(stderr, "lab-agent probe: bad argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (i >= argc || argc - i > MAX_REFLECTORS || timeout_ms < 100) {
        fprintf(stderr, "usage: lab-agent probe [--iface IF] [--timeout MS] IP:PORT [IP:PORT...]\n");
        return 2;
    }
    for (; i < argc; i++) {
        if (!parse_reflector(argv[i], &refl[nrefl])) {
            fprintf(stderr, "lab-agent probe: bad reflector (want IPv4:PORT): %s\n", argv[i]);
            return 2;
        }
        make_nonce(refl[nrefl].nonce);
        make_nonce(refl[nrefl].open_nonce);
        nrefl++;
    }

    /* Every mapping request leaves from `sock`: the NAT mapping belongs to the
     * source port, so one socket is the only way to compare what reflectors see.
     * `idle` never sends anything; it exists to see if packets can reach it. */
    int sock = open_socket(iface), idle = open_socket(iface);
    if (sock < 0 || idle < 0) {
        fprintf(stderr, "lab-agent probe: cannot open sockets: %s\n", net_error());
        return 1;
    }
    char local[INET_ADDRSTRLEN];
    local_address(iface, local);

    exchange(sock, sock, 0, 0, timeout_ms);
    exchange(sock, idle, 1, local_port(idle), timeout_ms / 2);

    /* Tally: how many reflectors agree on ip:port, and how many public IPs we have. */
    int sampled = 0, open_replies = 0, top = 0, second = 0, hosts = 0, best = -1;
    for (int a = 0; a < nrefl; a++) {
        if (!refl[a].sampled) continue;
        sampled++;
        open_replies += refl[a].open_reply;
        int first_full = 1, first_host = 1, hits = 0;
        for (int b = 0; b < nrefl; b++) {
            if (!refl[b].sampled) continue;
            int same_ip = !strcmp(refl[a].ip, refl[b].ip);
            if (b < a && same_ip) first_host = 0;
            if (same_ip && refl[a].port == refl[b].port) {
                hits++;
                if (b < a) first_full = 0;
            }
        }
        hosts += first_host;
        if (!first_full) continue; /* count each distinct ip:port once */
        if (hits > top) second = top, top = hits, best = a;
        else if (hits > second) second = hits;
    }
    const char *firewall = classify(sampled, open_replies, top, second, hosts);

    printf("{\"local_addr\":");
    if (local[0]) printf("\"%s\"", local); else printf("null");
    printf(",\"local_port\":%u,\"public_addr\":", local_port(sock));
    if (best >= 0) printf("\"%s\"", refl[best].ip); else printf("null");
    printf(",\"firewall\":\"%s\",\"reflectors\":%d,\"sampled\":%d,\"open_replies\":%d,\"samples\":[",
           firewall, nrefl, sampled, open_replies);
    for (int a = 0, first = 1; a < nrefl; a++) {
        if (!refl[a].sampled) continue;
        printf("%s{\"reflector\":\"%s\",\"addr\":\"%s\",\"port\":%u,\"open\":%s}", first ? "" : ",",
               refl[a].name, refl[a].ip, refl[a].port, refl[a].open_reply ? "true" : "false");
        first = 0;
    }
    printf("]}\n");
    return sampled > 0 ? 0 : 1;
}
