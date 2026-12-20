// the lab database, shared with `lab`. the server reads who may connect and
// which networks a device is on, and writes the record of each test
//
// keys are looked up at each handshake, so one added or replaced with
// `lab device add|rekey|rm` works at once and nothing has to be reloaded

#include "all.h"
#include <sqlite3.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

// unix milliseconds, as every *_at column
static sqlite3_int64 wall_ms(void) {
    struct timespec ts;

    clock_gettime(CLOCK_REALTIME, &ts);

    return (sqlite3_int64)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int failed(server_t *server, const char *what) {
    printf("%s: %s\n", what, sqlite3_errmsg(server->db));
    return ERR;
}

static int run(server_t *server, const char *sql) {
    return sqlite3_exec(server->db, sql, NULL, NULL, NULL) == SQLITE_OK ? OK : failed(server, sql);
}

int db_open(server_t *server, const char *path) {
    if (sqlite3_open_v2(path, &server->db, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
        fprintf(stderr, "%s: %s\n", path, sqlite3_errmsg(server->db));
        db_close(server);
        return ERR;
    }

    // `lab` writes to the same file. a write of ours that has to wait holds
    // up every connection, so not for long
    sqlite3_busy_timeout(server->db, 2000);

    sqlite3_stmt *stmt;
    int version = -1;

    if (sqlite3_prepare_v2(server->db, "PRAGMA user_version", -1, &stmt, NULL) == SQLITE_OK) {
        if (sqlite3_step(stmt) == SQLITE_ROW) {
            version = sqlite3_column_int(stmt, 0);
        }
        sqlite3_finalize(stmt);
    }

    if (version != SCHEMA_VERSION) {
        fprintf(stderr, "%s is at schema version %d, this server expects %d%s\n", path, version, SCHEMA_VERSION,
                version >= 0 && version < SCHEMA_VERSION ? ": run `lab migrate`" : "");
        db_close(server);
        return ERR;
    }

    struct {
        sqlite3_stmt **stmt;
        const char *sql;
    } statements[] = {
        {&server->identity_stmt, "SELECT key FROM identity WHERE id = ?"},
        {&server->network_stmt, "SELECT network_id FROM device_network WHERE device_id = ? ORDER BY 1"},
        {&server->test_stmt, "INSERT INTO test (type, holder, status, started_at) VALUES (?, ?, 'running', ?)"},
        {&server->resource_stmt, "INSERT INTO test_resource (test_id, kind, resource_id) VALUES (?, ?, ?)"},
        {&server->end_stmt, "UPDATE test SET status = ?, ended_at = ? WHERE id = ? AND status = 'running'"},
    };

    for (size_t i = 0; i < sizeof(statements) / sizeof(statements[0]); i++) {
        if (sqlite3_prepare_v2(server->db, statements[i].sql, -1, statements[i].stmt, NULL) != SQLITE_OK) {
            fprintf(stderr, "%s: %s\n", path, sqlite3_errmsg(server->db));
            db_close(server);
            return ERR;
        }
    }

    // a test is a connection, and a server that is starting has none:
    // whatever the last one left running ended when it stopped
    char sql[200];

    snprintf(sql, sizeof(sql), "UPDATE test SET status = 'aborted', ended_at = %lld WHERE status = 'running'",
             (long long)wall_ms());

    if (run(server, sql) != OK) {
        db_close(server);
        return ERR;
    }

    if (sqlite3_changes(server->db) > 0) {
        printf("aborted %d tests left running by the last server\n", sqlite3_changes(server->db));
    }

    return OK;
}

void db_close(server_t *server) {
    sqlite3_finalize(server->identity_stmt);
    sqlite3_finalize(server->network_stmt);
    sqlite3_finalize(server->test_stmt);
    sqlite3_finalize(server->resource_stmt);
    sqlite3_finalize(server->end_stmt);
    sqlite3_close(server->db);

    server->identity_stmt = NULL;
    server->network_stmt = NULL;
    server->test_stmt = NULL;
    server->resource_stmt = NULL;
    server->end_stmt = NULL;
    server->db = NULL;
}

static void reset(sqlite3_stmt *stmt) {
    sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);
}

// the key of a device. ERR if it has none
int db_identity(server_t *server, const char *id, uint8_t key[NOISE_KEY_SIZE]) {
    sqlite3_stmt *stmt = server->identity_stmt;
    int rc = ERR;

    sqlite3_bind_text(stmt, 1, id, -1, SQLITE_STATIC);

    int step = sqlite3_step(stmt);

    if (step == SQLITE_ROW) {
        const char *key_text = (const char *)sqlite3_column_text(stmt, 0);

        if (key_text && noise_parse_key(key_text, key)) {
            rc = OK;
        }
    } else if (step != SQLITE_DONE) {
        failed(server, "identity lookup");
    }

    reset(stmt);

    return rc;
}

// add the networks a device is on to a list of `*count`, leaving out those
// already in it. ERR if the list would pass MAX_NETWORK, or a network's name
// is too long to hold
int db_networks(server_t *server, const char *device, char networks[][NAME_SIZE], int *count) {
    sqlite3_stmt *stmt = server->network_stmt;
    int rc = OK;
    int step;

    sqlite3_bind_text(stmt, 1, device, -1, SQLITE_STATIC);

    while (rc == OK && (step = sqlite3_step(stmt)) == SQLITE_ROW) {
        const char *id = (const char *)sqlite3_column_text(stmt, 0);
        int known = 0;

        if (id == NULL || !noise_valid_id(id, strlen(id))) {
            rc = ERR;
            break;
        }

        for (int i = 0; i < *count; i++) {
            known |= strcmp(networks[i], id) == 0;
        }

        if (known) {
            continue;
        }

        if (*count == MAX_NETWORK) {
            rc = ERR;
            break;
        }

        strcpy(networks[(*count)++], id);
    }

    if (rc == OK && step != SQLITE_DONE) {
        rc = failed(server, "network lookup");
    }

    reset(stmt);

    return rc;
}

static int add_resource(server_t *server, sqlite3_int64 test_id, const char *kind, const char *id) {
    sqlite3_stmt *stmt = server->resource_stmt;

    sqlite3_bind_int64(stmt, 1, test_id);
    sqlite3_bind_text(stmt, 2, kind, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 3, id, -1, SQLITE_STATIC);

    int rc = sqlite3_step(stmt) == SQLITE_DONE ? OK : failed(server, "test_resource");

    reset(stmt);

    return rc;
}

// the record of a test and what it holds, all or nothing. test ids come
// from here because they name results directories and must outlive the server
int db_test_start(server_t *server, const char *type, const char *holder, connection_t **agents, int nagents,
                  char networks[][NAME_SIZE], int nnetworks, uint64_t *test_id) {
    sqlite3_stmt *stmt = server->test_stmt;

    if (run(server, "BEGIN IMMEDIATE") != OK) {
        return ERR;
    }

    sqlite3_bind_text(stmt, 1, type, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, holder, -1, SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 3, wall_ms());

    int rc = sqlite3_step(stmt) == SQLITE_DONE ? OK : failed(server, "test");
    sqlite3_int64 id = sqlite3_last_insert_rowid(server->db);

    reset(stmt);

    for (int i = 0; rc == OK && i < nagents; i++) {
        rc = add_resource(server, id, "device", agents[i]->id);
    }

    for (int i = 0; rc == OK && i < nnetworks; i++) {
        rc = add_resource(server, id, "network", networks[i]);
    }

    if (rc == OK) {
        rc = run(server, "COMMIT");
    }

    if (rc != OK) {
        run(server, "ROLLBACK");
        return ERR;
    }

    *test_id = id;

    return OK;
}

// how a test went. a failure here leaves the row saying 'running' until the
// server next starts, and is only logged: the devices are freed regardless
void db_test_end(server_t *server, uint64_t test_id, const char *status) {
    sqlite3_stmt *stmt = server->end_stmt;

    sqlite3_bind_text(stmt, 1, status, -1, SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 2, wall_ms());
    sqlite3_bind_int64(stmt, 3, test_id);

    if (sqlite3_step(stmt) != SQLITE_DONE) {
        failed(server, "test end");
    }

    reset(stmt);
}
