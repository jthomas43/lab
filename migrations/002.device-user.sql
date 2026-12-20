-- 002.device-user.sql: the login name on each device.
--
-- `lab` reaches a device with ssh through its tunnel socket. NULL means the
-- same user name as whoever runs `lab` on the commander.

BEGIN;

ALTER TABLE device ADD COLUMN user TEXT;

PRAGMA user_version = 3;

COMMIT;
