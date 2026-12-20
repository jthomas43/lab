-- 004.no-ssh.sql: what only the ssh tunnels needed.
--
-- Devices are reached through the lab server now (docs/server-design.md).
--
--   * A lease is a connection to the server, held in its memory: a test holds
--     its devices for as long as `lab test start` stays connected. The lease
--     tables, their tokens and their expiry times go. test_resource stays, as
--     the record of what each test used.
--   * Nothing logs in to a device any more, so device.user goes.
--   * `lab` reaches the server through a unix socket on the server's own
--     machine and needs no key, so every identity is a device and
--     identity.role goes, with any commander keys.
--
-- A test still marked 'running' was holding a lease that no longer exists.

BEGIN;

UPDATE test SET status = 'aborted', ended_at = CAST(strftime('%s', 'now') AS INTEGER) * 1000
WHERE status = 'running';

DROP TABLE lease_resource;
DROP TABLE lease;

ALTER TABLE device DROP COLUMN user;

DELETE FROM identity WHERE role = 'commander';
ALTER TABLE identity DROP COLUMN role;

PRAGMA user_version = 5;

COMMIT;
