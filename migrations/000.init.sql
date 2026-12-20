-- 000.init.sql: initial lab schema.
--
-- Conventions:
--   * Timestamps (*_at) are INTEGER unix milliseconds, UTC.
--   * device.id and network.id are human-chosen slugs ("pixel7-lon").
--   * Every connection must run `PRAGMA foreign_keys = ON` (it is per-connection).
--   * PRAGMA user_version = number of migrations applied.

PRAGMA journal_mode = WAL;
PRAGMA foreign_keys = ON;

BEGIN;

-- Inventory ------------------------------------------------------------------

CREATE TABLE network (
  id        TEXT PRIMARY KEY,
  name      TEXT NOT NULL,
  kind      TEXT NOT NULL CHECK (kind IN ('fibre', 'cable', 'dsl', 'cellular', 'datacenter', 'other')),
  isp       TEXT,
  location  TEXT,
  notes     TEXT
) STRICT;

CREATE TABLE device (
  id            TEXT PRIMARY KEY,
  kind          TEXT NOT NULL CHECK (kind IN ('vps', 'desktop', 'laptop', 'phone', 'other')),
  os            TEXT,
  arch          TEXT,
  location      TEXT,
  last_seen_at  INTEGER,
  notes         TEXT
) STRICT;

-- Which uplinks a device can use (a phone has wifi and cellular).
CREATE TABLE device_network (
  device_id   TEXT NOT NULL REFERENCES device (id) ON DELETE CASCADE,
  network_id  TEXT NOT NULL REFERENCES network (id) ON DELETE CASCADE,
  iface       TEXT,
  PRIMARY KEY (device_id, network_id)
) STRICT;

CREATE TABLE grp (
  id    INTEGER PRIMARY KEY,
  name  TEXT NOT NULL UNIQUE
) STRICT;

CREATE TABLE device_group (
  device_id  TEXT NOT NULL REFERENCES device (id) ON DELETE CASCADE,
  group_id   INTEGER NOT NULL REFERENCES grp (id) ON DELETE CASCADE,
  PRIMARY KEY (device_id, group_id)
) STRICT;

-- Tests ----------------------------------------------------------------------

-- A test is one checkout of devices: starting it acquires a lease, ending it
-- releases the lease. What happens during the test (versions, roles, results)
-- is the test script's business and lives as files under `dir`, not in this
-- database.
CREATE TABLE test (
  id          INTEGER PRIMARY KEY,
  type        TEXT NOT NULL,           -- free text: "throughput", "adhoc", ...
  holder      TEXT NOT NULL,           -- who ran it (human or agent)
  status      TEXT NOT NULL CHECK (status IN ('running', 'done', 'failed', 'aborted')),
  dir         TEXT,                    -- test directory on the server
  meta        TEXT NOT NULL DEFAULT '{}' CHECK (json_valid(meta)),
  started_at  INTEGER NOT NULL,
  ended_at    INTEGER
) STRICT;

-- Permanent record of what a test had leased. Lease rows are deleted on
-- release, so this is the history of who used which device/network and when.
CREATE TABLE test_resource (
  test_id      INTEGER NOT NULL REFERENCES test (id) ON DELETE CASCADE,
  kind         TEXT NOT NULL CHECK (kind IN ('device', 'network')),
  resource_id  TEXT NOT NULL,
  PRIMARY KEY (test_id, kind, resource_id)
) STRICT;

CREATE INDEX test_resource_resource ON test_resource (kind, resource_id);

-- Leases ---------------------------------------------------------------------

-- A lease exists only while held: releasing or expiring deletes the row.
CREATE TABLE lease (
  id           INTEGER PRIMARY KEY,
  token        TEXT NOT NULL UNIQUE,
  holder       TEXT NOT NULL,
  test_id      INTEGER NOT NULL UNIQUE REFERENCES test (id) ON DELETE CASCADE,
  acquired_at  INTEGER NOT NULL,
  expires_at   INTEGER NOT NULL
) STRICT;

-- The primary key is what makes a lease exclusive: a device or network can
-- appear in at most one lease at a time.
CREATE TABLE lease_resource (
  lease_id     INTEGER NOT NULL REFERENCES lease (id) ON DELETE CASCADE,
  kind         TEXT NOT NULL CHECK (kind IN ('device', 'network')),
  resource_id  TEXT NOT NULL,
  PRIMARY KEY (kind, resource_id)
) STRICT;

CREATE INDEX lease_resource_lease ON lease_resource (lease_id);

PRAGMA user_version = 1;

COMMIT;
