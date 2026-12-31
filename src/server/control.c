// the lines of the control protocol. one or more words, then a newline
//
//   agent -> server      hello [version=V] [protocol=N] [os=OS] [arch=ARCH]
//                        ping
//                        swept TEST
//   server -> agent      pong
//                        sweep TEST      kill what the test started, then say swept
//                        open STREAM TEST HEX   run a command, see "streams" below
//
//   commander -> server  devices
//   server -> commander  device ID ADDRESS SECONDS VERSION OS ARCH TEST USABLE   (one per connected agent)
//                                        USABLE is "ok", or "old" or "new": the agent
//                                        speaks a protocol this server does not
//                        ok
//
//   commander -> server  take TYPE HOLDER [limit=SECONDS] DEVICE...
//                                        the server ends the test after SECONDS
//                                        (default 1800). limit=0: never
//   server -> commander  taken TEST
//                  or    offline DEVICE          (one per device with no agent)
//                        err offline
//                  or    incompatible DEVICE old|new   (one per agent this server cannot use)
//                        err incompatible
//                  or    busy device|network ID TEST held|ending   (one per thing another test has)
//                        err busy        "ending" is a device cleaning up, free in a moment
//
//   commander -> server  end done|failed|aborted
//   server -> commander  ok              once every device has cleaned up
//
//   server -> commander  lost DEVICE     at any time during a test
//
//   commander -> server  stop TEST       end another connection's test
//   server -> commander  ok
//   server -> the test   stopped         then the server closes its connection
//
//   server -> commander  stopped limit SECONDS   the test ran past its limit,
//                                        then the server closes its connection
//
// a request the server cannot serve is answered with "err REASON". TEST is
// "-" where there is none.
//
// streams. a command on a device gets two connections of its own, which the
// server joins:
//
//   commander -> server  exec TEST DEVICE HEX [ROWSxCOLS TERM]
//                                                on a new connection. HEX is the
//                                                command's arguments joined by NUL bytes.
//                                                with a size, the command runs on a
//                                                terminal of that size and kind
//   server -> agent      open STREAM TEST HEX [ROWSxCOLS TERM]
//                                                on the agent's control connection
//   agent -> server      stream STREAM           on a new connection
//
// after its one line each of the two sends frames, not lines, and the server
// passes them to the other unread. the first byte of a frame says what it is:
//
//   commander -> agent   0 DATA     the command's stdin, and with no data its end
//                        5 ROWSxCOLS  the terminal's new size
//   agent -> commander   0          nothing: the connection is alive
//                        1 DATA     stdout
//                        2 DATA     stderr
//                        3 STATUS   the exit status in decimal, then the agent closes
//   server -> commander  4 REASON   the server ended the stream, then closes
//
// closing either connection closes the other, and the agent kills the
// command if it was still running. any connection on the unix socket may
// exec in any running test: the socket's permissions are the only gate.
//
// TEST 0 is no test: the command runs on any connected device, held or not,
// for as long as the commander's connection lasts. the end of a test on the
// device does not touch it; the device losing the server kills it, like
// everything else the agent started.
//
// a test is the commander's connection, from `take` until it closes, and a
// held device is its agent's connection on that test's list.

#define _GNU_SOURCE
#include "all.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

// keep a word from a peer only if it is safe to print and to send on as one
// word of a line. anything else becomes "-"
static void set_word(char *dst, const char *src) {
    size_t len = strlen(src);
    int ok = len > 0 && len < WORD_SIZE;

    for (size_t i = 0; ok && i < len; i++) {
        char ch = src[i];

        ok = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '.' ||
             ch == '_' || ch == '-';
    }

    strcpy(dst, ok ? src : "-");
}

static int is_name(const char *word) {
    return word != NULL && noise_valid_id(word, strlen(word));
}

// the agent's control connection for an identity, if it has one
static connection_t *find_agent(server_t *server, const char *id) {
    for (int i = 0; i < MAX_SOCKET; i++) {
        connection_t *c = &server->connection[i];

        if (c->fd != -1 && c->control && strcmp(c->id, id) == 0) {
            return c;
        }
    }

    return NULL;
}

// -- tests ------------------------------------------------------------------

