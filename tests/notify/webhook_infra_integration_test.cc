#include "webhook_test.hpp"

#include <initializer_list>
#include <string>
#include <string_view>

namespace
{
using namespace chat::test;
using namespace chat::test::webhook;

constexpr auto password = "isolated infra password";
constexpr auto next_password = "updated infra password";
constexpr auto user_email = "private-user@example.test";
constexpr auto register_email = "private-registration@example.test";
constexpr auto bind_email = "private-bind@example.test";

class InfraTest : public WebhookTest
{
protected:
  Session StartService(const json &options = json::object())
  {
    auto request = options;
    request["action"] = "start";
    return Session(Control(request).at("port").get<std::uint16_t>());
  }

  void Fault(const char *dependency, bool cut = true) const
  { Control({{"action", "fault"}, {"dependency", dependency}, {"cut", cut}}); }

  void CutRedisOn(const char *when) const
  { Control({{"action", "cut_redis_on"}, {"when", when}}); }

  void RedisPermission(const char *name, bool allowed) const
  { Control({{"action", "redis_permission"}, {"name", name}, {"allowed", allowed}}); }

  void ExpectCode(const Response &response, long status, std::initializer_list<std::string_view> codes)
  {
    ASSERT_EQ(response.status, status) << response.body;
    const auto code = response.Json().at("code").get<std::string>();
    EXPECT_TRUE(std::find(codes.begin(), codes.end(), code) != codes.end()) << response.body;
  }

  Response Register(Session &client, const char *name, const json &extra = json::object())
  {
    auto request = extra;
    request["username"] = name;
    request["password"] = password;
    const auto response = client.Post("/api/auth/register", request);
    if (response.status == 201)
      client.SaveCookie(response);
    return response;
  }

  std::string Alert(std::string_view severity, const char *event, const char *file,
                    const char *route = "", bool signature = false) const
  {
    const bool critical = severity == "critical";
    const auto path = "/hook/" + std::string(severity);
    EXPECT_TRUE(Wait([&] { return !Requests(path).empty(); }, 5s)) << event;
    std::this_thread::sleep_for(220ms);
    const auto messages = Requests(path);
    EXPECT_EQ(messages.size(), 1U) << event;
    EXPECT_TRUE(Requests(critical ? "/hook/warning" : "/hook/critical").empty());
    if (messages.empty())
      return {};
    const auto &payload = messages.front().at("payload");
    if (signature)
      ExpectSignature(payload, critical ? "crit-sec" : "warn-sec");
    const auto markdown = CardMarkdown(payload);
    Contains(markdown, event);
    if (*route)
      Contains(markdown, std::string("route=") + route);
    EXPECT_EQ(SourceFile(markdown).rfind(file, 0), 0U);
    return payload.dump();
  }

  void NoAlert() const
  {
    std::this_thread::sleep_for(400ms);
    EXPECT_TRUE(Requests().empty());
  }

