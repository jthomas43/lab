/* lab-agent run: start a command tagged with the test it belongs to.
 *
 * The commander sends the command as one hex word (the arguments joined by
 * NUL bytes), so a shell between the caller and the agent has nothing to
 * expand, split or quote. The tags go into the environment, which children
 * inherit even if they daemonise; `lab-agent kill` finds them there.
 */
#include "../agent.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int usage(void)
{
    fprintf(stderr, "usage: lab-agent run [--test ID] [--exec ID] [--device ID] (HEX | -- COMMAND [ARG...])\n");
    return 2;
}

int run_main(int argc, char **argv)
{
    static const struct { const char *flag, *var; } tags[] = {
        {"--test", "LAB_TEST_ID"}, {"--exec", "LAB_EXEC_ID"}, {"--device", "LAB_DEVICE"},
    };
    int i = 0;
    while (i + 1 < argc) {
        size_t t = 0;
        while (t < 3 && strcmp(argv[i], tags[t].flag)) t++;
        if (t == 3) break;
        if (setenv(tags[t].var, argv[i + 1], 1) != 0) {
            perror("lab-agent: run: setenv");
            return 1;
        }
        i += 2;
    }

    char **cmd;
    if (i < argc && !strcmp(argv[i], "--")) {
        cmd = argv + i + 1; /* typed by hand on the device */
        if (!cmd[0]) return usage();
    } else if (i == argc - 1) {
        cmd = decode_argv(argv[i]);
        if (!cmd) {
            fprintf(stderr, "lab-agent: run: malformed command\n");
            return 2;
        }
    } else {
        return usage();
    }

    execvp(cmd[0], cmd);
    int err = errno;
    fprintf(stderr, "lab-agent: run: %s: %s\n", cmd[0], strerror(err));
    return err == ENOENT ? 127 : 126;
}