static network_t *find_network(server_t *server, const char *id) {
    for (int i = 0; i < MAX_NETWORK; i++) {
        network_t *n = &server->network[i];

        if (n->owner && strcmp(n->id, id) == 0) {
            return n;
        }
    }

    return NULL;
}

static void release_networks(connection_t *t) {
    for (int i = 0; i < MAX_NETWORK; i++) {
        if (t->server->network[i].owner == t) {
            t->server->network[i].owner = NULL;
        }
    }
}

// whether this server can use an agent: "ok", or how its protocol is wrong
static const char *usable(const connection_t *a) {
    return a->protocol < PROTOCOL_MIN ? "old" : a->protocol > PROTOCOL_MAX ? "new" : "ok";
}

static void agent_unlink(connection_t *a) {
    connection_t **p = &a->owner->agents;

    while (*p != a) {
        p = &(*p)->owner_next;
    }

    *p = a->owner_next;
    a->owner = NULL;
    a->owner_next = NULL;
}

// tell an agent to kill whatever the test started on its device. the device
// is not free again until the agent says it has. may close the agent
static void agent_sweep(connection_t *a, uint64_t test_id) {
    a->sweeping = 1;
    a->sweep_test = test_id;

    timer_start(a->write, SWEEP_TIMEOUT_MS);
    session_printf(a, "sweep %llu\n", (unsigned long long)test_id);
}

// the last device of a test that said how it went is clean: tell the
// commander, which has been waiting for that
static int test_done(connection_t *t) {
    printf("test %llu: ended\n", (unsigned long long)t->test_id);

    release_networks(t);
    t->test_id = 0;
    t->ending = 0;

    return session_printf(t, "ok\n");
}

// -- streams ----------------------------------------------------------------

// end a stream from the server's side: tell the commander's end why, and
// close both. `c` is the commander's end, and may be closed on return
static void stream_fail(connection_t *c, const char *fmt, ...) {
    char frame[256] = {4};
    va_list ap;

    va_start(ap, fmt);
    int n = vsnprintf(frame + 1, sizeof(frame) - 1, fmt, ap);
    va_end(ap);

    connection_t *p = c->peer;

    if (p) {
        c->peer = NULL;
        p->peer = NULL;
        session_close(p, NULL);
    }

    timer_stop(c->write);

    if (session_send(c, frame, 1 + (n < (int)sizeof(frame) - 1 ? n : (int)sizeof(frame) - 2)) == OK) {
        session_finish(c);
    }
}

// end every stream of a test, or to a device
static void close_streams(server_t *server, uint64_t test_id, const char *device, const char *why) {
    for (int i = 0; i < MAX_SOCKET; i++) {
        connection_t *c = &server->connection[i];

        if (c->fd == -1 || !c->stream || !c->local || c->finishing) {
            continue;
        }

        if ((test_id && c->stream_test == test_id) || (device && strcmp(c->device, device) == 0)) {
            stream_fail(c, "%s", why);
        }
    }
}

static connection_t *find_agent(server_t *server, const char *id);

// ROWSxCOLS
static int is_size(const char *s) {
    size_t rows = strspn(s, "0123456789");
    size_t cols = s[rows] == 'x' ? strspn(s + rows + 1, "0123456789") : 0;

    return rows >= 1 && rows <= 4 && cols >= 1 && cols <= 4 && s[rows + 1 + cols] == 0;
}

