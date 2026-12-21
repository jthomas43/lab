
#define _GNU_SOURCE
#include "all.h"
#include <assert.h>
#include <errno.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static int add_connection(connection_t *c) {
    epoll_event_t ee;

    ee.events = EPOLLIN | EPOLLOUT | EPOLLET | EPOLLRDHUP;
    ee.data.ptr = (void *)((uintptr_t)c | c->read->instance);

    int rc = epoll_ctl(c->server->epoll_fd, EPOLL_CTL_ADD, c->fd, &ee);

    if (rc == -1) {
        perror("epoll_ctl");
        return ERR;
    }

    c->read->active = 1;
    c->write->active = 1;

    return OK;
}

// whether a connection just accepted over TCP may stay. until its handshake
// is done it is nobody's, and costs whoever opened it nothing
static int admit(server_t *server, const struct sockaddr_storage *addr) {
    static uint64_t said_ts;
    const struct sockaddr_in *from = (const struct sockaddr_in *)addr;
    int unknown = 0;
    int same = 0;

    for (int i = 0; i < MAX_SOCKET; i++) {
        connection_t *c = &server->connection[i];

        if (c->fd == -1 || c->listener || c->local || c->ctype != CTYPE_NONE) {
            continue;
        }

        unknown++;
        same += ((struct sockaddr_in *)&c->addr)->sin_addr.s_addr == from->sin_addr.s_addr;
    }

    if (same < MAX_UNKNOWN_PER_ADDR && unknown < MAX_UNKNOWN) {
        return 1;
    }

    // someone may be doing this a thousand times a second
    if (now_ts - said_ts >= 1000) {
        char text[INET_ADDRSTRLEN] = "?";

        inet_ntop(AF_INET, &from->sin_addr, text, sizeof(text));
        printf("%s: refused: %d connections without a key from it, %d in all\n", text, same, unknown);
        said_ts = now_ts;
    }

    return 0;
}

static void accept_handler(event_t *rev) {
    connection_t *ls = rev->connection;

    for (;;) {
        struct sockaddr_storage addr;
        socklen_t len = sizeof(addr);

        int fd = accept4(ls->fd, (sockaddr_t *)&addr, &len, SOCK_NONBLOCK | SOCK_CLOEXEC);

        if (fd == -1) {
            if (errno == EINTR || errno == ECONNABORTED) {

                continue;
            }
            if (errno != EAGAIN) {
                perror("accept4");
            }
            rev->ready = 0;
            return;
        }

        if (!ls->local && !admit(ls->server, &addr)) {
            close(fd);
            continue;
        }

        connection_t *c = get_connection(ls->server, fd);

        if (c == NULL) {
            close(fd);
            printf("no connections available, dropping connection\n");
            continue;
        }

        memcpy(&c->addr, &addr, len);
        c->addr_len = len;
        c->accepted_ts = now_ts;
        c->local = ls->local;

        if (!c->local) {
            // control lines are small and should not wait for more to
            // send. keepalive finds a peer whose machine is gone, the idle
            // timeout finds one that is there but not answering
            int on = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof(on));
            setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on));

            // a stream can be silent for as long as its command is, so
            // this is what notices its device has gone: about a minute
            int idle = 30, interval = 10, count = 3;
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &interval, sizeof(interval));
            setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &count, sizeof(count));
        }

        // the handlers have to be in place before the fd can report events
        session_start(c);

        int rc = add_connection(c);

        if (rc != OK) {
            connection_close(c);
            continue;
        }
    }
}

// udx-lab: socket_bind
// the listener is a connection like any other, its read handler accepts.
// a unix socket is made for its owner alone: whoever can open it can use
// every device
connection_t *connection_listen(server_t *server, sockaddr_t *addr, socklen_t addr_len) {

    int fd = socket(addr->sa_family, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);

    if (fd == -1) {
        perror("socket");
        return NULL;
    }

    int on = 1;

    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) != 0) {
        perror("setsockopt(SO_REUSEADDR)");
        close(fd);
        return NULL;
    }

    mode_t mask = umask(0077);
    int rc = bind(fd, addr, addr_len);
    umask(mask);

    if (rc != 0) {
        perror("bind");
        close(fd);
        return NULL;
    }

    if (listen(fd, SOMAXCONN) != 0) {
        perror("listen");
        close(fd);
        return NULL;
    }

    connection_t *c = get_connection(server, fd);

    if (c == NULL) {
        close(fd);
        return NULL;
    }

    c->local = addr->sa_family == AF_UNIX;
    c->listener = 1;
    c->read->handler = accept_handler;

    // read only, the listener never writes
    if (event_add(c->read, EPOLLIN | EPOLLET) != OK) {
        connection_close(c);
        return NULL;
    }

    return c;
}

// udx-lab: get_socket
// take a connection off the free list. returns NULL when there are none left
connection_t *get_connection(server_t *server, int fd) {
    connection_t *c = server->free_connections;

    if (c == NULL) {
        return NULL;
    }

    server->free_connections = c->next;
    server->nfree_connections--;

    event_t *rev = c->read;
    event_t *wev = c->write;
    buffer_t *buf = c->buf;

    memset(c, 0, sizeof(*c));

    c->read = rev;
    c->write = wev;
    c->buf = buf;

    buf->in_len = 0;
    buf->out_pos = 0;
    buf->out_len = 0;
    buf->line_len = 0;
    c->fd = fd;
    c->server = server;

    // the events are wiped too, so their timers must be stopped by
    // now. only instance survives, flipped so events still in the epoll
    // batch for the slot's previous connection are seen as stale
    int instance = rev->instance;

    memset(rev, 0, sizeof(*rev));
    memset(wev, 0, sizeof(*wev));

    rev->instance = !instance;
    wev->instance = !instance;

    rev->connection = c;
    wev->connection = c;

    wev->write = 1;

    return c;
}

// udx-lab: socket_free
static void free_connection(connection_t *c) {
    server_t *server = c->server;

    c->next = server->free_connections;
    server->free_connections = c;
    server->nfree_connections++;
}

// udx-lab: socket_close
void connection_close(connection_t *c) {
    assert(c->fd != -1);

    // while the connection can still be read: what it held is released
    control_closed(c);

    // get_connection wipes the events, so this has to happen before the
    // connection is freed
    timer_stop(c->read);
    timer_stop(c->write);

    // the session keys and anything half-decrypted go with the connection
    explicit_bzero(&c->rx, sizeof(c->rx));
    explicit_bzero(&c->tx, sizeof(c->tx));
    explicit_bzero(c->buf, sizeof(*c->buf));

    c->read->active = 0;
    c->write->active = 0;

    // for handlers that keep going after something closed their connection
    c->read->closed = 1;
    c->write->closed = 1;

    int fd = c->fd;
    c->fd = -1;

    free_connection(c);

    // also removes the fd from the epoll set
    if (close(fd) == -1) {
        perror("close");
    }
}

// the peer's address as text, in a static buffer
const char *connection_addr(connection_t *c) {
    static char text[INET6_ADDRSTRLEN];
    sockaddr_t *addr = (sockaddr_t *)&c->addr;
    const void *ip = NULL;

    if (c->local) {
        return "local";
    }

    if (addr->sa_family == AF_INET) {
        ip = &((struct sockaddr_in *)addr)->sin_addr;
    } else if (addr->sa_family == AF_INET6) {
        ip = &((struct sockaddr_in6 *)addr)->sin6_addr;
    }

    if (ip == NULL || inet_ntop(addr->sa_family, ip, text, sizeof(text)) == NULL) {
        return "-";
    }

    return text;
}
