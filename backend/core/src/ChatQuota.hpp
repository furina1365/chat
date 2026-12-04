#pragma once

#include "quota/Usage.hpp"

#include <nlohmann/json.hpp>

namespace chat::detail
{
enum class QuotaScope { Personal, Site };

inline std::optional<QuotaScope> ExhaustedQuota(const quota::UsageSnapshot &usage)
{
  if (usage.site.confirmed_tokens >= usage.site.limit)
    return QuotaScope::Site;
  if (usage.personal.confirmed_tokens >= usage.personal.limit)
    return QuotaScope::Personal;
  return std::nullopt;
}

inline const quota::Usage &QuotaForScope(const quota::UsageSnapshot &usage, QuotaScope scope)
{
  return scope == QuotaScope::Site ? usage.site : usage.personal;
}

inline nlohmann::json TokenUsage(const quota::Usage &usage)
{
  return {{"confirmed_tokens", usage.confirmed_tokens}, {"limit", usage.limit},
          {"missing_usage", usage.missing_usage},
          {"recover_at", usage.recover_at ? nlohmann::json(*usage.recover_at) : nlohmann::json(nullptr)}};
}

inline nlohmann::json QuotaErrorBody(const char *code, const char *message, std::optional<std::int64_t> recover_at)
{
  nlohmann::json body{{"code", code}, {"error", message}};
  if (recover_at) body["recover_at"] = *recover_at;
  return body;
}
} // namespace chat::detail