static int commander_exec(connection_t *c, char *args) {
    server_t *server = c->server;

    if (c->test_id) {
        return session_printf(c, "err a test's own connection cannot be a stream\n");
    }

    char *test = strtok(args, " ");
    char *device = strtok(NULL, " ");
    char *hex = strtok(NULL, " ");
    char *size = strtok(NULL, " ");
    char *term = strtok(NULL, " ");
    size_t len = hex ? strlen(hex) : 0;

    // from here on the commander reads frames, so errors are frames too
    c->stream = 1;

    if (!test || !*test || strspn(test, "0123456789") != strlen(test) || !is_name(device) || len == 0 ||
        (size && (!term || !is_size(size) || !is_name(term))) || strtok(NULL, " ")) {
        stream_fail(c, "usage: exec TEST DEVICE HEX [ROWSxCOLS TERM]");
        return ERR;
    }

    if (len % 2 || strspn(hex, "0123456789abcdef") != len || len > LINE_SIZE - 128) {
        stream_fail(c, "the command is not hex, or is longer than %d bytes", (LINE_SIZE - 128) / 2);
        return ERR;
    }

    uint64_t test_id = strtoull(test, NULL, 10);
    connection_t *a = find_agent(server, device);

    if (test_id == 0) {
        // no test: a command for any connected device, whoever holds it. it
        // takes nothing, so nothing is released when it ends, and the end of
        // a test on the device leaves it running
        if (a == NULL) {
            stream_fail(c, "%s is offline", device);
            return ERR;
        }

        if (strcmp(usable(a), "ok") != 0) {
            stream_fail(c, "the agent on %s is too %s for this server", device, usable(a));
            return ERR;
        }

        if (a->owner) {
            printf("test %llu: a command outside the test was started on %s\n", (unsigned long long)a->owner->test_id,
                   device);
        }
    } else if (a == NULL || a->owner == NULL || a->owner->test_id != test_id || a->owner->ending) {
        stream_fail(c, "%s is not held by test %s", device, test);
        return ERR;
    }

    if (size && a->protocol < PROTOCOL_TERMINAL) {
        stream_fail(c, "the agent on %s is too old to run a terminal: upgrade it", device);
        return ERR;
    }

    c->stream_id = ++server->next_stream;
    c->stream_test = test_id;
    strcpy(c->device, device);
    timer_start(c->write, STREAM_OPEN_TIMEOUT_MS);

    // if the agent cannot be told it is closed, and this stream with it
    session_printf(a, "open %llu %llu %s%s%s%s%s\n", (unsigned long long)c->stream_id, (unsigned long long)test_id, hex,
                   size ? " " : "", size ? size : "", size ? " " : "", size ? term : "");

    return c->fd == -1 || c->finishing ? ERR : OK;
}

// an agent's new connection says which stream it is for
static int agent_stream(connection_t *c, char *args) {
    server_t *server = c->server;
    uint64_t id = strtoull(args, NULL, 10);
    connection_t *p = NULL;

    for (int i = 0; i < MAX_SOCKET && id; i++) {
        connection_t *x = &server->connection[i];

        // only the device the commander named may answer
        if (x->fd != -1 && x->stream && x->local && x->stream_id == id && x->peer == NULL && !x->finishing &&
            strcmp(x->device, c->id) == 0) {
            p = x;
        }
    }

    if (p == NULL) {
        return session_close(c, "no commander is waiting for that stream");
    }

    c->stream = 1;
    c->stream_id = id;
    c->stream_test = p->stream_test;
    c->peer = p;
    p->peer = c;

    timer_stop(c->read);
    timer_stop(p->write);

    // the commander may have sent the command's input already
    session_resume(p);

    return c->fd == -1 ? ERR : OK;
}

