#pragma once

#include "quota/Ledger.hpp"

#include <utility>

namespace quota
{
struct LedgerTestPeer
{
  static Ledger Create(Ledger::RedisCommand command, notify::Service *notifications = nullptr,
                       std::string key_namespace = "fixture", std::uint64_t personal_limit = 100,
                       std::uint64_t site_limit = 300)
  {
    return Ledger(std::move(command), std::move(key_namespace), personal_limit, site_limit, notifications);
  }
};
} // namespace quota
