#include "Library.hpp"

#include "common/Crypto.hpp"
#include "db/src/Support.hpp"
#include "notify/Notify.hpp"

#include <algorithm>
#include <chrono>
#include <memory>
#include <unicode/unistr.h>
#include <unicode/usearch.h>
#include <unordered_set>
#include <utility>

namespace library
{
namespace
{
constexpr std::size_t page_size = 50;
constexpr std::uint64_t item_limit = 1000;
constexpr std::size_t cleanup_batch_size = 100;
constexpr std::int64_t reconciliation_interval_ms = 60'000;
constexpr char item_fields[] = "id,kind,name,size_bytes,created_at,expires_at,share_access";
constexpr std::size_t item_field_count = 7;
constexpr char share_fields[] = ",share_token,share_expires_at";
using Row = std::vector<std::optional<std::string>>;

ShareAccess ReadAccess(const Row &row, std::size_t index)
{
  return db::Text(row, index) == "public" ? ShareAccess::Public : ShareAccess::Owner;
}

Item ReadItem(const Row &row)
{
  return {db::Number(row, 0), db::Text(row, 1), db::Text(row, 2), db::Number(row, 3),
          static_cast<std::int64_t>(db::Number(row, 4)),
          row.at(5) ? std::optional(std::stoll(*row.at(5))) : std::nullopt,
          row.at(6) ? std::optional(ReadAccess(row, 6)) : std::nullopt};
}

Row RequireRow(db::Rows rows)
{
  if (rows.values.empty()) throw Error::NotFound;
  return std::move(rows.values.front());
}

ShareAccess DefaultAccess(db::MySql::Connection &connection, std::uint64_t user, bool lock)
{
  std::string sql = "SELECT library_share_access FROM users WHERE id=?";
  if (lock) sql += " FOR UPDATE";
  return ReadAccess(RequireRow(db::Take(connection.Query(sql, {user}))), 0);
}

bool IsExpired(const Item &item, std::int64_t now)
{
  return item.expires_at && *item.expires_at <= now;
}

std::int64_t ShareExpiry(const Item &item, std::int64_t expires_at)
{
  return std::min(expires_at, item.expires_at.value_or(expires_at));
}

std::optional<ShareLink> ReadLink(const Row &row, const Item &item, ShareAccess access, std::int64_t now)
{
  const auto &token = row.at(item_field_count);
  const auto &share_expiry = row.at(item_field_count + 1);
  if (!token || !share_expiry) return std::nullopt;
  const auto expires_at = ShareExpiry(item, std::stoll(*share_expiry));
  if (expires_at <= now) return std::nullopt;
  return ShareLink{*token, expires_at, access};
}

Row LockQuota(db::MySql::Connection &connection)
{
  auto rows = db::Take(connection.Query("SELECT storage_id FROM library_quota_guard WHERE id=1 FOR UPDATE"));
  if (rows.values.empty()) throw StorageError("Library storage: quota guard is missing");
  return std::move(rows.values.front());
}

FileStore OpenFileStore(db::MySql &mysql, const Config &config)
{
  auto connection = db::Take(mysql.Acquire());
  db::Take(connection.Begin());
  const auto guard = LockQuota(connection);
  const auto stored = db::Take(connection.Query("SELECT storage_key FROM library_items WHERE storage_key IS NOT NULL LIMIT 1"));
  const bool has_files = !stored.values.empty();
  auto storage_id = db::Text(guard, 0);
  if (storage_id.empty())
  {
    if (has_files) throw StorageError("Library storage: database storage identifier is missing");
    storage_id = crypto::Random(16);
    db::Take(connection.Execute("UPDATE library_quota_guard SET storage_id=? WHERE id=1", {storage_id}));
  }
  const auto legacy_ms = std::chrono::duration_cast<std::chrono::milliseconds>(config.legacy_retention).count();
  db::Take(connection.Execute("UPDATE library_items SET expires_at=IF(?=0,NULL,created_at+?) WHERE expires_at=-1",
                             {legacy_ms, legacy_ms}));
  db::Take(connection.Commit());
  try { return FileStore(config.storage_dir, storage_id, has_files); }
  catch (const StorageError &error) { throw StorageError(std::string("Library storage: ") + error.what()); }
}

db::WriteResult StoreContent(db::MySql::Connection &connection, const FileStore &files,
                             const std::string &key, const std::string &bytes, const char *sql,
                             const db::SqlParams &params, bool verify = false)
{
  files.Write(key, bytes);
  db::WriteResult result;
  try
  {
    if (verify && files.Read(key, bytes.size()) != bytes)
      throw StorageError("Library storage: moved file did not match its existing content");
    result = db::Take(connection.Execute(sql, params));
  }
  catch (...)
  {
    try { files.Remove(key); }
    catch (const StorageError &) {} // Reconciliation retries cleanup.
    throw;
  }
  // If commit fails with an unknown outcome, reconciliation checks whether the row owns the file.
  db::Take(connection.Commit());
  return result;
}

std::string ReadContent(const FileStore &files, const std::optional<std::string> &key, std::uint64_t size)
{
  if (!key) throw StorageError("Library storage: item has no storage key");
  auto content = files.Read(*key, size);
  if (!content) throw Error::NotFound;
  return std::move(*content);
}

using SearchCollator = std::unique_ptr<UCollator, decltype(&ucol_close)>;

SearchCollator MakeSearchCollator()
{
  UErrorCode status = U_ZERO_ERROR;
  SearchCollator collator(ucol_open("root", &status), &ucol_close);
  if (U_FAILURE(status)) throw StorageError("Library storage: could not initialize text search");
  ucol_setStrength(collator.get(), UCOL_PRIMARY);
  return collator;
}

bool MatchesText(const std::string &content, const std::string &search,
                 const icu::UnicodeString &pattern, UCollator *collator)
{
  if (content.find(search) != std::string::npos) return true;
  if (content.empty()) return false;
  const auto text = icu::UnicodeString::fromUTF8(content);
  UErrorCode status = U_ZERO_ERROR;
  std::unique_ptr<UStringSearch, decltype(&usearch_close)> finder(
      usearch_openFromCollator(pattern.getBuffer(), pattern.length(), text.getBuffer(), text.length(),
                               collator, nullptr, &status), &usearch_close);
  if (status == U_ILLEGAL_ARGUMENT_ERROR) return false;
  if (U_FAILURE(status)) throw StorageError("Library storage: could not search text");
  const auto match = usearch_first(finder.get(), &status);
  if (U_FAILURE(status)) throw StorageError("Library storage: could not search text");
  return match != USEARCH_DONE;
}

Row AccountUsage(db::MySql::Connection &connection, std::uint64_t user, std::int64_t now)
{
  auto totals = db::Take(connection.Query(
      "SELECT COALESCE(SUM(size_bytes),0),COUNT(*) FROM library_items"
      " WHERE user_id=? AND (expires_at IS NULL OR expires_at>?)", {user, now}));
  return std::move(totals.values.at(0));
}

std::uint64_t SiteUsage(db::MySql::Connection &connection)
{
  const auto totals = db::Take(connection.Query("SELECT COALESCE(SUM(size_bytes),0) FROM library_items"));
  return db::Number(totals.values.at(0), 0);
}

void DeleteExpired(db::MySql::Connection &connection, const FileStore &files, std::uint64_t id,
                   const std::optional<std::string> &key)
{
  if (key) files.Remove(*key);
  db::Take(connection.Execute("DELETE FROM library_items WHERE id=?", {id}));
}

std::size_t PurgeBatch(db::MySql::Connection &connection, const FileStore &files, std::int64_t now)
{
  const auto rows = db::Take(connection.Query(
      "SELECT id,storage_key FROM library_items WHERE expires_at<=? ORDER BY expires_at,id LIMIT " +
      std::to_string(cleanup_batch_size) + " FOR UPDATE", {now}));
  for (const auto &row : rows.values)
    DeleteExpired(connection, files, db::Number(row, 0), row.at(1));
  return rows.values.size();
}

void ReconcileFiles(db::MySql::Connection &connection, const FileStore &files)
{
  const auto keys = files.Keys();
  std::unordered_set<std::string> untracked(keys.begin(), keys.end());
  std::string after;
  while (!untracked.empty())
  {
    const auto rows = db::Take(connection.Query(
        "SELECT storage_key FROM library_items WHERE storage_key>? ORDER BY storage_key LIMIT 1000", {after}));
    for (const auto &row : rows.values) untracked.erase(db::Text(row, 0));
    if (rows.values.size() < 1000) break;
    after = db::Text(rows.values.back(), 0);
  }
  for (const auto &key : untracked) files.Remove(key);
}

bool Exceeds(std::uint64_t used, std::uint64_t additional, std::uint64_t limit)
{
  return used > limit || additional > limit - used;
}
}

const char *ShareAccessName(ShareAccess access)
{
  return access == ShareAccess::Public ? "public" : "owner";
}

Library::Library(db::MySql &mysql, Config config, notify::Service &notifications)
    : mysql_(mysql), config_(config), notifications_(notifications),
      files_(OpenFileStore(mysql, config_)), retention_(config.retention)
{
  MigrateLegacyContents();
  {
    auto connection = db::Take(mysql_.Acquire());
    db::Take(connection.Begin());
    LockQuota(connection);
    ReconcileFiles(connection, files_);
    db::Take(connection.Commit());
  }
  maintenance_ = std::thread([this] { PurgeExpired(); });
}

Library::~Library()
{
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
  }
  ready_.notify_one();
  if (maintenance_.joinable()) maintenance_.join();
}

