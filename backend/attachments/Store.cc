#include "Store.hpp"
#include "Catalog.hpp"
#include "Extract.hpp"
#include "common/Crypto.hpp"
#include "db/src/Support.hpp"

#include <chrono>
#include <unordered_set>
#include <utility>

namespace attachments
{
namespace
{
constexpr std::uint64_t mib = 1024 * 1024;
constexpr std::uint64_t account_bytes = 64 * mib;
constexpr std::uint64_t site_bytes = 1024 * mib;
constexpr std::uint64_t account_items = 256;
constexpr std::uint64_t site_items = 10'000;

std::string LockStorage(db::MySql::Connection &connection)
{
  const auto guard = db::Take(connection.Query("SELECT storage_id FROM library_quota_guard WHERE id=1 FOR UPDATE"));
  return db::Text(guard.values.at(0), 0);
}

library::FileStore OpenFiles(db::MySql &mysql, const std::filesystem::path &storage_base)
{
  auto connection = db::Take(mysql.Acquire());
  db::Take(connection.Begin());
  const auto id = LockStorage(connection);
  const auto rows = db::Take(connection.Query("SELECT id FROM chat_attachments LIMIT 1"));
  db::Take(connection.Commit());
  return library::FileStore(storage_base / "chat-attachments", id, !rows.values.empty());
}

[[noreturn]] void NotFound()
{ throw Error{ErrorCode::NotFound, "附件不存在或已过期。"}; }

Stored GetOwned(db::MySql::Connection &connection, std::uint64_t user, std::uint64_t id, bool lock = false)
{
  auto value = FindOwned(connection, user, id, lock);
  if (!value) NotFound();
  return std::move(*value);
}

std::string ReadBytes(const library::FileStore &files, const Stored &stored)
{
  auto bytes = files.Read(stored.key, stored.item.size);
  if (!bytes) NotFound();
  return std::move(*bytes);
}

std::optional<Item> ExistingUpload(db::MySql::Connection &connection, std::uint64_t user,
                                   const std::string &request, const std::string &name, const std::string &hash,
                                   bool lock = false)
{
  std::string sql = "SELECT id,name,mime_type,size_bytes,OCTET_LENGTH(extracted_text),content_hash"
      " FROM chat_attachments WHERE user_id=? AND request_id=? AND (conversation_id IS NOT NULL OR created_at>?)";
  if (lock) sql += " FOR UPDATE";
  const auto rows = db::Take(connection.Query(sql, {user, request, db::NowMs() - DraftLifetimeMs}));
  if (rows.values.empty()) return std::nullopt;
  const auto &row = rows.values.front();
  if (db::Text(row, 1) != name || db::Text(row, 5) != hash)
    throw Error{ErrorCode::Conflict, "同一上传标识只能用于同一个附件。"};
  return Item{db::Number(row, 0), name, db::Text(row, 2), db::Number(row, 3), db::Number(row, 4) != 0};
}

void CheckQuota(db::MySql::Connection &connection, std::uint64_t user, std::size_t bytes)
{
  const auto owner = db::Take(connection.Query("SELECT id FROM users WHERE id=? FOR SHARE", {user}));
  if (owner.values.empty()) NotFound();
  const auto account_usage = db::Take(connection.Query(
      "SELECT COALESCE(SUM(size_bytes),0),COUNT(*) FROM chat_attachments WHERE user_id=?", {user}));
  if (db::Number(account_usage.values.at(0), 0) + bytes > account_bytes ||
      db::Number(account_usage.values.at(0), 1) >= account_items)
    throw Error{ErrorCode::Quota, "个人聊天附件容量已满，请删除不需要的附件或对话。"};
  const auto site_usage = db::Take(connection.Query("SELECT COALESCE(SUM(size_bytes),0),COUNT(*) FROM chat_attachments"));
  if (db::Number(site_usage.values.at(0), 0) + bytes > site_bytes ||
      db::Number(site_usage.values.at(0), 1) >= site_items)
    throw Error{ErrorCode::Quota, "全站聊天附件容量已满，请稍后重试。"};
}
} // namespace

Store::Store(db::MySql &mysql, const std::filesystem::path &library_storage)
    : mysql_(mysql), files_(OpenFiles(mysql, library_storage))
{
  Sweep();
  cleanup_ = std::thread([this] { CleanupLoop(); });
}

Store::~Store()
{
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
  }
  wake_.notify_one();
  cleanup_.join();
}

