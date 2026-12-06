#include "AuthRoutes.hpp"
#include "HttpSupport.hpp"
#include "auth/Auth.hpp"
#include "http/HttpRouter.hpp"

namespace chat
{
namespace
{
auth::SessionReplacement Replacement(const detail::Json &body, const HttpRequest &request, const AuthHttpConfig &config)
{
  return {detail::SessionToken(request, config), body.value("recover_session", false)};
}
}

void RegisterAuthRoutes(HttpRouter &router, auth::Auth &auth, SubmitTask submit, SubmitTask submit_turnstile,
                        const AuthHttpConfig &config, const auth::Config &auth_config)
{
  auto route = [&](const char *method, const char *path, Access access, AuthenticatedHandler handler,
                   SessionRenewal renewal = SessionRenewal::Refresh) {
    router.Add(method, path, ApiHandler(auth, submit, config, access, std::move(handler), renewal));
  };
  const auto public_config = detail::Json{{"registration_enabled", auth_config.registration_enabled},
      {"turnstile", {{"enabled", auth_config.turnstile.enabled}, {"site_key", auth_config.turnstile.site_key}}}}.dump();
  route("GET", "/api/auth/config", Access::Public, [public_config](const auto &, const auto &, const auto &response) {
    response->Reply("200 OK", public_config);
  });
  const auto &submit_verification = auth_config.turnstile.enabled ? submit_turnstile : submit;
  const auto &submit_registration = auth_config.registration_enabled ? submit_verification : submit;
  router.Add("POST", "/api/auth/register", ApiHandler(auth, submit_registration, config, Access::Public, [&auth, config](const auto &, const HttpRequest &request, const auto &response) {
    auto body = detail::Body(request, {"username", "password", "email", "turnstile_token", "recover_session"});
    std::optional<std::string> email;
    if (body.contains("email") && !body["email"].is_null()) email = detail::String(body, "email");
    auto result = detail::Take(auth.Register(detail::String(body, "username"), detail::String(body, "password"), email,
        detail::TurnstileToken(body), detail::Header(request, "user-agent"), Replacement(body, request, config)));
    const auto delivery = result.email_delivery == auth::EmailDelivery::Sent ? "sent" :
        result.email_delivery == auth::EmailDelivery::Failed ? "failed" : "not_requested";
    detail::Json payload{{"user", detail::User(result.user)}, {"email_delivery", delivery}};
    if (const auto *failure = std::get_if<auth::Error>(&result.session))
    {
      if (failure->code == auth::ErrorCode::SessionChanged)
      {
        payload["code"] = "session_changed";
        payload["error"] = "账号已创建，浏览器的登录会话已变化。";
        response->Reply("409 Conflict", payload.dump());
      }
      else
      {
        detail::ReportAuthError(config.notifications, &request, *failure, 503);
        const auto unknown = failure->code == auth::ErrorCode::OutcomeUnknown;
        payload["code"] = unknown ? "registration_session_outcome_unknown" : "registration_session_failed";
        payload["error"] = unknown ? "账号已创建，自动登录结果尚未确认。" : "账号已创建，自动登录失败，请登录。";
        response->Reply("503 Service Unavailable", payload.dump());
      }
      return;
    }
    const auto &session = std::get<auth::SessionTicket>(result.session);
    payload["session_id"] = session.context.session_id;
    detail::OrdinarySessionCookie(response, config, session.token);
    response->Reply("201 Created", payload.dump());
  }));
  route("GET", "/api/auth/chat-credential", Access::Authenticated,
      [&auth, site_key = auth_config.turnstile.site_key](const auto &context, const auto &, const auto &response) {
    const auto status = detail::Take(auth.GetChatCredentialStatus(context));
    response->Reply("200 OK", detail::Json{{"enabled", status.enabled}, {"site_key", status.enabled ? site_key : ""},
        {"expires_in_ms", status.expires_in.count()}, {"remaining_generations", status.remaining_generations}}.dump());
  });
  router.Add("POST", "/api/auth/chat-credential", ApiHandler(auth, submit_verification, config, Access::Authenticated,
      [&auth](const auto &context, const HttpRequest &request, const auto &response) {
    auto body = detail::Body(request, {"turnstile_token"});
    auto credential = detail::Take(auth.IssueChatCredential(context, detail::TurnstileToken(body)));
    response->Reply("200 OK", detail::Json{{"expires_in", credential.expires_in.count()},
        {"max_generations", credential.max_generations}}.dump());
  }));
  router.Add("POST", "/api/auth/login", ApiHandler(auth, submit_verification, config, Access::Public,
      [&auth, config](const auto &, const HttpRequest &request, const auto &response) {
    auto body = detail::Body(request, {"identifier", "password", "turnstile_token", "recover_session"});
    auto result = detail::Take(auth.Login(detail::String(body, "identifier"), detail::String(body, "password"),
        detail::TurnstileToken(body), detail::Header(request, "user-agent"), Replacement(body, request, config)));
    detail::OrdinarySessionCookie(response, config, result.session.token);
    response->Reply("200 OK", detail::Json{{"user", detail::User(result.user)}, {"session_id", result.session.context.session_id}}.dump());
  }));
  // 先响应统一的受理结果，再在同一业务任务中查账号、投递邮件。
  route("POST", "/api/auth/password/forgot", Access::Public, [&auth, notifications = config.notifications](const auto &, const HttpRequest &request, const auto &response) {
    auto body = detail::Body(request, {"email"});
    auto email = detail::String(body, "email");
    if (email.size() > 254) throw std::invalid_argument("email");
    response->Reply("202 Accepted", "{\"message\":\"如果该邮箱已绑定账号，将会收到找回验证码。\"}");
    auto status = auth.ForgotPassword(email);
    if (const auto *failure = std::get_if<auth::Error>(&status))
      detail::ReportAuthError(notifications, &request, *failure, 202);
  });
  route("POST", "/api/auth/password/reset", Access::Public, [&auth](const auto &, const HttpRequest &request, const auto &response) {
    auto body = detail::Body(request, {"email", "code", "new_password"});
    detail::Take(auth.ResetPassword(detail::String(body, "email"), detail::String(body, "code"), detail::String(body, "new_password")));
    response->Reply("200 OK", "{\"ok\":true}");
  });
  route("GET", "/api/auth/me", Access::Authenticated, [&auth](const auto &context, const auto &, const auto &response) {
    response->Reply("200 OK", detail::Json{{"user", detail::User(detail::Take(auth.Get(context)))}, {"session_id", context.session_id}}.dump());
  });
  route("POST", "/api/auth/logout", Access::Authenticated, [&auth](const auto &context, const auto &request, const auto &response) {
    detail::Body(request, {});
    detail::Take(auth.Logout(context));
    response->Reply("200 OK", "{\"ok\":true}");
  }, SessionRenewal::Skip);
  route("POST", "/api/auth/logout/all", Access::Authenticated, [&auth](const auto &context, const auto &request, const auto &response) {
    detail::Body(request, {});
    detail::Take(auth.LogoutAll(context));
    response->Reply("200 OK", "{\"ok\":true}");
  }, SessionRenewal::Skip);
  route("GET", "/api/auth/sessions", Access::Authenticated, [&auth](const auto &context, const auto &request, const auto &response) {
    auto query = detail::Query(request, {"cursor"});
    auto page = detail::Take(auth.ListSessions(context, query.value("cursor", std::string("0"))));
    auto items = detail::Json::array();
    for (const auto &session : page.items)
      items.push_back({{"id", session.id}, {"user_agent", session.user_agent}, {"created_at", detail::Millis(session.created_at)},
          {"last_active_at", detail::Millis(session.last_active_at)}, {"expires_at", detail::Millis(session.expires_at)}, {"current", session.current}});
    response->Reply("200 OK", detail::Json{{"items", items}, {"next_cursor", page.next_cursor}}.dump());
  });
  route("POST", "/api/auth/sessions/revoke", Access::Authenticated, [&auth](const auto &context, const auto &request, const auto &response) {
    auto body = detail::Body(request, {"session_id"});
    auto id = detail::String(body, "session_id");
    detail::Take(auth.LogoutDevice(context, id));
    response->Reply("200 OK", "{\"ok\":true}");
  }, SessionRenewal::Skip);
  route("POST", "/api/auth/username", Access::Authenticated, [&auth](const auto &context, const auto &request, const auto &response) {
    auto body = detail::Body(request, {"username"});
    auto user = detail::Take(auth.ChangeUsername(context, detail::String(body, "username")));
    response->Reply("200 OK", detail::Json{{"user", detail::User(user)}}.dump());
  });
  route("POST", "/api/auth/password", Access::Authenticated, [&auth](const auto &context, const auto &request, const auto &response) {
    auto body = detail::Body(request, {"old_password", "new_password"});
    detail::Take(auth.ChangePassword(context, detail::String(body, "old_password"), detail::String(body, "new_password")));
    response->Reply("200 OK", "{\"ok\":true}");
  }, SessionRenewal::Skip);
  route("POST", "/api/auth/password/verify", Access::Authenticated, [&auth](const auto &context, const auto &request, const auto &response) {
    auto body = detail::Body(request, {"password"});
    auto lifetime = detail::Take(auth.VerifyPassword(context, detail::String(body, "password")));
    response->Reply("200 OK", detail::Json{{"ok", true}, {"expires_in", lifetime.count()}}.dump());
  });
  route("POST", "/api/auth/email/code", Access::Authenticated, [&auth](const auto &context, const auto &request, const auto &response) {
    auto body = detail::Body(request, {"email"});
    detail::Take(auth.SendEmailCode(context, detail::String(body, "email")));
    response->Reply("200 OK", "{\"ok\":true}");
  });
  route("POST", "/api/auth/email/bind", Access::Authenticated, [&auth](const auto &context, const auto &request, const auto &response) {
    auto body = detail::Body(request, {"email", "code"});
    detail::Take(auth.BindEmail(context, detail::String(body, "email"), detail::String(body, "code")));
    response->Reply("200 OK", detail::Json{{"user", detail::User(detail::Take(auth.Get(context)))}}.dump());
  });
  route("POST", "/api/auth/email/unbind", Access::Authenticated, [&auth](const auto &context, const auto &request, const auto &response) {
    detail::Body(request, {});
    detail::Take(auth.UnbindEmail(context));
    response->Reply("200 OK", detail::Json{{"user", detail::User(detail::Take(auth.Get(context)))}}.dump());
  });
}
} // namespace chat