void Library::MigrateLegacyContents()
{
  for (;;)
  {
    auto connection = db::Take(mysql_.Acquire());
    db::Take(connection.Begin());
    LockQuota(connection);
    const auto pending = db::Take(connection.Query(
        "SELECT id,size_bytes,content_hash FROM library_items WHERE storage_key IS NULL"
        " AND (expires_at IS NULL OR expires_at>?) ORDER BY id LIMIT 1 FOR UPDATE", {db::NowMs()}));
    if (pending.values.empty())
    {
      db::Take(connection.Commit());
      return;
    }
    const auto &item = pending.values.front();
    const auto id = db::Number(item, 0);
    const auto row = RequireRow(db::Take(connection.Query("SELECT content FROM library_items WHERE id=?", {id})));
    if (!row.front() || row.front()->size() != db::Number(item, 1) || crypto::Hash(*row.front()) != db::Text(item, 2))
      throw StorageError("Library storage: existing data is incomplete, migration stopped");
    const auto key = crypto::Random();
    StoreContent(connection, files_, key, *row.front(),
                 "UPDATE library_items SET storage_key=?,content=NULL WHERE id=?", {key, id}, true);
  }
}

Page Library::List(std::uint64_t user, const std::string &search, std::optional<std::uint64_t> before)
{
  const auto now = db::NowMs();
  std::string sql = std::string("SELECT ") + item_fields;
  db::SqlParams params;
  if (!search.empty())
  {
    sql += ",storage_key,LOCATE(?,name)>0 AS matches_name";
    params.emplace_back(search);
  }
  sql += " FROM library_items WHERE user_id=? AND (expires_at IS NULL OR expires_at>?)";
  params.emplace_back(user);
  params.emplace_back(now);
  if (before)
  {
    sql += " AND id<?";
    params.emplace_back(*before);
  }
  if (!search.empty())
  {
    sql += " AND (kind='text' OR LOCATE(?,name)>0)";
    params.emplace_back(search);
  }
  sql += " ORDER BY id DESC LIMIT " + std::to_string(search.empty() ? page_size + 1 : item_limit);
  db::Rows rows;
  Page page{};
  {
    auto connection = db::Take(mysql_.Acquire());
    rows = db::Take(connection.Query(sql, params));
    page.used_bytes = db::Number(AccountUsage(connection, user, now), 0);
    page.quota_bytes = config_.account_quota_mib * MiB;
    page.default_access = DefaultAccess(connection, user, false);
  }

  SearchCollator collator(nullptr, &ucol_close);
  const auto pattern = icu::UnicodeString::fromUTF8(search);
  page.items.reserve(page_size);
  for (const auto &row : rows.values)
  {
    auto item = ReadItem(row);
    if (!search.empty() && db::Number(row, item_field_count + 1) == 0)
    {
      const auto &key = row.at(item_field_count);
      if (!key) throw StorageError("Library storage: item has no storage key");
      const auto text = files_.Read(*key, item.size);
      if (!text) continue;
      if (!collator) collator = MakeSearchCollator();
      if (!MatchesText(*text, search, pattern, collator.get())) continue;
    }
    if (IsExpired(item, db::NowMs())) continue;
    if (page.items.size() == page_size)
    {
      page.next_before = page.items.back().id;
      break;
    }
    page.items.push_back(std::move(item));
  }
  return page;
}