static int commander_take(connection_t *c, char *args) {
    server_t *server = c->server;

    if (c->test_id) {
        return session_printf(c, "err this connection already has a test\n");
    }

    char *type = strtok(args, " ");
    char *holder = strtok(NULL, " ");

    if (!is_name(type) || !is_name(holder)) {
        return session_printf(c, "err usage: take TYPE HOLDER [limit=SECONDS] DEVICE...\n");
    }

    connection_t *agents[MAX_TAKE];
    int nagents = 0;
    int noffline = 0;
    int nincompatible = 0;
    unsigned long limit_s = TEST_LIMIT_S;

    for (char *word = strtok(NULL, " "); word; word = strtok(NULL, " ")) {
        // not a device: '=' is in no name
        if (strncmp(word, "limit=", 6) == 0) {
            char *end;

            limit_s = strtoul(word + 6, &end, 10);

            if (word[6] == '\0' || *end != '\0' || limit_s > TEST_LIMIT_MAX_S) {
                return session_printf(c, "err bad limit: seconds, at most %d, or 0 for none\n", TEST_LIMIT_MAX_S);
            }

            continue;
        }

        if (!is_name(word)) {
            return session_printf(c, "err bad device id\n");
        }

        connection_t *a = find_agent(server, word);
        int repeated = 0;

        if (a == NULL) {
            noffline++;

            if (session_printf(c, "offline %s\n", word) != OK) {
                return ERR;
            }

            continue;
        }

        if (usable(a)[0] != 'o') {
            nincompatible++;

            if (session_printf(c, "incompatible %s %s\n", word, usable(a)) != OK) {
                return ERR;
            }

            continue;
        }

        for (int i = 0; i < nagents; i++) {
            repeated |= agents[i] == a;
        }

        if (repeated) {
            continue;
        }

        if (nagents == MAX_TAKE) {
            return session_printf(c, "err more than %d devices\n", MAX_TAKE);
        }

        agents[nagents++] = a;
    }

    if (noffline) {
        return session_printf(c, "err offline\n");
    }

    if (nincompatible) {
        return session_printf(c, "err incompatible\n");
    }

    if (nagents == 0) {
        return session_printf(c, "err usage: take TYPE HOLDER DEVICE...\n");
    }

    // a test holds every network its devices are on, so that no other test
    // loads a link this one is measuring
    char networks[MAX_NETWORK][NAME_SIZE];
    int nnetworks = 0;
    int nfree = 0;
    int nbusy = 0;

    for (int i = 0; i < nagents; i++) {
        if (db_networks(server, agents[i]->id, networks, &nnetworks) != OK) {
            return session_printf(c, "err cannot list the networks of %s\n", agents[i]->id);
        }
    }

    for (int i = 0; i < nagents; i++) {
        connection_t *a = agents[i];

        if (a->owner == NULL && !a->sweeping) {
            continue;
        }

        nbusy++;

        // no test owns it, or the one that does is waiting for it to sweep
        int ending = a->owner == NULL || a->owner->ending;

        if (session_printf(c, "busy device %s %llu %s\n", a->id,
                           (unsigned long long)(a->owner ? a->owner->test_id : a->sweep_test),
                           ending ? "ending" : "held") != OK) {
            return ERR;
        }
    }

    for (int i = 0; i < nnetworks; i++) {
        network_t *n = find_network(server, networks[i]);

        if (n == NULL) {
            continue;
        }

        nbusy++;

        if (session_printf(c, "busy network %s %llu %s\n", n->id, (unsigned long long)n->owner->test_id,
                           n->owner->ending ? "ending" : "held") != OK) {
            return ERR;
        }
    }

    if (nbusy) {
        return session_printf(c, "err busy\n");
    }

    for (int i = 0; i < MAX_NETWORK; i++) {
        nfree += server->network[i].owner == NULL;
    }

    if (nfree < nnetworks) {
        return session_printf(c, "err more than %d networks held at once\n", MAX_NETWORK);
    }

    if (db_test_start(server, type, holder, agents, nagents, networks, nnetworks, &c->test_id) != OK) {
        c->test_id = 0;
        return session_printf(c, "err cannot record the test in the database\n");
    }

    for (int i = 0; i < nagents; i++) {
        agents[i]->owner = c;
        agents[i]->owner_next = c->agents;
        c->agents = agents[i];
    }

    for (int i = 0, n = 0; n < nnetworks; i++) {
        if (server->network[i].owner == NULL) {
            strcpy(server->network[i].id, networks[n++]);
            server->network[i].owner = c;
        }
    }

    c->limit_s = (uint32_t)limit_s;

    if (c->limit_s) {
        timer_start(c->read, c->limit_s * 1000);
    }

    printf("test %llu: %s by %s, devices: %d, networks: %d, limit: %us\n", (unsigned long long)c->test_id, type,
           holder, nagents, nnetworks, c->limit_s);

    return session_printf(c, "taken %llu\n", (unsigned long long)c->test_id);
}

static int commander_end(connection_t *c, char *status) {
    if (c->test_id == 0 || c->ending) {
        return session_printf(c, "err no test to end\n");
    }

    if (strcmp(status, "done") != 0 && strcmp(status, "failed") != 0 && strcmp(status, "aborted") != 0) {
        return session_printf(c, "err usage: end done|failed|aborted\n");
    }

    db_test_end(c->server, c->test_id, status);
    c->ending = 1;
    timer_stop(c->read); // its time limit

    close_streams(c->server, c->test_id, NULL, "the test ended");

    if (c->fd == -1) {
        return ERR;
    }

    // an agent that cannot be told is closed, which takes it off the list,
    // and when that empties the list the commander has its answer
    for (connection_t *a = c->agents, *next; a; a = next) {
        next = a->owner_next;
        agent_sweep(a, c->test_id);
    }

    if (c->fd == -1) {
        return ERR;
    }

    // every device was lost before the end
    if (c->ending && c->agents == NULL) {
        return test_done(c);
    }

    return OK;
}

