#pragma once

#include "db/Types.hpp"

#include <cstdint>
#include <optional>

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

  namespace detail
  {
    Usage ParseUsage(const db::RedisReply &result, std::uint64_t limit);
  }
} // namespace quota
