#pragma once

#include "quota/Admission.hpp"

#include <memory>
#include <nlohmann/json.hpp>

class HttpResponse;
namespace notify { class Service; }

namespace chat::detail
{
void ReplyQuotaError(const std::shared_ptr<HttpResponse> &response, bool stream, const quota::Rejection &rejection,
                     notify::Service *notifications, const char *method = "POST", const char *path = "/api/chat");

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
