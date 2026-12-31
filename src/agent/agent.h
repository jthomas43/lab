#ifndef LAB_AGENT_H
#define LAB_AGENT_H

#include "../chan.h"

#include <stdarg.h>

#define LAB_AGENT_VERSION "0.9"

/* The protocol this agent speaks with the server, said in its hello. It goes
 * up only when a change would break an agent or a server that does not have
 * it: a new line the other side must understand, a changed frame. What the
 * other side can ignore (a new word in hello, a line an old agent logs and
 * skips) does not count. hello, ping and pong never change, so that a server
 * can always see an agent it cannot use, and say so. */
#ifndef LAB_PROTOCOL
#define LAB_PROTOCOL 2 /* 2: a command on a terminal, and STREAM_RESIZE */
#endif

int agent_main(int argc, char **argv); /* any command, as from the command line */
int connect_main(int argc, char **argv);
int stream_main(int argc, char **argv);
int probe_main(int argc, char **argv);
/* Kill tagged processes: --test ID, --exec ID, --device ID, all given must match. */
int kill_main(int argc, char **argv);

/* Streams: see stream.c. */
#define STREAM_DATA 0
#define STREAM_STDOUT 1
#define STREAM_STDERR 2
#define STREAM_EXIT 3
#define STREAM_RESIZE 5 /* 4 is the server's */
#define STREAM_DATA_MAX (NOISE_FRAME_MAX - 1)

/* One frame of a stream. CHAN_OK or CHAN_CLOSED. */
int stream_send(chan_t *ch, int type, const void *data, size_t len);
/* Text for the commander, as if the command had written it to stderr. */
void stream_message(chan_t *ch, const char *fmt, ...);
/* Report the command's exit status and close. */
void stream_end(chan_t *ch, int status);

/* Per platform. Start `lab-agent stream` with these arguments, without
 * waiting for it; `control` is the caller's own connection, which the new
 * process must not keep open. Returns 0 if it could not be started. */
int stream_spawn(const chan_t *control, int argc, char **argv);
/* Run cmd with its input and output on the stream, until it exits or the
 * connection closes. Returns the stream process's own exit status. */
/* `size` is ROWSxCOLS to run the command on a terminal of that size, with
 * `term` as its TERM; NULL for pipes. */
int stream_run(chan_t *ch, const char *device, const char *test, const char *stream, char **cmd, const char *size,
               const char *term);

/* Hex of "arg0 NUL arg1 NUL ... argN" -> NULL-terminated argv, or NULL if malformed. */
char **decode_argv(const char *hex);

/* What this device is, as one word each: "linux", "android" or "windows",
 * and the CPU architecture as `uname -m` spells it ("x86_64", "aarch64"). */
const char *platform_os(void);
const char *platform_arch(void);

/* Print "key":"value" (or "key":null for a missing value) on stdout. */
void json_string(const char *key, const char *value);

#endif
