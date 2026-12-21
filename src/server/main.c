// lab-server: the one place device agents and commanders connect to. agents
// over TCP, each with its device's key; commanders (`lab`, on this machine)
// through a unix socket.

#include "all.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

server_t server;

static void on_signal(int sig) {
    (void)sig;
    // epoll_wait returns EINTR and the loop sees this
    server.terminate = 1;
}

static int usage(void) {
    fprintf(stderr, "usage: lab-server [--port N] [--bind ADDRESS] [--socket PATH] [--db PATH]\n"
                    "\n"
                    "  --port N        TCP port agents connect to (default: 8443)\n"
                    "  --bind ADDRESS  IPv4 address to listen on (default: all)\n"
                    "  --socket PATH   unix socket `lab` connects to (default: $LAB_SOCKET, or lab.sock)\n"
                    "  --db PATH       the lab database (default: $LAB_DB, or lab.db)\n");
    return 2;
}

// a socket file left by a server that was killed is in the way of bind, and
// one that a running server answers on must be left alone
static int socket_address(const char *path, struct sockaddr_un *addr) {
    memset(addr, 0, sizeof(*addr));
    addr->sun_family = AF_UNIX;

    if (strlen(path) >= sizeof(addr->sun_path)) {
        fprintf(stderr, "lab-server: socket path too long: %s\n", path);
        return ERR;
    }

    strcpy(addr->sun_path, path);

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);

    if (fd == -1) {
        perror("socket");
        return ERR;
    }

    int running = connect(fd, (sockaddr_t *)addr, sizeof(*addr)) == 0;

    close(fd);

    if (running) {
        fprintf(stderr, "lab-server: another server is already listening on %s\n", path);
        return ERR;
    }

    unlink(path);

    return OK;
}

int main(int argc, char **argv) {
    const char *db = getenv("LAB_DB");
    const char *socket_path = getenv("LAB_SOCKET");
    const char *bind_addr = "0.0.0.0";
    long port = 8443;

    for (int i = 1; i < argc; i++) {
        const char *value = i + 1 < argc ? argv[i + 1] : NULL;
        char *end = "";

        if (value == NULL) {
            return usage();
        }

        if (strcmp(argv[i], "--port") == 0) {
            port = strtol(value, &end, 10);
        } else if (strcmp(argv[i], "--bind") == 0) {
            bind_addr = value;
        } else if (strcmp(argv[i], "--socket") == 0) {
            socket_path = value;
        } else if (strcmp(argv[i], "--db") == 0) {
            db = value;
        } else {
            return usage();
        }

        if (*end || port < 1 || port > 65535) {
            return usage();
        }

        i++;
    }

    struct sockaddr_in laddr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
    };

    if (inet_pton(AF_INET, bind_addr, &laddr.sin_addr) != 1) {
        fprintf(stderr, "lab-server: bad address: %s\n", bind_addr);
        return 2;
    }

    // logs go to a file or the journal, and should not sit in a buffer
    setvbuf(stdout, NULL, _IOLBF, 0);

    // a file descriptor for every connection, and some for the listeners,
    // the database and epoll. the usual soft limit is 1024
    struct rlimit files;
    rlim_t need = MAX_SOCKET + 64;

    if (getrlimit(RLIMIT_NOFILE, &files) == 0 && files.rlim_cur < need) {
        files.rlim_cur = files.rlim_max < need ? files.rlim_max : need;

        if (setrlimit(RLIMIT_NOFILE, &files) != 0 || files.rlim_cur < need) {
            fprintf(stderr, "lab-server: only %llu file descriptors allowed, %llu wanted: raise `ulimit -n`\n",
                    (unsigned long long)files.rlim_cur, (unsigned long long)need);
        }
    }

    if (server_init(&server) != OK) {
        return 1;
    }

    if (db_open(&server, db ? db : "lab.db") != OK) {
        return 1;
    }

    if (connection_listen(&server, (sockaddr_t *)&laddr, sizeof(laddr)) == NULL) {
        return 1;
    }

    struct sockaddr_un uaddr;

    if (socket_path == NULL || socket_path[0] == '\0') {
        socket_path = "lab.sock";
    }

    if (socket_address(socket_path, &uaddr) != OK) {
        return 1;
    }

    if (connection_listen(&server, (sockaddr_t *)&uaddr, sizeof(uaddr)) == NULL) {
        return 1;
    }

    struct sigaction sa = {.sa_handler = on_signal};
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    printf("lab-server %s listening on %s:%ld and %s\n", SERVER_VERSION, bind_addr, port, socket_path);

    server_run(&server);

    unlink(socket_path);
    db_close(&server);
    printf("lab-server stopped\n");

    return 0;
}
