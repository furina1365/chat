ALTER TABLE library_quota_guard
  ADD COLUMN storage_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NULL;

-- The server writes and verifies each file before replacing its legacy bytes.
ALTER TABLE library_items
  MODIFY COLUMN content MEDIUMBLOB NULL,
  ADD COLUMN storage_key CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NULL,
  ADD UNIQUE KEY library_storage_key (storage_key);
