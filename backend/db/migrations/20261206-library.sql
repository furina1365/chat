CREATE TABLE IF NOT EXISTS library_items (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,
  user_id BIGINT UNSIGNED NOT NULL,
  kind ENUM('file','text') NOT NULL,
  name VARCHAR(255) NOT NULL,
  content MEDIUMBLOB NOT NULL,
  size_bytes INT UNSIGNED NOT NULL,
  created_at BIGINT NOT NULL,
  request_id VARCHAR(80) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  content_hash CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  share_token CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NULL,
  share_expires_at BIGINT NULL,
  UNIQUE KEY library_owner_request (user_id, request_id),
  UNIQUE KEY library_share_token (share_token),
  KEY library_owner_page (user_id, id),
  KEY library_retention_size (created_at, size_bytes),
  CONSTRAINT library_user FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;

CREATE TABLE IF NOT EXISTS library_quota_guard (
  id TINYINT UNSIGNED NOT NULL PRIMARY KEY
) ENGINE=InnoDB;

INSERT IGNORE INTO library_quota_guard (id) VALUES (1);
