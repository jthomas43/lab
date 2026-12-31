#ifndef __ALL_H__
#define __ALL_H__

#include "../noise.h"
#include "rbtree.h"
#include <stddef.h>
#include <stdint.h>
#include <sys/epoll.h>
#include <sys/socket.h>

// every connection there can be at once: agents, their streams, commanders
#define MAX_SOCKET 1024
// connections that have not shown a key yet: this many from one address, and
// this many altogether, so that strangers cannot fill the table. one site's
// agents share an address and may all reconnect at once
#define MAX_UNKNOWN_PER_ADDR 16
#define MAX_UNKNOWN (MAX_SOCKET / 4)

#define OK 0
#define ERR 1
#define AGAIN 2

#define SERVER_VERSION "0.3"
#define SCHEMA_VERSION 5

// a whole frame: length, ciphertext, tag
#define FRAME_SIZE (2 + NOISE_FRAME_MAX + NOISE_TAG_SIZE)
#define OUT_SIZE (2 * FRAME_SIZE)
// a line carries a command for a device in hex, so this caps that command at
// a little under half of it
#define LINE_SIZE 8192
#define WORD_SIZE 24
// a device, network or holder name with its terminator
#define NAME_SIZE (NOISE_ID_MAX + 1)

// devices in one test, and networks held by all tests together
#define MAX_TAKE 32
#define MAX_NETWORK 64

// from accept until the handshake is done
#define HANDSHAKE_TIMEOUT_MS 10000
// an agent's control connection with no ping. the agent pings every 20s and
// gives up on the server after 75s of silence, see agent/connect.c
#define IDLE_TIMEOUT_MS 90000
// an agent told to clean up after a test that does not say it has
#define SWEEP_TIMEOUT_MS 10000
// the agent protocols this server can use, oldest and newest: see
// LAB_PROTOCOL in ../agent/agent.h. an agent outside the range stays
// connected and listed, but no test can take it
#define PROTOCOL_MIN 1
#define PROTOCOL_MAX 2
#define PROTOCOL_TERMINAL 2 // the first with a command on a terminal
// how long a test may hold its devices unless its `take` says otherwise, and
// the most it may ask for
#define TEST_LIMIT_S 1800
#define TEST_LIMIT_MAX_S (30 * 24 * 3600)
// from `exec` until the agent has connected back for it
#define STREAM_OPEN_TIMEOUT_MS 15000
// a stream whose other end is gone, with output its peer has yet to read
#define STREAM_FLUSH_TIMEOUT_MS 10000

// style
typedef struct epoll_event epoll_event_t;
typedef struct event_s event_t;
typedef struct sockaddr sockaddr_t;
typedef struct connection_s connection_t;
typedef struct buffer_s buffer_t;
typedef struct server_s server_t;
typedef struct sqlite3 sqlite3;
typedef struct sqlite3_stmt sqlite3_stmt;

// who the peer is. a device's agent connects over TCP and proves it holds the
// device's key. a commander is `lab` on this machine, connecting to the unix
// socket: the socket file's permissions say who may
typedef enum {
    CTYPE_NONE, // a listener, or a connection still in its handshake
    CTYPE_AGENT,
    CTYPE_COMMANDER,
} connection_type_t;

typedef struct {
    char id[NAME_SIZE];
    connection_t *owner; // the test holding it, NULL for an unused entry
} network_t;

// kept apart from connection_t so that taking a connection off the free list
// does not have to clear them
struct buffer_s {
    // received bytes not yet consumed: at most one partial frame is left
    // after a pass, so one frame's worth is always enough
    uint8_t in[FRAME_SIZE];
    size_t in_len;

    // frames waiting for the socket, from out_pos to out_len
    uint8_t out[OUT_SIZE];
    size_t out_pos;
    size_t out_len;

    // the control line being assembled from decrypted bytes
    char line[LINE_SIZE];
    size_t line_len;
};

struct connection_s {
    connection_type_t ctype;
    server_t *server;
    int fd;
    connection_t *next; // free list

    event_t *read;
    event_t *write;
    buffer_t *buf;

    struct sockaddr_storage addr;
    socklen_t addr_len;

    uint64_t accepted_ts;

    unsigned listener : 1;

    // on the unix socket, or the listener for it: no handshake, and frames
    // are not encrypted
    unsigned local : 1;