Item Library::Create(std::uint64_t user, const std::string &kind, const std::string &name,
                     const std::string &request_id, const std::string &content)
{
  const auto digest = crypto::Hash(content);
  auto connection = db::Take(mysql_.Acquire());
  db::Take(connection.Begin());

  // 所有实例在同一行上串行执行内容配额检查与插入。删除只会释放配额。
  LockQuota(connection);
  RequireRow(db::Take(connection.Query("SELECT id FROM users WHERE id=? FOR SHARE", {user})));

  const auto now = db::NowMs();
  const auto previous = db::Take(connection.Query(std::string("SELECT ") + item_fields +
      ",content_hash,storage_key FROM library_items WHERE user_id=? AND request_id=? FOR UPDATE", {user, request_id}));
  if (!previous.values.empty())
  {
    const auto &row = previous.values.front();
    const auto item = ReadItem(row);
    if (!IsExpired(item, now))
    {
      if (item.kind != kind || item.name != name || db::Text(row, item_field_count) != digest)
        throw Error::Conflict;
      db::Take(connection.Commit());
      return item;
    }
    DeleteExpired(connection, files_, item.id, row.at(item_field_count + 1));
  }

  const auto account = AccountUsage(connection, user, now);
  if (Exceeds(db::Number(account, 0), content.size(), config_.account_quota_mib * MiB))
    throw Error::AccountQuota;
  if (db::Number(account, 1) >= item_limit) throw Error::ItemLimit;
  const auto site_limit = config_.site_quota_mib * MiB;
  if (Exceeds(SiteUsage(connection), content.size(), site_limit))
  {
    if (PurgeBatch(connection, files_, now) == 0 ||
        Exceeds(SiteUsage(connection), content.size(), site_limit))
      throw Error::SiteQuota;
  }

  const std::optional<std::int64_t> expires_at =
      retention_.count() == 0 ? std::nullopt : std::optional(now + retention_.count());
  const auto key = crypto::Random();
  const auto inserted = StoreContent(connection, files_, key, content,
      "INSERT INTO library_items (user_id,kind,name,size_bytes,created_at,expires_at,request_id,content_hash,storage_key) "
      "VALUES (?,?,?,?,?,?,?,?,?)",
      {user, kind, name, static_cast<std::uint64_t>(content.size()), now,
       expires_at ? db::SqlValue(*expires_at) : nullptr, request_id, digest, key});
  if (expires_at) ScheduleCleanup(*expires_at);
  return {inserted.insert_id, kind, name, content.size(), now, expires_at, std::nullopt};
}

