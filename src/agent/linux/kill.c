/* Stop every process the agent started for a test, for one command of a
 * test, or for this device at all, wherever it has ended up in the process
 * tree. Every command is started with LAB_DEVICE, LAB_TEST_ID and LAB_EXEC_ID
 * in its environment, which its children inherit even if they daemonise.
 */
#include "../agent.h"

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define MAX_TAGS 2

/* True if every tag ("NAME=value") is an entry of the process's environment.
 * Processes we may not inspect (other users') and zombies do not match. */
static int tagged(pid_t pid, char tags[][96], int ntags)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%ld/environ", (long)pid);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;

    size_t cap = 1 << 16, len = 0;
    char *buf = malloc(cap + 1);
    ssize_t n;
    while (buf && (n = read(fd, buf + len, cap - len)) > 0) {
        len += (size_t)n;
        if (len == cap) {
            cap *= 2;
            char *bigger = realloc(buf, cap + 1);
            if (!bigger) free(buf);
            buf = bigger;
        }
    }
    close(fd);
    if (!buf) return 0;
    buf[len] = '\0';

    int found = 0;
    for (int t = 0; t < ntags; t++)
        for (char *p = buf; p < buf + len; p += strlen(p) + 1)
            if (!strcmp(p, tags[t])) {
                found++;
                break;
            }
    free(buf);
    return found == ntags;
}

/* Send sig (0: just count) to every tagged process but ourselves. */
static int signal_tagged(char tags[][96], int ntags, int sig)
{
    DIR *proc = opendir("/proc");
    if (!proc) return -1;
    pid_t self = getpid();
    int count = 0;
    struct dirent *e;
    while ((e = readdir(proc))) {
        if (!isdigit((unsigned char)e->d_name[0])) continue;
        pid_t pid = (pid_t)atol(e->d_name);
        if (pid == self || !tagged(pid, tags, ntags)) continue;
        count++;
        if (sig) kill(pid, sig);
    }
    closedir(proc);
    return count;
}

int kill_main(int argc, char **argv)
{
    char tags[MAX_TAGS][96];
    int ntags = 0;
    long grace_ms = 2000;

    for (int i = 0; i < argc; i++) {
        const char *var = !strcmp(argv[i], "--test") ? "LAB_TEST_ID"
                        : !strcmp(argv[i], "--exec") ? "LAB_EXEC_ID"
                        : !strcmp(argv[i], "--device") ? "LAB_DEVICE"
                        : NULL;
        if (var && i + 1 < argc && ntags < MAX_TAGS) {
            if (snprintf(tags[ntags], sizeof tags[0], "%s=%s", var, argv[++i]) >= (int)sizeof tags[0]) {
                fprintf(stderr, "lab-agent: kill: id too long\n");
                return 2;
            }
            ntags++;
        } else if (!strcmp(argv[i], "--grace") && i + 1 < argc) {
            grace_ms = atol(argv[++i]);
        } else {
            ntags = 0;
            break;
        }
    }
    if (ntags == 0) {
        fprintf(stderr, "lab-agent: kill: bad arguments\n");
        return 2;
    }

    int n = signal_tagged(tags, ntags, SIGTERM);
    if (n < 0) {
        perror("lab-agent: kill: /proc");
        return 1;
    }
    for (long waited = 0; n > 0 && waited < grace_ms; waited += 100) {
        nanosleep(&(struct timespec){0, 100 * 1000 * 1000}, NULL);
        n = signal_tagged(tags, ntags, 0);
    }
    if (n > 0) signal_tagged(tags, ntags, SIGKILL);
    return 0;
}
