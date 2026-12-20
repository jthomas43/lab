#include "all.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <time.h>

// milliseconds, CLOCK_MONOTONIC
uint64_t now_ts;

static uint64_t gettime_ms(void) {
    struct timespec ts;
    int rc = clock_gettime(CLOCK_MONOTONIC, &ts);
    assert(rc == 0);

    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// once per loop pass, when epoll returns
void time_update(void) {
    now_ts = gettime_ms();
}

// udx-lab: timer_stop
// stopping a timer that is not running has no effect
void timer_stop(event_t *ev) {
    if (ev->timer_set) {
        rbtree_delete(&ev->connection->server->timers, &ev->timer);
        ev->timer.left = NULL;
        ev->timer.right = NULL;
        ev->timer.parent = NULL;
        ev->timer_set = 0;
    }
}

// udx-lab: timer_start (nginx: ngx_add_timer)
// starting a timer that is already running restarts it. keys are the low 32
// bits of the expiry time in milliseconds and are compared as
// (int32_t)(key - now_ts), so they may wrap but a timer cannot be longer than
// 24 days
void timer_start(event_t *ev, uint32_t timer_ms) {
    uint32_t key = (uint32_t)now_ts + timer_ms;

    timer_stop(ev);

    ev->timer.key = key;
    rbtree_insert(&ev->connection->server->timers, &ev->timer);
    ev->timer_set = 1;
}

// udx-lab: event_find_timer
// milliseconds until the first timer expires, or -1 if none is running
static int find_timer(server_t *server) {
    rbtree_node_t *root = server->timers.root;
    rbtree_node_t *sentinel = server->timers.sentinel;

    if (root == sentinel) {
        return -1;
    }

    rbtree_node_t *node = rbtree_min(root, sentinel);
    int32_t timer = (int32_t)(node->key - (uint32_t)now_ts);

    return timer > 0 ? timer : 0;
}

// udx-lab: event_expire_timers
// the handler sees timed_out set, with the timer already stopped
static void expire_timers(server_t *server) {
    rbtree_node_t *sentinel = server->timers.sentinel;

    for (;;) {
        rbtree_node_t *root = server->timers.root;

        if (root == sentinel) {
            return;
        }

        rbtree_node_t *node = rbtree_min(root, sentinel);

        if ((int32_t)(node->key - (uint32_t)now_ts) > 0) {
            return;
        }

        event_t *ev = rbt_data(node, event_t, timer);

        timer_stop(ev);

        ev->timed_out = 1;
        ev->handler(ev);
    }
}

// udx-lab: event_add
// register one direction of a connection. the listener uses this for its
// read event, accepted connections register both at once with add_connection
int event_add(event_t *ev, uint32_t events) {
    connection_t *c = ev->connection;
    event_t *other = ev->write ? c->read : c->write;
    int op = EPOLL_CTL_ADD;

    // the fd is already registered for the other direction, keep it
    if (other->active) {
        op = EPOLL_CTL_MOD;
        events |= ev->write ? EPOLLIN : EPOLLOUT;
    }

    epoll_event_t ee;
    ee.events = events;
    ee.data.ptr = (void *)((uintptr_t)c | ev->instance);

    if (epoll_ctl(c->server->epoll_fd, op, c->fd, &ee) == -1) {
        printf("epoll_ctl(%d, %d): %s\n", op, c->fd, strerror(errno));
        return ERR;
    }

    ev->active = 1;

    return OK;
}

// udx-lab: loop_init
int server_init(server_t *server) {

    memset(server, 0, sizeof(*server));

    time_update();

    int rc = epoll_create1(EPOLL_CLOEXEC);

    if (rc < 0) {
        fprintf(stderr, "error creating epoll fd\n");
        return ERR;
    }
    server->epoll_fd = rc;
    server->nevents = MAX_SOCKET;

    // allocate connections, read_events and write_events. we do this statically

    connection_t *c = server->connection;
    connection_t *next = NULL;

    for (int i = 0; i < MAX_SOCKET; i++) {
        c[i].next = next;
        c[i].read = &server->read_event[i];
        c[i].write = &server->write_event[i];
        c[i].buf = &server->buffer[i];
        c[i].fd = -1;

        next = &c[i];
    }

    server->free_connections = next;
    server->nfree_connections = MAX_SOCKET;

    rbtree_init(&server->timers, &server->timer_sentinel, rbtree_insert_wrapping_value);

    return OK;
}

// udx-lab: event_process_events_and_timers, with process_events and
// event_expire_timers folded in
static void process_events_and_timers(server_t *server) {

    // wait until the first timer, or forever if there is none
    int timeout = find_timer(server);

    int nevents = epoll_wait(server->epoll_fd, server->event_list, server->nevents, timeout);
    int err = (nevents == -1) ? errno : 0;

    time_update();

    if (err) {
        nevents = 0;

        // anything but EINTR would fail the same way on every pass
        if (err != EINTR) {
            printf("epoll_wait: %s\n", strerror(err));
            server->terminate = 1;
            return;
        }
    }

    for (int i = 0; i < nevents; i++) {
        connection_t *c = server->event_list[i].data.ptr;
        // the last bit of the pointer is the instance the events had when
        // the connection was registered
        int instance = (uintptr_t)c & 1;
        c = (connection_t *)((uintptr_t)c & (uintptr_t)~1);

        event_t *rev = c->read;
        event_t *wev = c->write;

        // closed by an earlier event of this batch: the other end of a
        // stream closing, for one
        if (c->fd == -1 || rev->instance != instance) {
            continue;
        }

        uint32_t revents = server->event_list[i].events;

        // let the handlers find the error or eof from read() or write()
        if (revents & (EPOLLERR | EPOLLHUP)) {
            revents |= EPOLLIN | EPOLLOUT;
        }

        if ((revents & EPOLLIN) && rev->active) {
            rev->ready = 1;
            rev->handler(rev);
        }

        if ((revents & EPOLLOUT) && wev->active) {
            // the read handler may have closed the connection
            if (c->fd == -1 || wev->instance != instance) {
                continue;
            }
            wev->ready = 1;
            wev->handler(wev);
        }
    }

    expire_timers(server);
}

int server_run(server_t *server) {
    for (;;) {
        process_events_and_timers(server);

        if (server->terminate) {
            break;
        }
    }
    return OK;
}