Content Library::Read(std::uint64_t user, std::uint64_t id)
{
  Row row;
  {
    auto connection = db::Take(mysql_.Acquire());
    row = RequireRow(db::Take(connection.Query(std::string("SELECT ") + item_fields +
        ",storage_key FROM library_items WHERE id=? AND user_id=? AND (expires_at IS NULL OR expires_at>?)",
        {id, user, db::NowMs()})));
  }
  auto item = ReadItem(row);
  if (IsExpired(item, db::NowMs())) throw Error::NotFound;
  auto bytes = ReadContent(files_, row.at(item_field_count), item.size);
  if (IsExpired(item, db::NowMs())) throw Error::NotFound;
  return {std::move(item), std::move(bytes)};
}

void Library::Remove(std::uint64_t user, std::uint64_t id)
{
  auto connection = db::Take(mysql_.Acquire());
  const auto now = db::NowMs();
  const auto deleted = db::Take(connection.Execute(
      "UPDATE library_items SET expires_at=? WHERE id=? AND user_id=? AND (expires_at IS NULL OR expires_at>?)",
      {now, id, user, now}));
  if (deleted.affected_rows == 0) throw Error::NotFound;
  ScheduleCleanup(now);
}

void Library::SetDefaultAccess(std::uint64_t user, ShareAccess access)
{
  auto connection = db::Take(mysql_.Acquire());
  db::Take(connection.Begin());
  if (DefaultAccess(connection, user, true) != access)
  {
    db::Take(connection.Execute("UPDATE users SET library_share_access=? WHERE id=?",
                               {std::string(ShareAccessName(access)), user}));
    db::Take(connection.Execute(
        "UPDATE library_items SET share_token=NULL,share_expires_at=NULL"
        " WHERE user_id=? AND share_access IS NULL AND share_token IS NOT NULL", {user}));
  }
  db::Take(connection.Commit());
}

