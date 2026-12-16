#include "db/Schema.hpp"
#include "db/MySql.hpp"
#include "db/Support.hpp"

namespace db
{
void ValidateSchema(MySql &mysql)
{
  {
    auto connection = db::Take(mysql.Acquire());
    for (const auto *table : {"users", "conversations", "messages", "turn_requests"})
      if (std::holds_alternative<db::Error>(connection.Query(std::string("SELECT 1 FROM ") + table + " LIMIT 0")))
        throw std::runtime_error("Database schema is not ready; import backend/db/schema.sql first");
  }
  {
    auto connection = db::Take(mysql.Acquire());
    if (std::holds_alternative<db::Error>(connection.Query("SELECT disabled FROM users LIMIT 0")))
      throw std::runtime_error("Import backend/db/migrations/20261114-admin.sql before starting");
    if (std::holds_alternative<db::Error>(connection.Query(
            "SELECT generation_id,model_provider,model_name,reasoning_effort,reasoning_prefix_unsupported FROM messages LIMIT 0")) ||
        std::holds_alternative<db::Error>(connection.Query(
            "SELECT replay_content_bytes,replay_reasoning_bytes,replay_finish_reason FROM turn_requests LIMIT 0")))
      throw std::runtime_error("Import backend/db/migrations/20261128-continue-reply.sql before starting");
    const auto guard = connection.Query("SELECT id FROM library_quota_guard WHERE id=1");
    if (std::holds_alternative<db::Error>(connection.Query("SELECT id FROM library_items LIMIT 0")) ||
        !std::holds_alternative<db::Rows>(guard) || std::get<db::Rows>(guard).values.empty())
      throw std::runtime_error("Import backend/db/migrations/20261206-library.sql before starting");
    if (std::holds_alternative<db::Error>(connection.Query("SELECT share_access FROM library_items LIMIT 0")))
      throw std::runtime_error("Import backend/db/migrations/20261206-share-permissions.sql before starting");
    if (std::holds_alternative<db::Error>(connection.Query("SELECT expires_at FROM library_items LIMIT 0")) ||
        std::holds_alternative<db::Error>(connection.Query("SELECT library_share_access FROM users LIMIT 0")))
      throw std::runtime_error("Import backend/db/migrations/20261206-share-settings.sql before starting");
    if (std::holds_alternative<db::Error>(connection.Query("SELECT storage_key FROM library_items LIMIT 0")) ||
        std::holds_alternative<db::Error>(connection.Query("SELECT storage_id FROM library_quota_guard LIMIT 0")))
      throw std::runtime_error("Import backend/db/migrations/20261206-storage.sql before starting");
    for (const auto *table : {"chat_attachments", "chat_message_attachments"})
      if (std::holds_alternative<db::Error>(connection.Query(std::string("SELECT 1 FROM ") + table + " LIMIT 0")))
        throw std::runtime_error("Import backend/db/migrations/20261206-chat-attachments.sql before starting");
  }
}
} // namespace db