  json Question(const Session &client, const char *request, const std::string &conversation = {})
  {
    auto id = conversation;
    if (id.empty())
    {
      const auto created = client.Post("/api/conversations", {{"title", request}});
      EXPECT_EQ(created.status, 201);
      id = created.Json().at("conversation").at("id").get<std::string>();
    }
    return {{"conversation_id", id}, {"request_id", request}, {"provider", "local-test"},
            {"model", "quota-model"}, {"stream", false}, {"content", request}};
  }
};

TEST_F(InfraTest, ReportsMySqlAndRedisOriginsAndRestoresConnections)
{
  // The outage closes every connection. A single failed request evicts only the one it borrowed.
  auto user = StartService({{"mysql_pool_size", 1}});
  ASSERT_EQ(Register(user, "infra_db_owner").status, 201);
  ASSERT_EQ(user.Post("/api/conversations", {{"title", "before outage"}}).status, 201);
  EXPECT_TRUE(Requests().empty());

  Fault("mysql");
  ExpectCode(user.Get("/api/conversations?limit=10"), 503, {"unavailable"});
  Alert("critical", "db / mysql_unavailable", "backend/db/src/MySql.cc:", "GET /api/conversations", true);
  Fault("mysql", false);
  EXPECT_EQ(user.Get("/api/conversations?limit=10").status, 200);

  Clear();
  Fault("redis");
  ExpectCode(user.Get("/api/auth/me"), 503, {"unavailable", "outcome_unknown"});
  Alert("critical", "db / redis_unavailable", "backend/db/src/Redis.cc:");
  Fault("redis", false);
  EXPECT_EQ(user.Get("/api/auth/me").status, 200);

  Clear();
  auto protected_client = StartService({{"turnstile", true}});
  ASSERT_EQ(Register(protected_client, "infra_db_turn", {{"turnstile_token", "reg-ok"}}).status, 201);
  EXPECT_TRUE(Requests().empty());
  CutRedisOn("siteverify");
  const auto failed = protected_client.Post("/api/auth/login", {{"identifier", "infra_db_turn"},
      {"password", password}, {"turnstile_token", "cut-redis-after-siteverify"}});
  CutRedisOn("none");
  Fault("redis", false);
  ExpectCode(failed, 503, {"turnstile_unavailable"});
  Alert("critical", "db / redis_unavailable", "backend/db/src/Redis.cc:");
}

TEST_F(InfraTest, FailedSessionRenewalPreservesRedisTimesAndDoesNotSendARenewalCookie)
{
  auto client = StartService({{"redis_acl_faults", true}, {"auth", {{"session_idle_seconds", 60}}}});
  const auto registration = Register(client, "infra_session_renew");
  ASSERT_EQ(registration.status, 201) << registration.body;
  const auto session = registration.Json().at("session_id");
  const json query{{"action", "session_redis_times"}, {"session", session}};
  const auto previous = Control(query);
  ASSERT_EQ(previous.size(), 2U);

  RedisPermission("hset", false);
  const auto failure = client.Get("/api/auth/me");
  ExpectCode(failure, 503, {"unavailable"});
  EXPECT_TRUE(failure.Header("Set-Cookie").empty());
  EXPECT_EQ(Control(query), previous);
  const auto alert = Alert("critical", "db / redis_unavailable", "backend/db/src/Redis.cc:", "GET /api/auth/me");
  Contains(alert, "db_code=query");
  RedisPermission("hset", true);

  const auto recovered = client.Get("/api/auth/me");
  ASSERT_EQ(recovered.status, 200) << recovered.body;
  EXPECT_EQ(recovered.Json().at("session_id"), session);
  Contains(recovered.Header("Set-Cookie"), "_renewal=");
  const auto current = Control(query);
  ASSERT_EQ(current.size(), 2U);
  const auto active = current.at(0).get<std::int64_t>();
  EXPECT_GT(active, previous.at(0).get<std::int64_t>());
  EXPECT_EQ(current.at(1).get<std::int64_t>() - active, 60000);

  Clear();
  RedisPermission("zscan", false);
  ExpectCode(client.Get("/api/auth/sessions"), 503, {"unavailable"});
  Alert("critical", "db / redis_unavailable", "backend/db/src/Redis.cc:", "GET /api/auth/sessions");
  EXPECT_EQ(client.Get("/api/auth/me").status, 200);
  RedisPermission("zscan", true);
  const auto listed = client.Get("/api/auth/sessions");
  ASSERT_EQ(listed.status, 200) << listed.body;
  const auto sessions = listed.Json().at("items");
  ASSERT_EQ(sessions.size(), 1U);
  EXPECT_EQ(sessions.front().at("id"), session);
}

TEST_F(InfraTest, FailedRedisRevocationsCanBeRetriedWithoutLosingUnaffectedSessions)
{
  auto owner = StartService({{"redis_acl_faults", true}});
  const auto port = Control({{"action", "port"}}).at("port").get<std::uint16_t>();
  Session peer(port), independent(port);
  constexpr auto username = "infra_session_revoke";
  ASSERT_EQ(Register(owner, username).status, 201);
  ASSERT_EQ(Register(independent, "infra_session_unaffected").status, 201);
  const auto login_peer = [&] {
    const auto login = peer.Post("/api/auth/login", {{"identifier", username}, {"password", password}});
    if (login.status == 200) peer.SaveCookie(login);
    return login;
  };
  auto login = login_peer();
  ASSERT_EQ(login.status, 200) << login.body;
  const json target{{"session_id", login.Json().at("session_id")}};
  constexpr auto me = "/api/auth/me";
  constexpr auto revoke = "/api/auth/sessions/revoke";
  constexpr auto revoke_all = "/api/auth/logout/all";

  RedisPermission("del", false);
  const auto device_failure = owner.Post(revoke, target);
  ExpectCode(device_failure, 503, {"unavailable"});
  EXPECT_TRUE(device_failure.Header("Set-Cookie").empty());
  EXPECT_EQ(peer.Get(me).status, 200);
  Alert("critical", "db / redis_unavailable", "backend/db/src/Redis.cc:", "POST /api/auth/sessions/revoke");
  RedisPermission("del", true);

  ASSERT_EQ(owner.Post(revoke, target).status, 200);
  ExpectCode(peer.Get(me), 401, {"unauthenticated"});
  EXPECT_EQ(owner.Get(me).status, 200);

  login = login_peer();
  ASSERT_EQ(login.status, 200);
  const json partially_revoked{{"session_id", login.Json().at("session_id")}};
  Clear();
  // Lua has already deleted the target session by the time the device index update is denied.
  RedisPermission("zrem", false);
  ExpectCode(owner.Post(revoke, partially_revoked), 503, {"unavailable"});
  Alert("critical", "db / redis_unavailable", "backend/db/src/Redis.cc:", "POST /api/auth/sessions/revoke");
  RedisPermission("zrem", true);
  ExpectCode(peer.Get(me), 401, {"unauthenticated"});
  ExpectCode(owner.Post(revoke, partially_revoked), 404, {"not_found"});
  ASSERT_EQ(login_peer().status, 200);
  Clear();

  RedisPermission("set", false);
  const auto all_failure = owner.Post(revoke_all, json::object());
  ExpectCode(all_failure, 503, {"unavailable"});
  EXPECT_TRUE(all_failure.Header("Set-Cookie").empty());
  EXPECT_EQ(owner.Get(me).status, 200);
  EXPECT_EQ(peer.Get(me).status, 200);
  Alert("critical", "db / redis_unavailable", "backend/db/src/Redis.cc:", "POST /api/auth/logout/all");
  RedisPermission("set", true);

  ASSERT_EQ(owner.Post(revoke_all, json::object()).status, 200);
  ExpectCode(owner.Get(me), 401, {"unauthenticated"});
  ExpectCode(peer.Get(me), 401, {"unauthenticated"});
  EXPECT_EQ(independent.Get(me).status, 200);
}

TEST_F(InfraTest, FiltersInvalidChallengeAndDistinguishesSiteverifyAndRedisFailures)
{
  auto client = StartService({{"turnstile", true}});
  ExpectCode(Register(client, "infra_invalid", {{"turnstile_token", "invalid-token"}}),
             403, {"turnstile_failed"});
  NoAlert();

  ExpectCode(Register(client, "infra_unavailable", {{"turnstile_token", "upstream-503"}}),
             503, {"turnstile_unavailable"});
  Alert("warning", "auth / turnstile_unavailable", "backend/auth/src/Turnstile.cc:");

  Clear();
  ASSERT_EQ(Register(client, "infra_credential", {{"turnstile_token", "reg-ok-chat"}}).status, 201);
  CutRedisOn("siteverify");
  const auto reply = client.Post("/api/auth/chat-credential", {{"turnstile_token", "cut-redis-after-chat-siteverify"}});
  CutRedisOn("none");
  Fault("redis", false);
  ExpectCode(reply, 503, {"turnstile_unavailable"});
  Alert("critical", "db / redis_unavailable", "backend/db/src/Redis.cc:");
}

TEST_F(InfraTest, ReportsSmtpFailuresWithoutPayloadsAndIgnoresUnconfiguredSmtp)
{
  auto user = StartService({{"smtp", true}});
  const auto registration = Register(user, "infra_mail_owner", {{"email", user_email}});
  ASSERT_EQ(registration.status, 201);
  ASSERT_EQ(registration.Json().at("email_delivery"), "sent");
  const auto mail = Control({{"action", "mail"}, {"recipient", user_email}}).get<std::string>();
  const std::string marker = "您的验证码：";
  const auto code = mail.find(marker);
  ASSERT_NE(code, mail.npos);
  ASSERT_EQ(user.Post("/api/auth/password/verify", {{"password", password}}).status, 200);
  ASSERT_EQ(user.Post("/api/auth/email/bind",
      {{"email", user_email}, {"code", mail.substr(code + marker.size(), 6)}}).status, 200);
  EXPECT_TRUE(Requests().empty());

  Fault("smtp");
  auto check = [&](const char *route) {
    const auto card = Alert("warning", "auth / email_delivery_failed", "backend/auth/src/Mailer.cc:", route);
    for (auto *sensitive : {user_email, register_email, bind_email, password, next_password})
      EXPECT_EQ(card.find(sensitive), card.npos);
    Clear();
  };
  auto fresh = user;
  fresh.SaveCookie(Response{});
  ASSERT_EQ(Register(fresh, "infra_mail_code").status, 201);
  ASSERT_EQ(fresh.Post("/api/auth/password/verify", {{"password", password}}).status, 200);
  ExpectCode(fresh.Post("/api/auth/email/code", {{"email", bind_email}}), 503, {"unavailable"});
  check("POST /api/auth/email/code");
  const auto failed = Register(fresh, "infra_mail_registration", {{"email", register_email}});
  ASSERT_EQ(failed.status, 201);
  EXPECT_EQ(failed.Json().at("email_delivery"), "failed");
  check("POST /api/auth/register");
  EXPECT_EQ(fresh.Post("/api/auth/password/forgot", {{"email", user_email}}).status, 202);
  check("POST /api/auth/password/forgot");
  EXPECT_EQ(user.Post("/api/auth/password", {{"old_password", password}, {"new_password", next_password}}).status, 200);
  check("POST /api/auth/password");

  auto unconfigured = StartService();
  const auto unsent = Register(unconfigured, "infra_mail_disabled", {{"email", "nobody@example.test"}});
  ASSERT_EQ(unsent.status, 201);
  EXPECT_EQ(unsent.Json().at("email_delivery"), "failed");
  ASSERT_EQ(unconfigured.Post("/api/auth/password/verify", {{"password", password}}).status, 200);
  EXPECT_EQ(unconfigured.Post("/api/auth/email/code", {{"email", "nothing@example.test"}}).status, 503);
  EXPECT_EQ(unconfigured.Post("/api/auth/password/forgot", {{"email", user_email}}).status, 202);
  const auto login = unconfigured.Post("/api/auth/login", {{"identifier", user_email}, {"password", next_password}});
  ASSERT_EQ(login.status, 200);
  unconfigured.SaveCookie(login);
  EXPECT_EQ(unconfigured.Post("/api/auth/password",
      {{"old_password", next_password}, {"new_password", password}}).status, 200);
  NoAlert();
}

TEST_F(InfraTest, ACodeStorageFailureDoesNotGenerateAnSmtpDeliveryAlert)
{
  auto user = StartService({{"smtp", true}, {"redis_acl_faults", true}});
  constexpr auto recipient = "code-storage@example.test";
  const json mailbox{{"action", "mail_received"}, {"recipient", recipient}};

  RedisPermission("exists", false);
  const auto registration = Register(user, "infra_mail_code_storage", {{"email", recipient}});
  RedisPermission("exists", true);
  ASSERT_EQ(registration.status, 201) << registration.body;
  EXPECT_EQ(registration.Json().at("email_delivery"), "failed");
  EXPECT_EQ(user.Get("/api/auth/me").status, 200);
  EXPECT_EQ(Control(mailbox), false);
  NoAlert();

  ASSERT_EQ(user.Post("/api/auth/password/verify", {{"password", password}}).status, 200);
  ASSERT_EQ(user.Post("/api/auth/email/code", {{"email", recipient}}).status, 200);
  EXPECT_EQ(Control(mailbox), true);
}

TEST_F(InfraTest, PasswordResetStaysCommittedWhenTheConfirmationEmailFails)
{
  auto user = StartService({{"smtp", true}});
  constexpr auto recipient = "reset-notice@example.test";
  const auto read_mail = [&] {
    return Control({{"action", "mail"}, {"recipient", recipient}}).get<std::string>();
  };
  const std::string marker = "您的验证码：";
  const auto registration = Register(user, "infra_smtp_reset", {{"email", recipient}});
  ASSERT_EQ(registration.status, 201);
  ASSERT_EQ(registration.Json().at("email_delivery"), "sent");
  const auto binding_mail = read_mail();
  const auto binding_code = binding_mail.find(marker);
  ASSERT_NE(binding_code, binding_mail.npos);
  ASSERT_EQ(user.Post("/api/auth/password/verify", {{"password", password}}).status, 200);
  ASSERT_EQ(user.Post("/api/auth/email/bind",
      {{"email", recipient}, {"code", binding_mail.substr(binding_code + marker.size(), 6)}}).status, 200);

  auto anonymous = user;
  anonymous.SaveCookie(Response{});
  ASSERT_EQ(anonymous.Post("/api/auth/password/forgot", {{"email", recipient}}).status, 202);
  std::string reset_mail;
  ASSERT_TRUE(Wait([&] {
    reset_mail = read_mail();
    return reset_mail.find("重置密码") != reset_mail.npos;
  }, 5s));
  const auto reset_code_at = reset_mail.find(marker);
  ASSERT_NE(reset_code_at, reset_mail.npos);
  const auto reset_code = reset_mail.substr(reset_code_at + marker.size(), 6);
  Control({{"action", "reject_password_notice"}});
  const auto reset = anonymous.Post("/api/auth/password/reset",
      {{"email", recipient}, {"code", reset_code}, {"new_password", next_password}});
  ASSERT_EQ(reset.status, 200) << reset.body;
  const auto notice = Alert("warning", "auth / email_delivery_failed", "backend/auth/src/Mailer.cc:",
                            "POST /api/auth/password/reset");
  for (const std::string &sensitive : {std::string(recipient), std::string(next_password), reset_code})
    EXPECT_EQ(notice.find(sensitive), notice.npos);
  ExpectCode(user.Get("/api/auth/me"), 401, {"unauthenticated"});
  ExpectCode(anonymous.Post("/api/auth/login", {{"identifier", recipient}, {"password", password}}),
             401, {"invalid_credentials"});
  EXPECT_EQ(anonymous.Post("/api/auth/login", {{"identifier", recipient}, {"password", next_password}}).status, 200);
}

TEST_F(InfraTest, AlertsForSiteQuotaAndRedisButNotPersonalQuotaOrOrdinaryClientErrors)
{
  auto user = StartService({{"server", {{"personal_token_quota", 20}, {"site_token_quota", 40}}},
                            {"auth", {{"login_attempts", 2}, {"login_window_seconds", 60}}},
                            {"redis_acl_faults", true}});
  ASSERT_EQ(Register(user, "infra_quota_one").status, 201);
  const auto first = Question(user, "personal_ok");
  ASSERT_EQ(user.Post("/api/chat", first).status, 200);
  ExpectCode(user.Post("/api/chat", Question(user, "personal_block", first.at("conversation_id"))),
             429, {"personal_token_quota_exceeded"});
  NoAlert();

  auto second = user;
  second.SaveCookie(Response{});
  ASSERT_EQ(Register(second, "infra_quota_two").status, 201);
  ASSERT_EQ(second.Post("/api/chat", Question(second, "second_ok")).status, 200);
  auto third = second;
  third.SaveCookie(Response{});
  ASSERT_EQ(Register(third, "infra_quota_three").status, 201);
  ExpectCode(third.Post("/api/chat", Question(third, "site_block")), 429, {"site_token_quota_exceeded"});
  const auto card = Alert("critical", "quota / site_token_quota_exceeded", "backend/core/src/ChatRoutes.cc:");
  Contains(card, "http_status=429");

  Clear();
  auto anonymous = third;
  anonymous.SaveCookie(Response{});
  const auto port = Control({{"action", "port"}}).at("port").get<std::uint16_t>();
  EXPECT_EQ(Request("POST", "/api/auth/login", "{invalid-json",
      {"Content-Type: application/json", "X-Chat-Request: 1"}, port).status, 400);
  EXPECT_EQ(anonymous.Get("/api/auth/me").status, 401);
  EXPECT_EQ(Request("POST", "/api/auth/login", "{}", {"Content-Type: application/json"}, port).status, 403);
  EXPECT_EQ(Request("GET", "/api/auth/config", std::nullopt, {"Origin: https://prohibited.example.test"}, port).status,
            403);
  EXPECT_EQ(second.Get("/api/conversation?id=99999999").status, 404);
  auto duplicate = anonymous;
  ASSERT_EQ(Register(duplicate, "infra_duplicate_user").status, 201);
  EXPECT_EQ(Register(anonymous, "infra_duplicate_user").status, 409);
  for (const auto status : {401, 401, 429})
    EXPECT_EQ(anonymous.Post("/api/auth/login",
        {{"identifier", "infra_duplicate_user"}, {"password", "incorrect password"}}).status, status);
  NoAlert();

  RedisPermission("zrangebyscore", false);
  const auto unavailable = second.Get("/api/token-usage");
  ExpectCode(unavailable, 503, {"token_usage_unavailable"});
  EXPECT_EQ(second.Get("/api/auth/me").status, 200);
  Alert("critical", "db / redis_unavailable", "backend/db/src/Redis.cc:", "GET /api/token-usage");
  RedisPermission("zrangebyscore", true);
  const auto restored = second.Get("/api/token-usage");
  ASSERT_EQ(restored.status, 200);
  EXPECT_EQ(restored.Json().at("site").at("confirmed_tokens"), 40);
}

TEST_F(InfraTest, ReportsPendingSettlementAndStopsWithoutMoreNotifications)
{
  auto client = StartService();
  ASSERT_EQ(Register(client, "infra_settle_owner").status, 201);
  const auto request = Question(client, "pending_settlement");
  CutRedisOn("model");
  const auto reply = client.Post("/api/chat", request);
  CutRedisOn("none");
  ASSERT_EQ(reply.status, 200) << reply.body;
  EXPECT_EQ(reply.Json().at("reply"), "ok");
  Alert("warning", "quota / quota_settlement_pending", "backend/quota/Ledger.cc:");
  Clear();
  EXPECT_LT(Stop(), 2.5);
  NoAlert();
  Fault("redis", false);
}
} // namespace