void Library::SetItemAccess(std::uint64_t user, std::uint64_t id, std::optional<ShareAccess> access)
{
  auto connection = db::Take(mysql_.Acquire());
  db::Take(connection.Begin());
  // Permission changes and link creation acquire the owner row before the item row.
  const auto default_access = DefaultAccess(connection, user, true);
  const auto item = ReadItem(RequireRow(db::Take(connection.Query(std::string("SELECT ") + item_fields +
      " FROM library_items WHERE id=? AND user_id=? FOR UPDATE", {id, user}))));
  if (IsExpired(item, db::NowMs())) throw Error::NotFound;
  if (item.access_override != access)
  {
    const db::SqlValue value = access ? db::SqlValue(std::string(ShareAccessName(*access))) : nullptr;
    const char *sql = item.access_override.value_or(default_access) == access.value_or(default_access)
        ? "UPDATE library_items SET share_access=? WHERE id=?"
        : "UPDATE library_items SET share_access=?,share_token=NULL,share_expires_at=NULL WHERE id=?";
    db::Take(connection.Execute(sql, {value, id}));
  }
  db::Take(connection.Commit());
}

std::optional<ShareLink> Library::ActiveShare(std::uint64_t user, std::uint64_t id)
{
  auto connection = db::Take(mysql_.Acquire());
  const auto row = RequireRow(db::Take(connection.Query(std::string("SELECT ") + item_fields + share_fields +
      ",(SELECT library_share_access FROM users WHERE id=library_items.user_id)"
      " FROM library_items WHERE id=? AND user_id=?", {id, user})));
  const auto now = db::NowMs();
  const auto item = ReadItem(row);
  if (IsExpired(item, now)) throw Error::NotFound;
  return ReadLink(row, item, item.access_override.value_or(ReadAccess(row, item_field_count + 2)), now);
}

ShareLink Library::Share(std::uint64_t user, std::uint64_t id, std::optional<ShareAccess> requested)
{
  auto connection = db::Take(mysql_.Acquire());
  db::Take(connection.Begin());
  const auto default_access = DefaultAccess(connection, user, true);
  const auto row = RequireRow(db::Take(connection.Query(std::string("SELECT ") + item_fields + share_fields +
      " FROM library_items WHERE id=? AND user_id=? FOR UPDATE", {id, user})));
  const auto now = db::NowMs();
  const auto item = ReadItem(row);
  if (IsExpired(item, now)) throw Error::NotFound;

  const auto previous_access = item.access_override.value_or(default_access);
  const auto access = requested.value_or(previous_access);
  auto link = access == previous_access ? ReadLink(row, item, access, now) : std::nullopt;
  if (!link)
  {
    link = ShareLink{crypto::Random(), ShareExpiry(item,
        now + std::chrono::duration_cast<std::chrono::milliseconds>(config_.share_ttl).count()), access};
    db::Take(connection.Execute("UPDATE library_items SET share_token=?,share_expires_at=? WHERE id=?",
                               {link->token, link->expires_at, id}));
  }
  if (requested && item.access_override != requested)
    db::Take(connection.Execute("UPDATE library_items SET share_access=? WHERE id=?",
                               {std::string(ShareAccessName(*requested)), id}));
  db::Take(connection.Commit());
  return std::move(*link);
}