Item Store::Upload(std::uint64_t user, const std::string &request, const std::string &name,
                   const std::string &bytes, const std::atomic<bool> &cancel)
{
  const auto digest = crypto::Hash(bytes);
  {
    auto connection = db::Take(mysql_.Acquire());
    if (auto item = ExistingUpload(connection, user, request, name, digest)) return std::move(*item);
  }
  auto prepared = Prepare(name, bytes, cancel);
  if (cancel.load()) throw Error{ErrorCode::Unavailable, "附件上传已取消。"};
  auto connection = db::Take(mysql_.Acquire());
  db::Take(connection.Begin());
  LockStorage(connection);
  if (auto item = ExistingUpload(connection, user, request, name, digest, true))
  {
    db::Take(connection.Commit());
    return std::move(*item);
  }
  const auto now = db::NowMs();
  db::Take(connection.Execute(
      "DELETE FROM chat_attachments WHERE user_id=? AND request_id=? AND conversation_id IS NULL AND created_at<=?",
      {user, request, now - DraftLifetimeMs}));
  CheckQuota(connection, user, bytes.size());
  const auto key = crypto::Random();
  files_.Write(key, bytes);
  db::WriteResult inserted;
  try
  {
    inserted = db::Take(connection.Execute(
        "INSERT INTO chat_attachments (user_id,name,mime_type,size_bytes,storage_key,created_at,request_id,"
        "content_hash,extracted_text) VALUES (?,?,?,?,?,?,?,?,?)",
        {user, name, prepared.mime_type, static_cast<std::uint64_t>(bytes.size()), key, now, request, digest, prepared.text}));
  }
  catch (...)
  {
    try { files_.Remove(key); }
    catch (const library::StorageError &) {}
    throw;
  }
  // Commit can have an unknown outcome. Cleanup checks for a referencing row before removing the file.
  db::Take(connection.Commit());
  return {inserted.insert_id, name, std::move(prepared.mime_type), bytes.size(), !prepared.text.empty()};
}

std::pair<Item, std::string> Store::Read(std::uint64_t user, std::uint64_t id) const
{
  auto connection = db::Take(mysql_.Acquire());
  auto stored = GetOwned(connection, user, id);
  auto bytes = ReadBytes(files_, stored);
  return {std::move(stored.item), std::move(bytes)};
}

Item Store::Extract(std::uint64_t user, std::uint64_t id, const std::atomic<bool> &cancel)
{
  auto [item, bytes] = Read(user, id);
  if (item.text_available) return item;
  auto text = Recognize(item.mime_type, bytes, cancel);
  auto connection = db::Take(mysql_.Acquire());
  db::Take(connection.Begin());
  auto current = GetOwned(connection, user, id, true);
  if (!current.item.text_available)
    db::Take(connection.Execute("UPDATE chat_attachments SET extracted_text=? WHERE id=?", {text, id}));
  db::Take(connection.Commit());
  item.text_available = true;
  return item;
}

void Store::Discard(std::uint64_t user, std::uint64_t id)
{
  auto connection = db::Take(mysql_.Acquire());
  db::Take(connection.Begin());
  const auto stored = GetOwned(connection, user, id, true);
  if (stored.conversation)
    throw Error{ErrorCode::Conflict, "已发送的附件由所属对话保留。"};
  db::Take(connection.Execute("DELETE FROM chat_attachments WHERE id=?", {id}));
  db::Take(connection.Commit());
  try { files_.Remove(stored.key); }
  catch (const library::StorageError &) {}
}

std::vector<Input> Store::Load(std::uint64_t user, std::uint64_t conversation, const std::vector<Attached> &items) const
{
  std::vector<Input> inputs;
  if (items.empty()) return inputs;
  auto connection = db::Take(mysql_.Acquire());
  for (const auto &item : items)
  {
    const auto stored = GetOwned(connection, user, item.item.id);
    if (stored.conversation != conversation) NotFound();
    if (item.mode == Mode::Image)
      inputs.push_back({item, ReadBytes(files_, stored)});
    else
    {
      const auto rows = db::Take(connection.Query("SELECT extracted_text FROM chat_attachments WHERE id=? AND user_id=?",
                                                  {item.item.id, user}));
      if (rows.values.empty()) NotFound();
      auto content = db::Text(rows.values.front(), 0);
      if (content.empty()) throw Error{ErrorCode::NoText, "附件尚无可发送的正文。"};
      inputs.push_back({item, std::move(content)});
    }
  }
  return inputs;
}

void Store::Sweep()
{
  auto connection = db::Take(mysql_.Acquire());
  db::Take(connection.Begin());
  db::Take(connection.Execute("DELETE FROM chat_attachments WHERE conversation_id IS NULL AND created_at<=? LIMIT 500",
                              {db::NowMs() - DraftLifetimeMs}));
  db::Take(connection.Commit());

  db::Take(connection.Begin());
  LockStorage(connection);
  const auto keys = files_.Keys();
  std::unordered_set<std::string> untracked(keys.begin(), keys.end());
  if (!untracked.empty())
  {
    const auto rows = db::Take(connection.Query("SELECT storage_key FROM chat_attachments"));
    for (const auto &row : rows.values) untracked.erase(db::Text(row, 0));
    for (const auto &key : untracked) files_.Remove(key);
  }
  db::Take(connection.Commit());
}

void Store::CleanupLoop()
{
  std::unique_lock lock(mutex_);
  while (!wake_.wait_for(lock, std::chrono::minutes(1), [this] { return stopping_; }))
  {
    lock.unlock();
    try { Sweep(); }
    catch (...) {} // The next pass retries incomplete cleanup.
    lock.lock();
  }
}
} // namespace attachments
