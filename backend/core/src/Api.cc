#include "Api.hpp"
#include "HttpSupport.hpp"
#include "auth/Auth.hpp"

namespace chat
{
namespace detail
{
namespace
{
std::optional<std::string> FindCookie(const std::string &cookies, const std::string &name)
{
  std::optional<std::string> result;
  const auto prefix = name + "=";
  for (std::size_t start = 0; start < cookies.size();)
  {
    auto end = cookies.find(';', start);
    auto part = cookies.substr(start, end == cookies.npos ? end : end - start);
    auto first = part.find_first_not_of(' ');
    if (first != part.npos) part.erase(0, first);
    if (part.rfind(prefix, 0) == 0)
    {
      if (result) return std::string{};
      result = part.substr(prefix.size());
    }
    if (end == cookies.npos) break;
    start = end + 1;
  }
  return result;
}
}
std::string SessionToken(const HttpRequest &request, const AuthHttpConfig &config, bool allow_renewal)
{
  const auto cookies = Header(request, "cookie");
  if (const auto primary = FindCookie(cookies, config.cookie_name)) return *primary;
  return allow_renewal ? FindCookie(cookies, config.cookie_name + renewal_suffix).value_or("") : "";
}
}
HttpHandler ApiHandler(auth::Auth &auth, SubmitTask submit, const AuthHttpConfig &config,
                       Access access, AuthenticatedHandler handler, SessionRenewal renewal, RequestBody body)
{
  return [&auth, submit, config, access, handler, renewal, body](const HttpRequest &request, const auto &response) {
    if (!detail::Prepare(request, response, config, body)) return;
    if (!submit([&auth, config, access, request, response, handler, renewal] {
      detail::Safely(response, [&] {
        auth::AuthContext context;
        if (access != Access::Public)
        {
          auto token = detail::SessionToken(request, config, access == Access::Authenticated);
          context = access == Access::Administrator ? detail::Take(auth.AuthenticateAdmin(token))
              : detail::Take(auth.Authenticate(token, detail::Header(request, "user-agent")));
          if (access == Access::Administrator)
            detail::Cookie(response, config, token, config.session_idle_timeout.count());
          else
          {
            const auto expected = detail::Header(request, "x-chat-session");
            if (!expected.empty() && expected != context.session_id)
            {
              detail::ReplyError(response, "409 Conflict", "session_changed", "登录会话已变化，请刷新页面以使用当前账号。");
              return;
            }
            // 普通请求可能在切换后才响应，因此只写独立的续期 Cookie。
            if (renewal == SessionRenewal::Refresh)
              detail::Cookie(response, config, token, config.session_idle_timeout.count(), detail::renewal_suffix);
          }
        }
        if (access == Access::Public || !response->cancelToken()->load()) handler(context, request, response);
      }, config.notifications, &request);
    }))
    {
      if (config.notifications)
      {
        notify::Event event;
        event.severity = notify::Severity::Warning;
        event.event_code = "worker_queue_full";
        event.component = "http";
        event.location = CHAT_NOTIFY_LOC;
        event.summary = "Request rejected because worker queue is full";
        event.http_method = request.method;
        event.http_path = notify::StripQueryString(request.path);
        event.http_status = 503;
        config.notifications->Report(std::move(event));
      }
      detail::ReplyError(response, "503 Service Unavailable", "busy", "当前请求较多，请稍后重试。");
    }
  };
}
} // namespace chat