SharedItem Library::ReadShared(const std::string &token, bool include_content, std::optional<std::uint64_t> reader)
{
  std::string sql = std::string("SELECT ") + item_fields + ",share_expires_at,can_read";
  if (include_content) sql += ",storage_key";
  sql += " FROM (SELECT l.id,l.kind,l.name,l.size_bytes,l.created_at,l.expires_at,l.share_access,l.share_expires_at,"
         " (COALESCE(l.share_access,u.library_share_access)='public' OR l.user_id=?) AS can_read";
  if (include_content) sql += ",l.storage_key";
  sql += " FROM library_items l JOIN users u ON u.id=l.user_id"
         " WHERE l.share_token=? AND l.share_expires_at>? AND (l.expires_at IS NULL OR l.expires_at>?)"
         " AND u.disabled=0) AS shared";
  const auto now = db::NowMs();
  Row row;
  {
    auto connection = db::Take(mysql_.Acquire());
    row = RequireRow(db::Take(connection.Query(sql, {reader.value_or(0), token, now, now})));
  }
  auto item = ReadItem(row);
  const auto expiry = ShareExpiry(item, std::stoll(*row.at(item_field_count)));
  if (expiry <= db::NowMs()) throw Error::NotFound;
  if (db::Number(row, item_field_count + 1) == 0) throw reader ? Error::ShareAccessDenied : Error::ShareLoginRequired;
  auto bytes = include_content ? ReadContent(files_, row.at(item_field_count + 2), item.size) : std::string{};
  if (expiry <= db::NowMs()) throw Error::NotFound;
  return {{std::move(item), std::move(bytes)}, expiry};
}

void Library::ScheduleCleanup(std::int64_t expires_at)
{
  std::lock_guard<std::mutex> lock(mutex_);
  if (cleanup_due_ && *cleanup_due_ <= expires_at) return;
  cleanup_due_ = expires_at;
  ready_.notify_one();
}

void Library::PurgeExpired()
{
  std::unique_lock<std::mutex> lock(mutex_);
  auto reconcile_at = db::NowMs() + reconciliation_interval_ms;
  while (!stopping_)
  {
    cleanup_due_.reset();
    lock.unlock();
    const auto now = db::NowMs();
    const bool reconcile = now >= reconcile_at;
    if (reconcile) reconcile_at = now + reconciliation_interval_ms;
    auto next = std::min(reconcile_at, now + reconciliation_interval_ms);
    try
    {
      auto connection = db::Take(mysql_.Acquire());
      db::Take(connection.Begin());
      LockQuota(connection);
      const auto count = PurgeBatch(connection, files_, db::NowMs());
      if (reconcile) ReconcileFiles(connection, files_);
      db::Take(connection.Commit());
      if (count == cleanup_batch_size)
        next = std::min(next, db::NowMs() + 1'000);
      else
      {
        const auto upcoming = db::Take(connection.Query(
            "SELECT expires_at FROM library_items WHERE expires_at IS NOT NULL ORDER BY expires_at LIMIT 1"));
        if (!upcoming.values.empty())
          next = std::min(next, static_cast<std::int64_t>(std::stoll(*upcoming.values.front().at(0))));
      }
    }
    catch (const db::Error &error)
    {
      notify::Event event;
      event.severity = notify::Severity::Warning;
      event.event_code = "library_cleanup_failed";
      event.component = "library";
      event.summary = "Could not remove expired Library items";
      event.location = error.location;
      event.db_code = db::FormatDbCode(error);
      event.sql_state = error.sql_state;
      notifications_.Report(std::move(event));
    }
    catch (...)
    {
      notify::Event event;
      event.severity = notify::Severity::Warning;
      event.event_code = "library_cleanup_failed";
      event.component = "library";
      event.summary = "Could not remove expired Library items";
      notifications_.Report(std::move(event));
    }
    lock.lock();
    if (stopping_) break;
    cleanup_due_ = std::min(cleanup_due_.value_or(next), next);
    ready_.wait_for(lock, std::chrono::milliseconds(std::max<std::int64_t>(0, *cleanup_due_ - db::NowMs())));
  }
}
} // namespace library
