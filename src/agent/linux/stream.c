/* The Linux side of `lab-agent stream`: see ../stream.c. */
#include "../agent.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define KEEPALIVE_MS 20000
#define STALL_MS 30000

/* A child of the agent, not a new program: it needs nothing from the file
 * the agent was started from, which may have been replaced since. */
int stream_spawn(const chan_t *control, int argc, char **argv)
{
    signal(SIGCHLD, SIG_IGN); /* nobody waits for it */
    pid_t pid = fork();
    if (pid < 0) return 0;
    if (pid > 0) return 1;
    close(control->fd);
    signal(SIGCHLD, SIG_DFL);
    _exit(stream_main(argc, argv));
}

static void close_fd(int *fd)
{
    if (*fd >= 0) close(*fd);
    *fd = -1;
}

static void run_command(char **cmd, const char *device, const char *test, const char *stream)
{
    const char *home = getenv("HOME");
    if (home && chdir(home) != 0) fprintf(stderr, "lab-agent: cannot change to %s: %s\n", home, strerror(errno));
    setenv("LAB_DEVICE", device, 1);
    setenv("LAB_TEST_ID", test, 1);
    setenv("LAB_EXEC_ID", stream, 1);
    signal(SIGPIPE, SIG_DFL);
    if (!strcmp(cmd[0], "lab-agent")) {
        int argc = 0;
        while (cmd[argc]) argc++;
        int code = agent_main(argc, cmd);
        fflush(NULL);
        _exit(code);
    }
    execvp(cmd[0], cmd);
    int err = errno;
    fprintf(stderr, "lab-agent: %s: %s\n", cmd[0], strerror(err));
    _exit(err == ENOENT ? 127 : 126);
}

/* Kill the stream's command and whatever it started. */
static void kill_stream(const char *test, const char *stream)
{
    char id[32], owner[32];
    char *args[] = {"--test", owner, "--exec", id, NULL};
    snprintf(id, sizeof id, "%.31s", stream);
    snprintf(owner, sizeof owner, "%.31s", test);
    kill_main(4, args);
}

static int set_size(int fd, const char *size)
{
    unsigned rows, cols;
    if (sscanf(size, "%ux%u", &rows, &cols) != 2 || !rows || !cols || rows > 9999 || cols > 9999) return 0;
    struct winsize w = {.ws_row = (unsigned short)rows, .ws_col = (unsigned short)cols};
    return ioctl(fd, TIOCSWINSZ, &w) == 0;
}

/* The command on a terminal of its own. What it and the terminal print is
 * one stream, sent as stdout; what arrives is typed into the terminal, so
 * the end of the commander's input means nothing here: ^D is a key. */
static int terminal_run(chan_t *ch, const char *device, const char *test, const char *stream, char **cmd,
                        const char *size, const char *term)
{
    int master = posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC);
    const char *name = master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0 ? ptsname(master) : NULL;
    int slave = name ? open(name, O_RDWR | O_NOCTTY | O_CLOEXEC) : -1;
    if (slave < 0) {
        stream_message(ch, "lab-agent: cannot open a terminal: %s\n", strerror(errno));
        stream_end(ch, 126);
        return 1;
    }
    set_size(master, size);
    signal(SIGPIPE, SIG_IGN);
    pid_t pid = fork();
    if (pid < 0) {
        stream_message(ch, "lab-agent: fork: %s\n", strerror(errno));
        stream_end(ch, 126);
        return 1;
    }
    if (pid == 0) {
        setsid(); /* the terminal's session: its ^C and hangup go to this command */
        ioctl(slave, TIOCSCTTY, 0);
        dup2(slave, 0);
        dup2(slave, 1);
        dup2(slave, 2);
        close(ch->fd);
        setenv("TERM", term, 1);
        /* An agent started in the background ignores these, and a shell
         * leaves what it found ignored that way for all it runs: ^C would
         * do nothing. */
        int keys[] = {SIGINT, SIGQUIT, SIGHUP, SIGTSTP, SIGTTIN, SIGTTOU};
        for (size_t i = 0; i < sizeof keys / sizeof *keys; i++) signal(keys[i], SIG_DFL);
        run_command(cmd, device, test, stream);
    }
    close(slave);
    net_set_nonblocking(master);

    static uint8_t input[NOISE_FRAME_MAX], data[NOISE_FRAME_MAX];
    size_t input_len = 0, input_pos = 0;
    int status = -1, idle_ms = 0, open_ = 1;

    while (status < 0) {
        /* The command ending is the end, even if something it left behind
         * still has the terminal open. */
        int st;
        if (waitpid(pid, &st, WNOHANG) == pid) status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);

        int waiting = input_pos < input_len;
        struct pollfd p[3] = {
            {.fd = waiting ? -1 : ch->fd, .events = POLLIN},
            {.fd = open_ ? master : -1, .events = POLLIN},
            {.fd = waiting && open_ ? master : -1, .events = POLLOUT},
        };
        int rc = poll(p, 3, status >= 0 ? 0 : open_ ? 1000 : 100);
        if (rc < 0 && errno != EINTR) break;
        if (rc == 0 && (idle_ms += 1000) >= KEEPALIVE_MS) {
            idle_ms = 0;
            if (stream_send(ch, STREAM_DATA, NULL, 0) != CHAN_OK) goto gone;
        }
        if (rc <= 0) continue;

        if (p[2].revents) {
            ssize_t n = write(master, input + input_pos, input_len - input_pos);
            if (n > 0) input_pos += (size_t)n;
            else if (errno != EAGAIN && errno != EINTR) input_pos = input_len;
        }
        if (p[0].revents) {
            size_t len;
            int got = chan_recv(ch, data, &len, STALL_MS);
            if (got == CHAN_CLOSED) goto gone;
            if (got == CHAN_OK && len > 1 && data[0] == STREAM_DATA) {
                memcpy(input, data + 1, len - 1);
                input_len = open_ ? len - 1 : 0;
                input_pos = 0;
            } else if (got == CHAN_OK && len > 1 && data[0] == STREAM_RESIZE) {
                data[len < sizeof data ? len : len - 1] = 0;
                set_size(master, (char *)data + 1);
            }
        }
        /* After the command has ended, this is the last of what it printed. */
        for (int more = 64; p[1].revents && more; more--) { /* not for ever: something may still be printing */
            ssize_t n = read(master, data, STREAM_DATA_MAX);
            if (n > 0) {
                idle_ms = 0;
                if (stream_send(ch, STREAM_STDOUT, data, (size_t)n) != CHAN_OK) goto gone;
                if (status < 0) break;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                if (n == 0 || errno != EAGAIN) open_ = 0; /* EIO: nothing has the terminal open */
                break;
            }
        }
    }
    close(master); /* hangs up whatever is left */
    kill_stream(test, stream);
    stream_end(ch, status < 0 ? 126 : status);
    return 0;

