#pragma once

#include "Config.hpp"
#include "storage/FileStore.hpp"
#include "db/MySql.hpp"

#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace notify { class Service; }

namespace library
{
enum class Error { NotFound, Conflict, AccountQuota, SiteQuota, ItemLimit, ShareLoginRequired, ShareAccessDenied };
enum class ShareAccess { Public, Owner };
const char *ShareAccessName(ShareAccess access);

struct Item
{
  std::uint64_t id;
  std::string kind, name;
  std::uint64_t size;
  std::int64_t created_at;
  std::optional<std::int64_t> expires_at;
  std::optional<ShareAccess> access_override;
};

struct Page
{
  std::vector<Item> items;
  std::optional<std::uint64_t> next_before;
  std::uint64_t used_bytes, quota_bytes;
  ShareAccess default_access;
};

struct Content
{
  Item item;
  std::string bytes;
};

struct ShareLink
{
  std::string token;
  std::int64_t expires_at;
  ShareAccess access;
};

struct SharedItem
{
  Content content;
  std::int64_t expires_at;
};

class Library
{
public:
  Library(db::MySql &mysql, Config config, notify::Service &notifications, const storage::FileStore &files);
  ~Library();

  Page List(std::uint64_t user, const std::string &search, std::optional<std::uint64_t> before);
  Item Create(std::uint64_t user, const std::string &kind, const std::string &name,
              const std::string &request_id, const std::string &content);
  Content Read(std::uint64_t user, std::uint64_t id);
  void Remove(std::uint64_t user, std::uint64_t id);
  void SetDefaultAccess(std::uint64_t user, ShareAccess access);
  void SetItemAccess(std::uint64_t user, std::uint64_t id, std::optional<ShareAccess> access);
  std::optional<ShareLink> ActiveShare(std::uint64_t user, std::uint64_t id);
  ShareLink Share(std::uint64_t user, std::uint64_t id, std::optional<ShareAccess> access);
  SharedItem ReadShared(const std::string &token, bool include_content, std::optional<std::uint64_t> reader = std::nullopt);
  std::chrono::seconds Retention() const { return config_.retention; }

private:
  void ScheduleCleanup(std::int64_t expires_at);
  void PurgeExpired();
  void MigrateLegacyContents();

  db::MySql &mysql_;
  const Config config_;
  notify::Service &notifications_;
  const storage::FileStore &files_;
  const std::chrono::milliseconds retention_;
  std::mutex mutex_;
  std::condition_variable ready_;
  std::optional<std::int64_t> cleanup_due_;
  bool stopping_ = false;
  std::thread maintenance_;
};
} // namespace library
