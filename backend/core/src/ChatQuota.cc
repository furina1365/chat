#include "ChatQuota.hpp"
#include "http/HttpResponse.hpp"
#include "notify/Notify.hpp"

namespace chat::detail
{
void ReplyQuotaError(const std::shared_ptr<HttpResponse> &response, bool stream, const quota::Rejection &rejection,
                     notify::Service *notifications, const char *method, const char *path)
{
  const bool site = rejection.reason == quota::Rejection::Reason::SiteLimit;
  const bool unavailable = rejection.reason == quota::Rejection::Reason::Unavailable;
  const char *code = unavailable ? "token_usage_unavailable" :
                     site ? "site_token_quota_exceeded" : "personal_token_quota_exceeded";
  if (notifications)
  {
    if (site)
    {
      notify::Event event;
      event.severity = notify::Severity::Critical;
      event.event_code = "site_token_quota_exceeded";
      event.component = "quota";
      event.location = rejection.location.Empty() ? CHAT_NOTIFY_LOC : rejection.location;
      event.summary = "Site-wide 24-hour token quota exhausted";
      event.http_method = method;
      event.http_path = path;
      event.http_status = 429;
      notifications->Report(std::move(event));
    }
    else if (unavailable)
    {
      notify::Event event;
      event.severity = notify::Severity::Critical;
      event.event_code = "redis_unavailable";
      event.component = "db";
      event.location = rejection.location.Empty() ? CHAT_NOTIFY_LOC : rejection.location;
      event.summary = "Redis unavailable while reading token quota usage";
      event.http_method = method;
      event.http_path = path;
      event.http_status = 503;
      event.db_code = rejection.db_code;
      event.sql_state = rejection.sql_state;
      notifications->Report(std::move(event));
    }
  }
  const auto body = QuotaErrorBody(code, rejection.message, rejection.recover_at);
  if (stream) response->SendEvent("error", body.dump(), true);
  else response->Reply(unavailable ? "503 Service Unavailable" : "429 Too Many Requests", body.dump());
}
} // namespace chat::detail
