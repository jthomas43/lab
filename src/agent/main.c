/* lab-agent: the one binary installed on every lab device.
 *
 *   lab-agent connect  stay connected to the lab server and do what it says
 *   lab-agent reflect  act as a reflector for other devices' probes
 *   lab-agent probe    report this device's public address and NAT behaviour
 *   lab-agent stream   run one command for the server; started by connect
 *
 * connect is what a device runs. probe is for the server: a command named
 * lab-agent that arrives on a stream is this program, whatever is on the
 * PATH. stream is the agent starting itself, and is not in the help.
 */
#include "agent.h"
#include "../net.h"
#include "../reflect.h"

#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

static int usage(FILE *out)
{
    fprintf(out,
            "usage: lab-agent <command> [args]\n"
            "\n"
            "  connect --id ID --server ADDRESS:PORT --key FILE\n"
            "      stay connected to the lab server, reconnecting forever; FILE holds\n"
            "      this device's key as printed by `lab device add ID`\n"
            "  probe [--iface IF] [--timeout MS] IP:PORT [IP:PORT...]\n"
            "      ask reflectors how this device looks from outside; prints JSON\n"
            "  reflect PORT [PORT...]\n"
            "      serve as a reflector on these UDP ports\n"
            "  version\n");
    return out == stdout ? 0 : 2;
}

int agent_main(int argc, char **argv)
{
    if (argc < 2) return usage(stderr);
    const char *cmd = argv[1];
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY); /* plain \n line endings, as on Linux */
    setvbuf(stderr, NULL, _IONBF, 0);     /* a log file gets each line as it is written */
#endif
    if ((!strcmp(cmd, "probe") || !strcmp(cmd, "reflect") || !strcmp(cmd, "connect") || !strcmp(cmd, "stream")) &&
        !net_init()) {
        fprintf(stderr, "lab-agent: cannot start networking\n");
        return 1;
    }
    if (!strcmp(cmd, "connect")) return connect_main(argc - 2, argv + 2);
    if (!strcmp(cmd, "stream")) return stream_main(argc - 2, argv + 2);
    if (!strcmp(cmd, "probe")) return probe_main(argc - 2, argv + 2);
    if (!strcmp(cmd, "reflect")) return reflect_run("lab-agent reflect", argc - 2, argv + 2);
    if (!strcmp(cmd, "version")) {
        puts(LAB_AGENT_VERSION);
        return 0;
    }
    if (!strcmp(cmd, "help") || !strcmp(cmd, "--help") || !strcmp(cmd, "-h")) return usage(stdout);
    fprintf(stderr, "lab-agent: unknown command: %s\n", cmd);
    return usage(stderr);
}

int main(int argc, char **argv)
{
    return agent_main(argc, argv);
}
