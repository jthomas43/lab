/* lab-agent connect: stay connected to the lab server and do what it says.
 *
 * The agent connects out, so the device needs no listening port and can sit
 * behind any NAT. Every connection is encrypted and authenticated with the
 * device's own key (see ../noise.h). When the
 * connection fails for any reason the agent connects again, backing off
 * while the server is unreachable.
 *
 * A device that is not connected runs nothing for any test: when the
 * connection is lost, and when the agent starts, it kills everything that was
 * started here for this device. The server has given the test up by then, or
 * will as soon as it notices.
 *
 * Once connected the agent says hello, then reads lines from the server:
 *
 *   pong          the answer to its own ping
 *   sweep TEST    the test is over: kill whatever it started here, then
 *                 answer "swept TEST". The server gives the device to nobody
 *                 else until it has that answer.
 *   open STREAM TEST HEX [ROWSxCOLS TERM]
 *                 run a command for the test. A new process does that, on a
 *                 connection of its own: see stream.c.
 */
#include "agent.h"
#include "../chan.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_BACKOFF_MS 60000
#define HEALTHY_AFTER_MS 30000  /* a connection that lasted this long resets the backoff */
#define CONNECT_TIMEOUT_MS 15000
#define PING_INTERVAL_MS 20000

/* Give up on a server that has said nothing for this long. Generous, because
 * this connection often shares the link a test is saturating, and losing it
 * fails the test. */
#define SILENCE_LIMIT_MS 75000

#define LINE_SIZE 8192 /* as the server's */

/* How this agent was told to connect: a stream connects the same way. */
static const char *agent_id, *agent_server, *agent_key_path;

static void logmsg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "lab-agent connect: ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

/* Kill every process tagged with the test.
 * This waits out the grace period, a second or two with nothing else read. */
static int sweep(chan_t *ch, const char *test)
{
    char reply[64], id[32];
    char *args[] = {"--test", id, NULL};

    if (!*test || strlen(test) >= sizeof id || strspn(test, "0123456789") != strlen(test)) {
        logmsg("ignoring a sweep of a bad test id");
        return 1;
    }
    strcpy(id, test);
    if (kill_main(2, args) != 0) logmsg("could not clean up after test %s", test);
    /* Answered either way: there is nothing more this agent can do, and the
     * server is holding the device back until it hears. */
    snprintf(reply, sizeof reply, "swept %s\n", test);
    return chan_send(ch, reply, strlen(reply)) == CHAN_OK;
}

/* Kill everything started on this device for any test: every command is
 * tagged with the device's id (LAB_DEVICE). Like a sweep, this can take a
 * second or two. */
static void kill_everything(void)
{
    char id[NOISE_ID_MAX + 1];
    char *args[] = {"--device", id, NULL};
    snprintf(id, sizeof id, "%s", agent_id);
    if (kill_main(2, args) != 0) logmsg("could not clean up after losing the server");
}

/* Start the process that runs a command. If it cannot be started there is
 * nothing to say: the server gives up on a stream nobody connects for. */
static int open_stream(chan_t *ch, char *args)
{
    char *stream = strtok(args, " "), *test = strtok(NULL, " "), *hex = strtok(NULL, " ");
    char *size = strtok(NULL, " "), *term = strtok(NULL, " "); /* both or neither: a terminal */
    if (!stream || !test || !hex || strspn(stream, "0123456789") != strlen(stream) ||
        strspn(test, "0123456789") != strlen(test) || (size && !term)) {
        logmsg("ignoring a malformed open");
        return 1;
    }
    char *argv[] = {"--id",   (char *)agent_id, "--server", (char *)agent_server, "--key",
                    (char *)agent_key_path, stream, test, hex, size, term, NULL};
    if (!stream_spawn(ch, size ? 11 : 9, argv)) logmsg("could not start a process for stream %s", stream);
    return 1;
}

/* One line from the server, without its newline. Returns 0 to drop the connection. */
static int handle_line(chan_t *ch, char *line)
{
    if (!strcmp(line, "pong")) return 1;
    if (!strncmp(line, "sweep ", 6)) return sweep(ch, line + 6);
    if (!strncmp(line, "open ", 5)) return open_stream(ch, line + 5);
    if (!strncmp(line, "err ", 4)) {
        logmsg("the server says: %s", line + 4);
        return 1;
    }
    /* A newer server may say things this agent does not know. */
    logmsg("ignoring: %s", line);
    return 1;
}

