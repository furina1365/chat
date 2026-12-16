#include "Root.hpp"
#include "common/Crypto.hpp"

namespace storage
{
Root::Root(const std::filesystem::path &base, const std::string &id, bool has_library_files, bool has_attachments)
    : library(base, id, has_library_files), attachments(base / "chat-attachments", id, has_attachments)
{}

std::string Lock(db::MySql::Connection &connection)
{
  const auto guard = db::Take(connection.Query("SELECT storage_id FROM library_quota_guard WHERE id=1 FOR UPDATE"));
  if (guard.values.empty()) throw StorageError("Library storage: quota guard is missing");
  return db::Text(guard.values.front(), 0);
}

Root OpenRoot(db::MySql &mysql, const std::filesystem::path &base, std::chrono::seconds legacy_retention)
{
  auto connection = db::Take(mysql.Acquire());
  db::Take(connection.Begin());
  auto id = Lock(connection);
  const auto library = db::Take(connection.Query("SELECT storage_key FROM library_items WHERE storage_key IS NOT NULL LIMIT 1"));
  const auto attachments = db::Take(connection.Query("SELECT id FROM chat_attachments LIMIT 1"));
  const bool has_library = !library.values.empty(), has_attachments = !attachments.values.empty();
  if (id.empty())
  {
    if (has_library || has_attachments)
      throw StorageError("Library storage: database storage identifier is missing");
    id = crypto::Random(16);
    db::Take(connection.Execute("UPDATE library_quota_guard SET storage_id=? WHERE id=1", {id}));
  }
  // 同一把锁下完成旧库的一次性迁移，目录标识和旧条目过期时间一起提交。
  const auto legacy_ms = std::chrono::duration_cast<std::chrono::milliseconds>(legacy_retention).count();
  db::Take(connection.Execute("UPDATE library_items SET expires_at=IF(?=0,NULL,created_at+?) WHERE expires_at=-1",
                             {legacy_ms, legacy_ms}));
  db::Take(connection.Commit());
  try { return Root(base, id, has_library, has_attachments); }
  catch (const StorageError &error) { throw StorageError(std::string("Library storage: ") + error.what()); }
}
} // namespace storage
