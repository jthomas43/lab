/* The reflector: tells each sender what its address looks like from here. */
#include "reflect.h"
#include "net.h"
#include "proto.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#define MAX_PORTS 16

static void answer(int fd)
{
    char in[LABR_MAX_DATAGRAM + 1], out[LABR_REQ_SIZE], nonce[LABR_NONCE_LEN + 1], ip[INET_ADDRSTRLEN];
    struct sockaddr_in from;
    socklen_t fromlen = sizeof from;
    unsigned reply_port;

    int n = (int)recvfrom(fd, in, sizeof in, 0, (struct sockaddr *)&from, &fromlen);
    if (n < 0 || n > LABR_MAX_DATAGRAM) return; /* oversized datagrams arrive as MAX + 1 */
    if (!labr_parse_request(in, n, nonce, &reply_port)) return;
    if (!inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip)) return;

    int len = labr_format_reply(out, nonce, ip, ntohs(from.sin_port));
    if (reply_port != 0) from.sin_port = htons((unsigned short)reply_port);
    sendto(fd, out, len, 0, (struct sockaddr *)&from, sizeof from);
}

int reflect_run(const char *prog, int argc, char **argv)
{
    struct pollfd fds[MAX_PORTS];

    if (argc < 1 || argc > MAX_PORTS) {
        fprintf(stderr, "usage: %s PORT [PORT...]   (UDP, at most %d ports)\n", prog, MAX_PORTS);
        return 2;
    }
    for (int i = 0; i < argc; i++) {
        char *end;
        long port = strtol(argv[i], &end, 10);
        if (*end || port < 1 || port > 65535) {
            fprintf(stderr, "%s: bad port: %s\n", prog, argv[i]);
            return 2;
        }
        int fd = (int)socket(AF_INET, SOCK_DGRAM, 0);
        struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons((unsigned short)port)};
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (fd < 0 || bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
            fprintf(stderr, "%s: cannot listen on udp port %ld: %s\n", prog, port, net_error());
            return 1;
        }
        fds[i].fd = fd;
        fds[i].events = POLLIN;
    }
    fprintf(stderr, "%s: reflecting on %d udp port%s\n", prog, argc, argc == 1 ? "" : "s");

    for (;;) {
        if (net_poll(fds, argc, -1) < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "%s: poll: %s\n", prog, net_error());
            return 1;
        }
        for (int i = 0; i < argc; i++)
            if (fds[i].revents & POLLIN) answer(fds[i].fd);
    }
}