// -- agents -----------------------------------------------------------------

static int agent_hello(connection_t *c, char *args) {
    if (c->control) {
        return session_printf(c, "err already said hello\n");
    }

    // an agent that reconnects before the server noticed its old connection
    // die takes over: the newcomer has just proved it holds the key. a test
    // that held the old connection has lost the device
    connection_t *old = find_agent(c->server, c->id);

    if (old) {
        session_close(old, "replaced by a new connection");
    }

    strcpy(c->agent_version, "-");
    strcpy(c->os, "-");
    strcpy(c->arch, "-");
    c->protocol = 1;

    // words it does not know are for a newer server
    for (char *word = strtok(args, " "); word; word = strtok(NULL, " ")) {
        if (strncmp(word, "version=", 8) == 0) {
            set_word(c->agent_version, word + 8);
        } else if (strncmp(word, "protocol=", 9) == 0) {
            c->protocol = atoi(word + 9);
        } else if (strncmp(word, "os=", 3) == 0) {
            set_word(c->os, word + 3);
        } else if (strncmp(word, "arch=", 5) == 0) {
            set_word(c->arch, word + 5);
        }
    }

    c->control = 1;
    timer_start(c->read, IDLE_TIMEOUT_MS);

    printf("%s %s: agent %s on %s/%s, protocol %d\n", connection_addr(c), c->id, c->agent_version, c->os, c->arch,
           c->protocol);

    // it stays connected, so that `lab devices` can show what is wrong with
    // it, and is told, for its own log. no test can take it
    if (usable(c)[0] != 'o') {
        printf("%s %s: unusable: its protocol is too %s for this server (%d to %d)\n", connection_addr(c), c->id,
               usable(c), PROTOCOL_MIN, PROTOCOL_MAX);

        return session_printf(c, "err this agent speaks protocol %d and the server %d to %d: upgrade the %s\n",
                              c->protocol, PROTOCOL_MIN, PROTOCOL_MAX, usable(c)[0] == 'n' ? "server" : "agent");
    }

    return OK;
}

static int agent_swept(connection_t *c) {
    connection_t *t = c->owner;

    c->sweeping = 0;
    timer_stop(c->write);

    if (t) {
        agent_unlink(c);

        if (t->ending && t->agents == NULL) {
            test_done(t);
        }
    }

    return OK;
}

static int agent_line(connection_t *c, char *command, char *args) {
    if (strcmp(command, "hello") == 0) {
        return agent_hello(c, args);
    }

    if (strcmp(command, "stream") == 0 && !c->control) {
        return agent_stream(c, args);
    }

    if (strcmp(command, "ping") == 0 && c->control) {
        timer_start(c->read, IDLE_TIMEOUT_MS);
        return session_printf(c, "pong\n");
    }

    if (strcmp(command, "swept") == 0 && c->sweeping) {
        return agent_swept(c);
    }

    return session_printf(c, "err unknown command\n");
}

// -- commanders -------------------------------------------------------------

static int commander_devices(connection_t *c) {
    server_t *server = c->server;

    for (int i = 0; i < MAX_SOCKET; i++) {
        connection_t *a = &server->connection[i];
        char test[24] = "-";

        if (a->fd == -1 || !a->control) {
            continue;
        }

        if (a->owner || a->sweeping) {
            snprintf(test, sizeof(test), "%llu", (unsigned long long)(a->owner ? a->owner->test_id : a->sweep_test));
        }

        uint64_t seconds = (now_ts - a->accepted_ts) / 1000;

        if (session_printf(c, "device %s %s %llu %s %s %s %s %s\n", a->id, connection_addr(a),
                           (unsigned long long)seconds, a->agent_version, a->os, a->arch, test, usable(a)) != OK) {
            return ERR;
        }
    }

    return session_printf(c, "ok\n");
}

// a test has held its devices for as long as it may. ended like one stopped
// from outside: the program is told, the connection closes, and
// control_closed does the rest
void control_limit(connection_t *c) {
    if (c->test_id == 0 || c->ending) {
        return;
    }

    printf("test %llu: ended, past its limit of %us\n", (unsigned long long)c->test_id, c->limit_s);

    if (session_printf(c, "stopped limit %u\n", c->limit_s) == OK) {
        session_finish(c);
    }
}

