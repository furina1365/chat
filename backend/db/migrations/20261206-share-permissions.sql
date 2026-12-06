ALTER TABLE library_items
  ADD COLUMN share_access ENUM('public','owner') NOT NULL DEFAULT 'public';
