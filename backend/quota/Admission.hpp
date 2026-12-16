#pragma once

#include "Usage.hpp"
#include "db/Types.hpp"
#include "notify/Types.hpp"

#include <functional>

namespace quota
{
struct Rejection
{
  enum class Reason { PersonalLimit, SiteLimit, Unavailable };
  Reason reason;
  const char *message;
  std::optional<std::int64_t> recover_at = std::nullopt;
  notify::SourceLocation location{};
  std::string db_code{};
  std::string sql_state{};
};

Rejection Unavailable(const db::Error &error);
std::optional<Rejection> Check(const std::function<UsageSnapshot(bool)> &read);
} // namespace quota
