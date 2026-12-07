#pragma once

#include "Types.hpp"
#include "db/MySql.hpp"
#include "library/FileStore.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace attachments
{
class Store
{
public:
  Store(db::MySql &mysql, const std::filesystem::path &library_storage);
  ~Store();

  Item Upload(std::uint64_t user, const std::string &request, const std::string &name,
              const std::string &bytes, const std::atomic<bool> &cancel);
  std::pair<Item, std::string> Read(std::uint64_t user, std::uint64_t id) const;
  Item Extract(std::uint64_t user, std::uint64_t id, const std::atomic<bool> &cancel);
  void Discard(std::uint64_t user, std::uint64_t id);
  std::vector<Input> Load(std::uint64_t user, std::uint64_t conversation, const std::vector<Attached> &items) const;

private:
  void Sweep();
  void CleanupLoop();

  db::MySql &mysql_;
  library::FileStore files_;
  std::mutex mutex_;
  std::condition_variable wake_;
  bool stopping_ = false;
  std::thread cleanup_;
};
} // namespace attachments
