/* lab-agent stream: run one command for the lab server, on a connection of
 * its own.
 *
 * The server asks for a command on the agent's control connection ("open
 * STREAM TEST HEX"), and the agent starts one of these for it. It connects
 * with the device's key like the agent itself, says which stream it is, and
 * from then on the server passes frames between it and the commander that
 * asked. The first byte of a frame says what it carries:
 *
 *   from the commander   0 DATA    the command's stdin; with no data, its end
 *   to the commander     0         nothing: the connection is alive
 *                        1 DATA    stdout
 *                        2 DATA    stderr
 *                        3 STATUS  the exit status in decimal, last
 *
 * The command gets LAB_DEVICE, LAB_TEST_ID and LAB_EXEC_ID in its environment, starts in
 * the home directory, and is killed if the connection closes before it ends.
 * A command named "lab-agent" is this agent itself, wherever it is installed.
 */
#include "agent.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CONNECT_TIMEOUT_MS 15000
#define LINGER_MS 3000

int stream_send(chan_t *ch, int type, const void *data, size_t len)
{
    uint8_t frame[NOISE_FRAME_MAX];
    if (len > STREAM_DATA_MAX) return CHAN_CLOSED;
    frame[0] = (uint8_t)type;
    if (len) memcpy(frame + 1, data, len);
    return chan_send(ch, frame, 1 + len);
}

void stream_message(chan_t *ch, const char *fmt, ...)
{
    char text[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    if (n > 0) stream_send(ch, STREAM_STDERR, text, (size_t)n < sizeof text ? (size_t)n : sizeof text - 1);
}

/* The status is the last thing said. Wait for the other end to close, so
 * that closing ours cannot cut the status off. */
void stream_end(chan_t *ch, int status)
{
    char text[16];
    char discard[1024];
    snprintf(text, sizeof text, "%d", status);
    if (stream_send(ch, STREAM_EXIT, text, strlen(text)) != CHAN_OK) return;
    shutdown(ch->fd, 1); /* SHUT_WR, SD_SEND */
    long long deadline = net_now_ms() + LINGER_MS;
    for (;;) {
        long long left = deadline - net_now_ms();
        struct pollfd p = {.fd = ch->fd, .events = POLLIN};
        if (left <= 0 || net_poll(&p, 1, (int)left) <= 0) break;
        if (recv(ch->fd, discard, sizeof discard, 0) <= 0 && !net_would_block()) break;
    }
    chan_close(ch);
}

int stream_main(int argc, char **argv)
{
    const char *id = NULL, *server = NULL, *key_path = NULL;
    int i = 0;
    for (; i + 1 < argc; i += 2) {
        const char **dst = !strcmp(argv[i], "--id") ? &id
                         : !strcmp(argv[i], "--server") ? &server
                         : !strcmp(argv[i], "--key") ? &key_path
                         : NULL;
        if (!dst) break;
        *dst = argv[i + 1];
    }
    struct sockaddr_in addr;
    uint8_t key[NOISE_KEY_SIZE];
    if (!id || !server || !key_path || (argc - i != 3 && argc - i != 5) || !chan_parse_addr(server, &addr) ||
        !chan_load_key(key_path, key)) {
        fprintf(stderr, "usage: lab-agent stream --id ID --server ADDRESS:PORT --key FILE STREAM TEST HEX [ROWSxCOLS TERM]\n"
                        "(started by `lab-agent connect`, not by hand)\n");
        return 2;
    }
    const char *stream = argv[i], *test = argv[i + 1], *hex = argv[i + 2];
    const char *size = argc - i == 5 ? argv[i + 3] : NULL, *term = argc - i == 5 ? argv[i + 4] : NULL;

    static chan_t ch;
    char line[64];
    if (chan_connect(&ch, &addr, id, key, CONNECT_TIMEOUT_MS) != CHAN_OK) {
        fprintf(stderr, "lab-agent stream: %s\n", ch.error);
        return 1;
    }
    snprintf(line, sizeof line, "stream %.40s\n", stream);
    if (chan_send(&ch, line, strlen(line)) != CHAN_OK) {
        fprintf(stderr, "lab-agent stream: %s\n", ch.error);
        return 1;
    }

    char **cmd = decode_argv(hex);
    if (!cmd) {
        stream_message(&ch, "lab-agent: malformed command\n");
        stream_end(&ch, 126);
        return 1;
    }
    return stream_run(&ch, id, test, stream, cmd, size, term);
}