// end a test from outside, for one whose program is stuck. the test is its
// commander's connection: closing that is what ends it, and control_closed
// does the rest, as for a program that died. recorded as aborted
static int commander_stop(connection_t *c, char *args) {
    server_t *server = c->server;
    char *end;
    uint64_t test_id = strtoull(args, &end, 10);

    if (*args == '\0' || *end != '\0' || test_id == 0) {
        return session_printf(c, "err usage: stop TEST\n");
    }

    for (int i = 0; i < MAX_SOCKET; i++) {
        connection_t *t = &server->connection[i];

        if (t->fd == -1 || t->ctype != CTYPE_COMMANDER || t->test_id != test_id) {
            continue;
        }

        if (t == c) {
            return session_printf(c, "err this connection's own test: use end\n");
        }

        if (t->ending) {
            return session_printf(c, "err already ending\n");
        }

        printf("test %llu: stopped from outside\n", (unsigned long long)test_id);

        // tell the program why, if it is listening. either call may close t
        if (session_printf(t, "stopped\n") == OK) {
            session_finish(t);
        }

        return session_printf(c, "ok\n");
    }

    return session_printf(c, "err no such test\n");
}

static int commander_line(connection_t *c, char *command, char *args) {
    if (strcmp(command, "devices") == 0) {
        return commander_devices(c);
    }

    if (strcmp(command, "take") == 0) {
        return commander_take(c, args);
    }

    if (strcmp(command, "end") == 0) {
        return commander_end(c, args);
    }

    if (strcmp(command, "exec") == 0) {
        return commander_exec(c, args);
    }

    if (strcmp(command, "stop") == 0) {
        return commander_stop(c, args);
    }

    return session_printf(c, "err unknown command\n");
}

// one line from a peer, without its newline. ERR if the connection was closed
int control_line(connection_t *c, char *line) {
    char *args = strchr(line, ' ');

    if (args) {
        *args++ = '\0';
    } else {
        args = line + strlen(line);
    }

    if (c->ctype == CTYPE_AGENT) {
        return agent_line(c, line, args);
    }

    return commander_line(c, line, args);
}

// the write event's timer ran out: on an agent told to sweep, a stream the
// agent never connected for, or one that is not reading the last of its output
void control_timeout(connection_t *c) {
    if (c->finishing) {
        session_close(c, "not reading the last of what it was sent");
    } else if (c->stream) {
        stream_fail(c, "the agent on %s did not open the stream", c->device);
    } else {
        session_close(c, "no answer to sweep");
    }
}

// the connection is closing, and what it held or was held by has to know.
// this is all there is to releasing a lease: nothing is kept anywhere else.
// the closing connection itself must not be sent to
void control_closed(connection_t *c) {
    // one end of a stream takes the other with it
    if (c->peer) {
        connection_t *p = c->peer;

        c->peer = NULL;
        p->peer = NULL;
        session_finish(p);
    }

    if (c->control) {
        char why[NAME_SIZE + 16];

        // its streams may be on connections that have not failed yet
        c->control = 0;
        snprintf(why, sizeof(why), "lost %s", c->id);
        close_streams(c->server, 0, c->id, why);
    }

    if (c->ctype == CTYPE_AGENT && c->owner) {
        connection_t *t = c->owner;

        agent_unlink(c);

        if (!t->ending) {
            printf("test %llu: lost %s\n", (unsigned long long)t->test_id, c->id);
            session_printf(t, "lost %s\n", c->id);
        } else if (t->agents == NULL) {
            test_done(t);
        }

        return;
    }

    if (c->ctype == CTYPE_COMMANDER && c->test_id) {
        uint64_t test_id = c->test_id;
        connection_t *a;

        // gone without saying how it went
        if (!c->ending) {
            db_test_end(c->server, test_id, "aborted");
        }

        printf("test %llu: %s\n", (unsigned long long)test_id, c->ending ? "ended" : "aborted, the commander is gone");

        release_networks(c);
        c->test_id = 0;

        close_streams(c->server, test_id, NULL, "the test ended");

        while ((a = c->agents)) {
            agent_unlink(a);

            // unless `end` has told it already
            if (!a->sweeping) {
                agent_sweep(a, test_id);
            }
        }
    }
}
