-- 003.identity.sql: who may connect to the lab server.
--
-- Every connection to the server starts with a Noise NNpsk0 handshake keyed by
-- the connecting identity's own secret (docs/server-design.md). The role says
-- what the connection is once the handshake succeeds: a device's agent waiting
-- for commands, or a commander giving them.
--
--   id    for a device, its device.id; for a commander, a user name
--   key   32 random bytes as 64 hex digits. A secret: whoever reads it can
--         connect as that identity.
--
-- Managed with `lab key`. Not tied to the device table by a foreign key, so a
-- key can be made before the device is registered and outlives `device rm`
-- only until `lab key rm`.

BEGIN;

CREATE TABLE identity (
  id          TEXT PRIMARY KEY,
  role        TEXT NOT NULL CHECK (role IN ('device', 'commander')),
  key         TEXT NOT NULL CHECK (length(key) = 64 AND key NOT GLOB '*[^0-9a-f]*'),
  created_at  INTEGER NOT NULL
) STRICT;

PRAGMA user_version = 4;

COMMIT;
