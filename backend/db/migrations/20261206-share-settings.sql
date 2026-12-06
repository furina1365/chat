ALTER TABLE library_items
  MODIFY COLUMN share_access ENUM('public','owner') NULL DEFAULT NULL,
  ADD COLUMN expires_at BIGINT NULL DEFAULT -1,
  DROP KEY library_retention_size,
  ADD KEY library_expiry (expires_at);

UPDATE library_items SET share_access=NULL WHERE share_token IS NULL;

-- The server fills the upgrade marker using the pre-upgrade retention configuration.
ALTER TABLE library_items ALTER COLUMN expires_at DROP DEFAULT;

ALTER TABLE users
  ADD COLUMN library_share_access ENUM('public','owner') NOT NULL DEFAULT 'owner';