    // set by the handshake
    char id[NOISE_ID_MAX + 1];
    noise_cipher_t rx;
    noise_cipher_t tx;

    // an agent's control connection: it has said hello. an agent has at most
    // one, and its other connections will be streams
    unsigned control : 1;
    char agent_version[WORD_SIZE];
    int protocol; // what its hello said, or 1: agents older than the word spoke that
    char os[WORD_SIZE];
    char arch[WORD_SIZE];

    // an agent's control connection is the lease of its device. it is free
    // when no test owns it and it is not cleaning up after one
    connection_t *owner;
    connection_t *owner_next;
    unsigned sweeping : 1; // told to kill what sweep_test started, yet to answer
    uint64_t sweep_test;

    // a commander's connection that has taken devices is a test, from the
    // take until the connection closes
    uint64_t test_id;
    connection_t *agents;
    unsigned ending : 1; // it said how the test went, and waits for the agents
    uint32_t limit_s;    // the server ends it after this long. 0: never

    // a stream is one command on a device, and two connections: the one a
    // commander asked for it on with `exec`, and the one the agent opened
    // for it with `stream`. once each is the other's peer the server only
    // carries frames between them
    unsigned stream : 1;
    unsigned blocked : 1;   // it has a frame its peer has no room for yet
    unsigned finishing : 1; // its peer is gone: closed once its output is sent
    uint64_t stream_id;
    uint64_t stream_test;
    char device[NAME_SIZE]; // on the commander's end
    connection_t *peer;
};

typedef void (*event_handler_fn)(event_t *ev);

struct event_s {
    connection_t *connection;
    unsigned write : 1;
    unsigned ready : 1;
    unsigned active : 1;
    unsigned closed : 1;
    unsigned instance : 1;
    unsigned timer_set : 1;
    unsigned timed_out : 1;

    event_handler_fn handler;

    rbtree_node_t timer;
};

struct server_s {
    int listen_fd;
    int epoll_fd;
    epoll_event_t event_list[MAX_SOCKET];
    int nevents;

    int terminate;

    connection_t connection[MAX_SOCKET];
    event_t read_event[MAX_SOCKET];
    event_t write_event[MAX_SOCKET];
    buffer_t buffer[MAX_SOCKET];

    connection_t *free_connections;
    int nfree_connections;

    // every running timer, keyed by expiry time
    rbtree_t timers;
    rbtree_node_t timer_sentinel;

    network_t network[MAX_NETWORK];
    uint64_t next_stream;

    sqlite3 *db;
    sqlite3_stmt *identity_stmt;
    sqlite3_stmt *network_stmt;
    sqlite3_stmt *test_stmt;
    sqlite3_stmt *resource_stmt;
    sqlite3_stmt *end_stmt;
};

// server.c
int server_init(server_t *server);
int server_run(server_t *server);
int event_add(event_t *ev, uint32_t events);

extern uint64_t now_ts;
void time_update(void);
void timer_start(event_t *ev, uint32_t timer_ms);
void timer_stop(event_t *ev);

// connection.c
connection_t *get_connection(server_t *server, int fd);
void connection_close(connection_t *c);
connection_t *connection_listen(server_t *server, sockaddr_t *addr, socklen_t addr_len);
const char *connection_addr(connection_t *c);

// session.c: the handshake, then frames carrying lines
void session_start(connection_t *c);
int session_close(connection_t *c, const char *why);
int session_send(connection_t *c, const void *data, size_t len);
int session_printf(connection_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
int session_finish(connection_t *c);
void session_resume(connection_t *c);

// control.c: what the lines mean
int control_line(connection_t *c, char *line);
void control_timeout(connection_t *c);
void control_limit(connection_t *c);
void control_closed(connection_t *c);

// db.c
int db_open(server_t *server, const char *path);
void db_close(server_t *server);
int db_identity(server_t *server, const char *id, uint8_t key[NOISE_KEY_SIZE]);
int db_networks(server_t *server, const char *device, char networks[][NAME_SIZE], int *count);
int db_test_start(server_t *server, const char *type, const char *holder, connection_t **agents, int nagents,
                  char networks[][NAME_SIZE], int nnetworks, uint64_t *test_id);
void db_test_end(server_t *server, uint64_t test_id, const char *status);

#endif
