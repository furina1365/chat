CREATE TABLE IF NOT EXISTS chat_attachments (
  id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT PRIMARY KEY,
  user_id BIGINT UNSIGNED NOT NULL,
  conversation_id BIGINT UNSIGNED NULL,
  name VARCHAR(255) NOT NULL,
  mime_type VARCHAR(32) CHARACTER SET ascii NOT NULL,
  size_bytes INT UNSIGNED NOT NULL,
  storage_key CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  created_at BIGINT NOT NULL,
  request_id VARCHAR(80) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  content_hash CHAR(64) CHARACTER SET ascii COLLATE ascii_bin NOT NULL,
  extracted_text MEDIUMTEXT NOT NULL,
  UNIQUE KEY chat_attachment_request (user_id, request_id),
  UNIQUE KEY chat_attachment_storage (storage_key),
  KEY chat_attachment_expiry (conversation_id, created_at),
  CONSTRAINT chat_attachment_user FOREIGN KEY (user_id) REFERENCES users(id) ON DELETE CASCADE,
  CONSTRAINT chat_attachment_conversation FOREIGN KEY (conversation_id) REFERENCES conversations(id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;

CREATE TABLE IF NOT EXISTS chat_message_attachments (
  message_id BIGINT UNSIGNED NOT NULL,
  attachment_id BIGINT UNSIGNED NOT NULL,
  position TINYINT UNSIGNED NOT NULL,
  mode ENUM('text','image') NOT NULL,
  PRIMARY KEY (message_id, position),
  UNIQUE KEY chat_message_attachment (attachment_id, message_id),
  CONSTRAINT chat_message_attachment_message FOREIGN KEY (message_id) REFERENCES messages(id) ON DELETE CASCADE,
  CONSTRAINT chat_message_attachment_file FOREIGN KEY (attachment_id) REFERENCES chat_attachments(id) ON DELETE CASCADE
) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4;
