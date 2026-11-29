#pragma once

#include "ai/Types.hpp"
#include "db/Redis.hpp"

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
           std::uint64_t site_limit);

    UsageSnapshot Read(std::uint64_t user_id) const;
    void Settle(std::uint64_t user_id, std::uint64_t message_id, const std::string &generation_id,
                const ai::TokenUsage &usage) const;

  private:
    std::vector<std::string> Arguments(std::uint64_t user_id, const char *operation) const;

    db::Redis &redis_;
    const std::string key_namespace_;
    const std::uint64_t personal_limit_;
    const std::uint64_t site_limit_;
  };
} // namespace quota
