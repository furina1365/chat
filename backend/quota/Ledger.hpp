#pragma once

#include "ai/Types.hpp"
#include "db/Redis.hpp"

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace notify
{
  class Service;
}

namespace quota
{
  struct Usage
  {
    std::uint64_t confirmed_tokens;
    std::uint64_t limit;
    bool missing_usage;
    std::optional<std::int64_t> recover_at;
  };

  struct UsageSnapshot
  {
    Usage personal;
    Usage site;
  };

  class Ledger
  {
  public:
    Ledger(db::Redis &redis, std::string key_namespace, std::uint64_t personal_limit,
           std::uint64_t site_limit, notify::Service *notifications = nullptr);
    ~Ledger();

    notify::Service *Notifications() const noexcept { return notifications_; }
    UsageSnapshot Read(std::uint64_t user_id, bool estimate_recovery = true) const;
    void Settle(std::uint64_t user_id, std::uint64_t message_id, const std::string &generation_id,
                const ai::TokenUsage &usage) const;

  private:
    struct Settlement
    {
      std::uint64_t user;
      std::string id;
      std::uint64_t tokens;
      bool missing;
      std::int64_t time;
    };

    std::vector<std::string> Arguments(std::uint64_t user_id, const char *operation) const;
    void Write(const Settlement &settlement) const;
    void RetryPending();

    db::Redis &redis_;
    const std::string key_namespace_;
    const std::uint64_t personal_limit_;
    const std::uint64_t site_limit_;
    notify::Service *const notifications_ = nullptr;
    mutable std::mutex mutex_;
    mutable std::condition_variable retry_ready_;
    mutable std::deque<Settlement> pending_;
    mutable std::uint64_t pending_revision_ = 0;
    bool stopping_ = false;
    std::thread retry_;
  };
} // namespace quota