/* Talk to the server until the connection fails. */
static void serve(chan_t *ch)
{
    char hello[128], line[LINE_SIZE];
    uint8_t data[NOISE_FRAME_MAX];
    size_t line_len = 0, len;

    snprintf(hello, sizeof hello, "hello version=%s protocol=%d os=%s arch=%s\n", LAB_AGENT_VERSION, LAB_PROTOCOL,
             platform_os(), platform_arch());
    if (chan_send(ch, hello, strlen(hello)) != CHAN_OK) return;

    long long heard = net_now_ms(), next_ping = heard + PING_INTERVAL_MS;
    for (;;) {
        long long now = net_now_ms();
        if (now - heard >= SILENCE_LIMIT_MS) {
            snprintf(ch->error, sizeof ch->error, "the server has been silent for %ds", SILENCE_LIMIT_MS / 1000);
            return;
        }
        if (now >= next_ping) {
            if (chan_send(ch, "ping\n", 5) != CHAN_OK) return;
            next_ping = now + PING_INTERVAL_MS;
        }

        int rc = chan_recv(ch, data, &len, (int)(next_ping - now));
        if (rc == CHAN_CLOSED) return;
        if (rc == CHAN_TIMEOUT) continue;
        heard = net_now_ms();

        /* The plaintext is a stream: a line may span frames. */
        for (size_t i = 0; i < len; i++) {
            if (data[i] != '\n') {
                if (line_len == sizeof line - 1) {
                    snprintf(ch->error, sizeof ch->error, "the server sent a line longer than %d bytes", LINE_SIZE);
                    return;
                }
                line[line_len++] = (char)data[i];
                continue;
            }
            line[line_len] = '\0';
            line_len = 0;
            if (!handle_line(ch, line)) return;
        }
    }
}

/* The next delay: doubled up to the limit, or back to the start after a
 * connection that held. */
static long long backoff(long long delay, long long connected_ms)
{
    if (connected_ms >= HEALTHY_AFTER_MS) return 1000;
    return delay * 2 > MAX_BACKOFF_MS ? MAX_BACKOFF_MS : delay * 2;
}

/* Somewhere in the upper half of the delay, so that agents cut off together
 * do not all come back in the same instant. */
static long long jitter(long long delay)
{
    unsigned r;
    if (!net_random(&r, sizeof r)) r = (unsigned)rand();
    return delay / 2 + (long long)(r % (unsigned)(delay / 2 + 1));
}

int connect_main(int argc, char **argv)
{
    const char *id = NULL, *server = NULL, *key_path = NULL;

    for (int i = 0; i < argc; i++) {
        const char **dst = !strcmp(argv[i], "--id") ? &id
                         : !strcmp(argv[i], "--server") ? &server
                         : !strcmp(argv[i], "--key") ? &key_path
                         : NULL;
        if (!dst || i + 1 >= argc) {
            fprintf(stderr, "lab-agent connect: bad argument: %s\n", argv[i]);
            return 2;
        }
        *dst = argv[++i];
    }
    if (!id || !server || !key_path) {
        fprintf(stderr, "lab-agent connect: --id, --server and --key are required\n");
        return 2;
    }
    if (!noise_valid_id(id, strlen(id))) {
        fprintf(stderr, "lab-agent connect: bad id: %s (letters, digits, . _ - only)\n", id);
        return 2;
    }
    struct sockaddr_in addr;
    if (!chan_parse_addr(server, &addr)) {
        fprintf(stderr, "lab-agent connect: bad server: %s (expected an IPv4 address and port, A.B.C.D:PORT)\n",
                server);
        return 2;
    }
    uint8_t key[NOISE_KEY_SIZE];
    if (!chan_load_key(key_path, key)) {
        fprintf(stderr, "lab-agent connect: cannot read a key from %s (expected 64 hex digits)\n", key_path);
        return 2;
    }

    agent_id = id;
    agent_server = server;
    agent_key_path = key_path;

    kill_everything(); /* what an agent that died left behind */

    static chan_t ch;
    long long delay = 500; /* doubled before its first use */
    for (;;) {
        long long started = net_now_ms(), connected_ms = 0;
        if (chan_connect(&ch, &addr, id, key, CONNECT_TIMEOUT_MS) == CHAN_OK) {
            logmsg("connected to %s as %s", server, id);
            serve(&ch);
            chan_close(&ch);
            kill_everything();
            connected_ms = net_now_ms() - started;
        }
        delay = backoff(delay, connected_ms);
        long long wait = jitter(delay);
        logmsg("%s; trying again in %.1fs", ch.error, (double)wait / 1000);
        net_sleep_ms(wait);
    }
}
