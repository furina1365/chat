CREATE TABLE IF NOT EXISTS users (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,
  username VARCHAR(32) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  password_hash VARCHAR(255) CHARACTER SET ascii NOT NULL,
  email VARCHAR(254) CHARACTER SET ascii COLLATE ascii_bin NULL,
  disabled BOOLEAN NOT NULL DEFAULT FALSE,
  library_share_access ENUM('public','owner') NOT NULL DEFAULT 'owner',
  created_at BIGINT NOT NULL,
  updated_at BIGINT NOT NULL,
  UNIQUE KEY users_username (username),
  UNIQUE KEY users_email (email)
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS conversations (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,
  user_id BIGINT UNSIGNED NOT NULL,
  title VARCHAR(256) NOT NULL,
  current_message_id BIGINT UNSIGNED NULL,
  active_message_id BIGINT UNSIGNED NULL,
  generation_deadline BIGINT NULL,
  created_at BIGINT NOT NULL,
  updated_at BIGINT NOT NULL,
  KEY conversations_owner_page (user_id, updated_at DESC, id DESC),
  CONSTRAINT conversations_user FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS messages (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,
  conversation_id BIGINT UNSIGNED NOT NULL,
  parent_id BIGINT UNSIGNED NULL,
  role ENUM('user','assistant') NOT NULL,
  state ENUM('generating','completed','interrupted','failed') NOT NULL,
  content MEDIUMTEXT NOT NULL,
  reasoning MEDIUMTEXT NOT NULL,
  finish_reason VARCHAR(16) NOT NULL DEFAULT '',
  error VARCHAR(512) NOT NULL DEFAULT '',
  sequence BIGINT UNSIGNED NOT NULL DEFAULT 0,
  generation_id VARCHAR(80) CHARACTER SET ascii COLLATE ascii_bin NULL,
  model_provider TEXT NULL,
  model_name TEXT NULL,
  reasoning_effort VARCHAR(8) CHARACTER SET ascii NULL,
  reasoning_prefix_unsupported BOOLEAN NOT NULL DEFAULT FALSE,
  created_at BIGINT NOT NULL,
  updated_at BIGINT NOT NULL,
  KEY messages_conversation (conversation_id, id),
  CONSTRAINT messages_conversation FOREIGN KEY (conversation_id) REFERENCES conversations(id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS turn_requests (
  conversation_id BIGINT UNSIGNED NOT NULL,
  request_id VARCHAR(80) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  request_hash CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  user_message_id BIGINT UNSIGNED NOT NULL,
  assistant_message_id BIGINT UNSIGNED NOT NULL,
  replay_content_bytes INT UNSIGNED NULL,
  replay_reasoning_bytes INT UNSIGNED NULL,
  replay_finish_reason VARCHAR(16) NULL,
  PRIMARY KEY (conversation_id, request_id),
  CONSTRAINT requests_conversation FOREIGN KEY (conversation_id) REFERENCES conversations(id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS library_items (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,
  user_id BIGINT UNSIGNED NOT NULL,
  kind ENUM('file','text') NOT NULL,
  name VARCHAR(255) NOT NULL,
  storage_key CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  size_bytes INT UNSIGNED NOT NULL,
  created_at BIGINT NOT NULL,
  expires_at BIGINT NULL,
  request_id VARCHAR(80) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  content_hash CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  share_token CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NULL,
  share_expires_at BIGINT NULL,
  share_access ENUM('public','owner') NULL DEFAULT NULL,
  UNIQUE KEY library_owner_request (user_id, request_id),
  UNIQUE KEY library_share_token (share_token),
  UNIQUE KEY library_storage_key (storage_key),
  KEY library_owner_page (user_id, id),
  KEY library_expiry (expires_at),
  CONSTRAINT library_user FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_0900_ai_ci;

CREATE TABLE IF NOT EXISTS library_quota_guard (
  id TINYINT UNSIGNED NOT NULL PRIMARY KEY,
  storage_id CHAR(32) CHARACTER SET ascii COLLATE ascii_bin NULL
) ENGINE=InnoDB;

INSERT IGNORE INTO library_quota_guard (id) VALUES (1);
