-- 001.probe.sql: what a device's network looks like from outside.
--
-- Filled in by `lab net probe`. These are observations with a timestamp, for
-- choosing devices (e.g. "one behind a random-port NAT"). A test that needs an
-- address probes again instead of trusting them.
--
--   local_addr   the device's own address on this network
--   public_addr  its address as seen from the reflectors (after NAT)
--   firewall     hyperdht's view: open, consistent, random or unknown

BEGIN;

ALTER TABLE device_network ADD COLUMN local_addr TEXT;
ALTER TABLE device_network ADD COLUMN public_addr TEXT;
ALTER TABLE device_network ADD COLUMN firewall TEXT
  CHECK (firewall IN ('open', 'consistent', 'random', 'unknown'));
ALTER TABLE device_network ADD COLUMN observed_at INTEGER;

PRAGMA user_version = 2;

COMMIT;