gone:
    close(master);
    kill_stream(test, stream);
    return 1;
}

int stream_run(chan_t *ch, const char *device, const char *test, const char *stream, char **cmd, const char *size,
               const char *term)
{
    if (size) return terminal_run(ch, device, test, stream, cmd, size, term);

    int in[2], out[2], err[2];
    if (pipe2(in, O_CLOEXEC) || pipe2(out, O_CLOEXEC) || pipe2(err, O_CLOEXEC)) {
        stream_message(ch, "lab-agent: pipe: %s\n", strerror(errno));
        stream_end(ch, 126);
        return 1;
    }
    signal(SIGPIPE, SIG_IGN); /* a command that does not read its input */
    pid_t pid = fork();
    if (pid < 0) {
        stream_message(ch, "lab-agent: fork: %s\n", strerror(errno));
        stream_end(ch, 126);
        return 1;
    }
    if (pid == 0) {
        dup2(in[0], 0);
        dup2(out[1], 1);
        dup2(err[1], 2);
        close(ch->fd);
        run_command(cmd, device, test, stream);
    }
    close(in[0]);
    close(out[1]);
    close(err[1]);
    net_set_nonblocking(in[1]);

    /* Input for the command that its pipe has no room for yet. Nothing more
     * is read from the server until it is written, so a command that is slow
     * to read slows the sender down rather than filling this process. */
    static uint8_t input[NOISE_FRAME_MAX], data[NOISE_FRAME_MAX];
    size_t input_len = 0, input_pos = 0;
    int input_ended = 0, status = -1;

    for (;;) {
        if (status < 0) {
            int st;
            if (out[0] < 0 && err[0] < 0 && waitpid(pid, &st, WNOHANG) == pid)
                status = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
        }
        if (status >= 0) break;
        if (input_pos == input_len && input_ended) close_fd(&in[1]);

        int waiting = input_pos < input_len && in[1] >= 0;
        struct pollfd p[4] = {
            {.fd = waiting ? -1 : ch->fd, .events = POLLIN},
            {.fd = out[0], .events = POLLIN},
            {.fd = err[0], .events = POLLIN},
            {.fd = waiting ? in[1] : -1, .events = POLLOUT},
        };
        /* With its output closed the command should be about to exit. */
        int rc = poll(p, 4, out[0] < 0 && err[0] < 0 ? 100 : KEEPALIVE_MS);
        if (rc < 0 && errno != EINTR) break;
        if (rc == 0 && (out[0] >= 0 || err[0] >= 0) && stream_send(ch, STREAM_DATA, NULL, 0) != CHAN_OK) goto gone;
        if (rc <= 0) continue;

        if (p[3].revents) {
            ssize_t n = write(in[1], input + input_pos, input_len - input_pos);
            if (n > 0) input_pos += (size_t)n;
            else if (errno != EAGAIN && errno != EINTR) close_fd(&in[1]); /* it will not read any more */
        }
        if (p[0].revents) {
            size_t len;
            int got = chan_recv(ch, data, &len, STALL_MS);
            if (got == CHAN_CLOSED) goto gone;
            if (got == CHAN_OK && len >= 1 && data[0] == STREAM_DATA) {
                if (len == 1) input_ended = 1;
                memcpy(input, data + 1, len - 1);
                input_len = in[1] >= 0 ? len - 1 : 0;
                input_pos = 0;
            }
        }
        for (int i = 1; i <= 2; i++) {
            if (!p[i].revents) continue;
            int *fd = i == 1 ? &out[0] : &err[0];
            ssize_t n = read(*fd, data, STREAM_DATA_MAX);
            if (n > 0) {
                if (stream_send(ch, i == 1 ? STREAM_STDOUT : STREAM_STDERR, data, (size_t)n) != CHAN_OK) goto gone;
            } else if (n == 0 || errno != EINTR) {
                close_fd(fd);
            }
        }
    }
    stream_end(ch, status < 0 ? 126 : status);
    return 0;

gone:
    /* The commander or the server went away: the command goes too, with
     * whatever it started. */
    kill_stream(test, stream);
    return 1;
}
