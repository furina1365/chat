#include "ServerConfig.hpp"
#include "ai/ModelManager.hpp"
#include "attachments/Store.hpp"
#include "generation/Generation.hpp"
#include "storage/Root.hpp"
#include "auth/Auth.hpp"
#include "auth/src/Support.hpp"
#include "core/src/Api.hpp"
#include "core/src/ChatRoutes.hpp"
#include "db/Support.hpp"
#include "history/History.hpp"
#include "http/HttpRouter.hpp"
#include "quota/Ledger.hpp"
#include "support/http_client.hpp"
#include "support/http_response_test_peer.hpp"
#include "support/notification_test_peer.hpp"
#include "support/quota_ledger_test_peer.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <limits>
#include <set>
#include <string>
#include <thread>
#include <utility>

namespace
{
using chat::test::Request;
using chat::test::Response;
using chat::test::Session;
using nlohmann::json;
constexpr auto password = "isolated test password";

void ExpectError(const Response &response, long status, const char *code)
{
  ASSERT_EQ(response.status, status) << response.body;
  EXPECT_EQ(response.Json().at("code"), code);
}

Response Register(Session &session, const std::string &name, const std::string &secret = password)
{
  const auto response = session.Post("/api/auth/register", {{"username", name}, {"password", secret}});
  if (response.status == 201)
    session.SaveCookie(response);
  return response;
}

Response Login(Session &session, const std::string &name, const std::string &secret = password)
{
  const auto response = session.Post("/api/auth/login", {{"identifier", name}, {"password", secret}});
  if (response.status == 200)
    session.SaveCookie(response);
  return response;
}

ServerConfig FixtureConfig()
{
  const auto *path = std::getenv("CHAT_TEST_CONFIG");
  if (!path) throw std::runtime_error("CHAT_TEST_CONFIG is required for SQL fixtures");
  auto config = LoadServerConfig(path);
  if (config.mysql.database.rfind("chatregression_", 0) != 0)
    throw std::runtime_error("SQL fixtures require an isolated regression database");
  return config;
}

TEST(ApiHttp, RejectsAnUnavailableWorkerAndReportsTheRouteWithoutItsQuery)
{
  const auto config = FixtureConfig();
  db::MySql mysql(config.mysql);
  db::Redis redis(config.redis);
  auth::Auth auth(mysql, redis, config.auth);
  notify::Service notifications({}, "localhost", 8080);
  auto channel = std::make_unique<notify::RecordingChannel>();
  auto *recording = channel.get();
  notify::ServiceTestPeer::UseChannels(notifications, nullptr, std::move(channel), nullptr);
  chat::AuthHttpConfig http;
  http.notifications = &notifications;
  int submissions = 0;
  const auto handle = chat::ApiHandler(auth, [&](auto) {
    ++submissions;
    return false;
  }, http, chat::Access::Public, [](const auto &, const auto &, const auto &) {
    ADD_FAILURE() << "Rejected task ran the handler";
  });
  const auto response = std::make_shared<HttpResponse>();
  HttpResponseTestPeer::SetWake(*response);
  handle({"GET", "/api/models?private=detail", {}, {}}, response);
  const auto wire = HttpResponseTestPeer::Output(*response);
  EXPECT_EQ(submissions, 1);
  EXPECT_EQ(wire.rfind("HTTP/1.1 503 Service Unavailable\r\n", 0), 0U);
  const auto separator = wire.find("\r\n\r\n");
  ASSERT_NE(separator, wire.npos);
  EXPECT_EQ(json::parse(wire.substr(separator + 4)).at("code"), "busy");

  notify::ServiceTestPeer::ProcessPending(notifications);
  ASSERT_EQ(recording->alerts.size(), 1U);
  const auto &event = recording->alerts.front().event;
  EXPECT_EQ(event.event_code, "worker_queue_full");
  EXPECT_EQ(event.http_method, "GET");
  EXPECT_EQ(event.http_path, "/api/models");
  EXPECT_EQ(event.http_status, 503);
}

TEST(ApiHttp, SkipsTheAuthenticatedHandlerIfTheClientDisconnectsWhileQueued)
{
  const auto config = FixtureConfig();
  db::MySql mysql(config.mysql);
  db::Redis redis(config.redis);
  auth::Auth auth(mysql, redis, config.auth);
  const chat::AuthHttpConfig http{config.cookie_name, config.secure_cookie, config.allowed_origins,
                                 config.auth.session_idle_timeout};
  std::function<void()> queued;
  unsigned handled = 0;
  const auto route = chat::ApiHandler(auth, [&](auto task) {
    queued = std::move(task);
    return true;
  }, http, chat::Access::Authenticated, [&](const auto &context, const auto &, const auto &response) {
    EXPECT_NE(context.user_id, 0u);
    ++handled;
    response->Reply("200 OK", "authenticated");
  });
  Session user;
  const auto registered = Register(user, "disconnect_while_queued");
  ASSERT_EQ(registered.status, 201) << registered.body;
  const auto cookie = registered.Header("Set-Cookie");
  const HttpRequest request{"GET", "/api/auth/me", {}, {{"cookie", cookie.substr(0, cookie.find(';'))}}};

  for (bool disconnect : {false, true})
  {
    SCOPED_TRACE(disconnect);
    const auto response = std::make_shared<HttpResponse>();
    HttpResponseTestPeer::SetWake(*response);
    route(request, response);
    ASSERT_TRUE(queued);
    if (disconnect)
      HttpResponseTestPeer::Cancel(*response);
    const auto task = std::exchange(queued, {});
    task();

    const auto wire = HttpResponseTestPeer::Output(*response);
    if (disconnect)
      EXPECT_TRUE(wire.empty());
    else
      EXPECT_EQ(wire.rfind("HTTP/1.1 200 OK\r\n", 0), 0u);
    EXPECT_EQ(handled, 1u);
  }
}

TEST(ApiHttp, AcceptsPasswordRecoveryAtTheEmailLengthLimit)
{
  Session anonymous;
  const auto prefix = std::string(64, 'a') + "@" + std::string(63, 'b') + "." + std::string(63, 'c') + ".";
  const auto at_limit = prefix + std::string(56, 'd') + ".test";
  const auto over_limit = prefix + std::string(57, 'd') + ".test";
  ASSERT_EQ(at_limit.size(), 254u);
  ASSERT_EQ(over_limit.size(), 255u);

  const auto accepted = anonymous.Post("/api/auth/password/forgot", {{"email", at_limit}});
  ASSERT_EQ(accepted.status, 202) << accepted.body;
  ExpectError(anonymous.Post("/api/auth/password/forgot", {{"email", over_limit}}), 400, "invalid_request");
}

TEST(ChatHttp, RecordsFailedGenerationAndReportsAnUnexpectedResponseWakeError)
{
  const auto config = FixtureConfig();
  db::MySql mysql(config.mysql);
  db::Redis redis(config.redis);
  auth::Auth auth(mysql, redis, config.auth);
  history::History history(mysql, config.generation_lease);
  const auto files = storage::OpenRoot(mysql, std::filesystem::path(std::getenv("CHAT_TEST_CONFIG")).parent_path(),
                                       config.library.legacy_retention);
  attachments::Store attachment_store(mysql, files.attachments);
  const ai::ModelManager models(std::getenv("CHAT_TEST_CONFIG"));
  const quota::Ledger quota(redis, config.auth.key_namespace + ":token-quota",
                            config.personal_token_quota, config.site_token_quota);
  notify::Service notifications({}, "127.0.0.1", 8080);
  auto channel = std::make_unique<notify::RecordingChannel>();
  auto *recorded = channel.get();
  notify::ServiceTestPeer::UseChannels(notifications, std::move(channel), nullptr, nullptr);
  chat::AuthHttpConfig http{config.cookie_name, config.secure_cookie, config.allowed_origins,
                            config.auth.session_idle_timeout, &notifications};

  HttpRouter router;
  unsigned wakes = 0;
  const auto response = std::make_shared<HttpResponse>();
  generation::Generation generation(auth, history, models, quota, attachment_store,
      [&](auto run, auto on_reserved, const auto &) {
        EXPECT_TRUE(on_reserved);
        on_reserved();
        HttpResponseTestPeer::Drain(*response);
        HttpResponseTestPeer::SetWake(*response, [&] {
          ++wakes;
          throw std::runtime_error("private fixture wake detail");
        });
        run();
        return true;
      });
  chat::RegisterChatRoutes(router, auth, history, models, quota, generation,
                           [](auto run) { run(); return true; }, http);

  Session user;
  const auto registration = Register(user, "chat_wake_failure");
  ASSERT_EQ(registration.status, 201) << registration.body;
  const auto created = user.Post("/api/conversations", {{"title", "Failed wake"}});
  ASSERT_EQ(created.status, 201) << created.body;
  const auto id = created.Json().at("conversation").at("id").get<std::string>();
  const auto cookie = registration.Header("Set-Cookie");
  HttpResponseTestPeer::SetWake(*response);
  const json body{{"conversation_id", id}, {"request_id", "wake-failure"}, {"content", "question"},
                  {"provider", "local-test"}, {"model", "fixture"}, {"stream", true}};
  router({"POST", "/api/chat", body.dump(),
          {{"x-chat-request", "1"}, {"content-type", "application/json"},
           {"cookie", cookie.substr(0, cookie.find(';'))}}}, response);

  EXPECT_EQ(wakes, 1u);
  const auto wire = HttpResponseTestPeer::Output(*response);
  EXPECT_NE(wire.find("event: error\n"), wire.npos);
  EXPECT_NE(wire.find("处理回复失败，请重试。"), wire.npos);
  EXPECT_EQ(wire.find("private fixture wake detail"), wire.npos);
  const auto stored = user.Get("/api/conversation?id=" + id);
  ASSERT_EQ(stored.status, 200) << stored.body;
  const auto view = stored.Json();
  EXPECT_TRUE(view.at("conversation").at("active_message_id").is_null());
  ASSERT_EQ(view.at("messages").size(), 2u);
  const auto &reply = view.at("messages").back();
  EXPECT_EQ(reply.at("state"), "failed");
  EXPECT_EQ(reply.at("error"), "处理回复失败，请重试。");
  EXPECT_EQ(reply.at("content"), "");

  notify::ServiceTestPeer::ProcessPending(notifications);
  ASSERT_EQ(recorded->alerts.size(), 1u);
  const auto &event = recorded->alerts.front().event;
  EXPECT_EQ(event.event_code, "unhandled_internal_error");
  EXPECT_EQ(event.http_method, "POST");
  EXPECT_EQ(event.http_path, "/api/chat");
  EXPECT_EQ(event.provider, "local-test");
  EXPECT_EQ(event.model, "fixture");
  EXPECT_EQ(event.http_status, 500);
}

TEST(ChatHttp, RecordsInterruptionWhenTheClientCancelsDuringAdmissionOrWhileCheckingWorkerQuota)
{
  const auto config = FixtureConfig();
  db::MySql mysql(config.mysql);
  db::Redis redis(config.redis);
  auth::Auth auth(mysql, redis, config.auth);
  history::History history(mysql, config.generation_lease);
  const auto files = storage::OpenRoot(mysql, std::filesystem::path(std::getenv("CHAT_TEST_CONFIG")).parent_path(),
                                       config.library.legacy_retention);
  attachments::Store attachment_store(mysql, files.attachments);
  const ai::ModelManager models(std::getenv("CHAT_TEST_CONFIG"));
  chat::AuthHttpConfig http{config.cookie_name, config.secure_cookie, config.allowed_origins,
                            config.auth.session_idle_timeout};
  Session user;
  const auto registration = Register(user, "chat_cancel_at_quota");
  ASSERT_EQ(registration.status, 201) << registration.body;
  const auto cookie = registration.Header("Set-Cookie");
  enum class CancelAt { AdmissionQuota, WorkerSubmission, WorkerQuota };
  for (const auto stage : {CancelAt::AdmissionQuota, CancelAt::WorkerSubmission, CancelAt::WorkerQuota})
  {
    SCOPED_TRACE(static_cast<int>(stage));
    const bool during_worker = stage == CancelAt::WorkerQuota;
    const auto response = std::make_shared<HttpResponse>();
    HttpResponseTestPeer::SetWake(*response);
    bool scheduled = false;
    unsigned reads = 0;
    const auto quota = quota::LedgerTestPeer::Create([&](const auto &args) {
      ++reads;
      if (stage == CancelAt::AdmissionQuota || scheduled)
        HttpResponseTestPeer::Cancel(*response);
      if (scheduled)
        throw db::Error{db::ErrorCode::Unavailable, "quota fixture lost Redis"};
      return db::Command(redis, args);
    }, nullptr, config.auth.key_namespace + ":token-quota", config.personal_token_quota, config.site_token_quota);

    HttpRouter router;
    generation::Generation generation(auth, history, models, quota, attachment_store,
        [&](auto run, auto on_reserved, const auto &) {
          EXPECT_NE(stage, CancelAt::AdmissionQuota);
          EXPECT_TRUE(on_reserved);
          scheduled = true;
          if (stage == CancelAt::WorkerSubmission)
          {
            HttpResponseTestPeer::Cancel(*response);
            return false;
          }
          on_reserved();
          run();
          return true;
        });
    chat::RegisterChatRoutes(router, auth, history, models, quota, generation,
                             [](auto run) { run(); return true; }, http);

    const auto created = user.Post("/api/conversations", {{"title", "Cancelled during quota check"}});
    ASSERT_EQ(created.status, 201) << created.body;
    const auto id = created.Json().at("conversation").at("id").get<std::string>();
    const json body{{"conversation_id", id}, {"request_id", "cancelled-at-quota"}, {"content", "question"},
                    {"provider", "local-test"}, {"model", "fixture"}, {"stream", true}};
    router({"POST", "/api/chat", body.dump(),
            {{"x-chat-request", "1"}, {"content-type", "application/json"},
             {"cookie", cookie.substr(0, cookie.find(';'))}}}, response);

    EXPECT_EQ(scheduled, stage != CancelAt::AdmissionQuota);
    EXPECT_EQ(reads, during_worker ? 2u : 1u);
    EXPECT_TRUE(response->cancelToken()->load());
    const auto wire = HttpResponseTestPeer::Output(*response);
    if (during_worker)
      EXPECT_EQ(wire.find("token_usage_unavailable"), wire.npos);
    else
      EXPECT_TRUE(wire.empty());
    const auto stored = user.Get("/api/conversation?id=" + id);
    ASSERT_EQ(stored.status, 200) << stored.body;
    const auto view = stored.Json();
    EXPECT_TRUE(view.at("conversation").at("active_message_id").is_null());
    ASSERT_EQ(view.at("messages").size(), 2u);
    const auto &reply = view.at("messages").back();
    EXPECT_EQ(reply.at("state"), "interrupted");
    EXPECT_EQ(reply.at("error"), "客户端连接已断开，生成已中断。");
    EXPECT_EQ(reply.at("content"), "");
  }
}

class AdminHttp : public testing::Test
{
protected:
  void SetUp() override
  {
    const auto *configured = std::getenv("CHAT_TEST_ADMIN_PASSWORD");
    ASSERT_NE(configured, nullptr);
    password_ = configured;
  }

  Response LoginAdmin(Session &session, const std::string &secret) const
  {
    const auto response = session.Post("/api/admin/login", {{"password", secret}});
    if (response.status == 200) session.SaveCookie(response);
    return response;
  }

  std::string password_;
};

TEST_F(AdminHttp, KeepsUserSessionsSeparateAndRevokesTheAdminSessionOnLogout)
{
  Session user, admin;
  ExpectError(admin.Get("/api/admin/me"), 401, "unauthenticated");
  const auto wrong = LoginAdmin(admin, "incorrect fixture administrator password");
  ExpectError(wrong, 401, "invalid_credentials");
  EXPECT_TRUE(wrong.Header("Set-Cookie").empty());

  ASSERT_EQ(Register(user, "admin_session_user").status, 201);
  ExpectError(user.Get("/api/admin/users"), 401, "unauthenticated");
  const auto login = LoginAdmin(admin, password_);
  ASSERT_EQ(login.status, 200) << login.body;
  EXPECT_NE(login.Header("Set-Cookie").find("_admin="), std::string::npos);
  EXPECT_NE(login.Header("Set-Cookie").find("Max-Age=3600"), std::string::npos);
  EXPECT_EQ(admin.Get("/api/admin/me").status, 200);
  ExpectError(admin.Get("/api/auth/me"), 401, "unauthenticated");

  const auto logout = admin.Post("/api/admin/logout", json::object());
  ASSERT_EQ(logout.status, 200) << logout.body;
  const auto last_cookie = logout.headers.rfind("\r\nSet-Cookie: ");
  ASSERT_NE(last_cookie, std::string::npos);
  const auto cookie_end = logout.headers.find("\r\n", last_cookie + 2);
  EXPECT_NE(logout.headers.substr(last_cookie, cookie_end - last_cookie).find("_admin=; Path=/; HttpOnly; SameSite=Lax; Max-Age=0"),
            std::string::npos);
  ExpectError(admin.Get("/api/admin/me"), 401, "unauthenticated");
  EXPECT_EQ(user.Get("/api/auth/me").status, 200);
}

TEST_F(AdminHttp, AdminOperationsRecheckTheCurrentGrantAndTheAccountType)
{
  const auto config = FixtureConfig();
  db::MySql mysql(config.mysql);
  db::Redis redis(config.redis);
  auth::Auth service(mysql, redis, config.auth);
  const auto login = service.LoginAdmin(password_);
  const auto *ticket = std::get_if<auth::SessionTicket>(&login);
  ASSERT_NE(ticket, nullptr);
  const auto authenticated = service.AuthenticateAdmin(ticket->token);
  const auto *context = std::get_if<auth::AuthContext>(&authenticated);
  ASSERT_NE(context, nullptr);
  EXPECT_TRUE(std::holds_alternative<auth::UserPage>(service.ListUsers(*context)));

  auto disabled_config = config.auth;
  disabled_config.admin_password_hash.clear();
  auth::Auth disabled(mysql, redis, disabled_config);
  const auto disabled_grant = disabled.ListUsers(*context);
  ASSERT_TRUE(std::holds_alternative<auth::Error>(disabled_grant));
  EXPECT_EQ(std::get<auth::Error>(disabled_grant).code, auth::ErrorCode::Unauthenticated);
  EXPECT_TRUE(std::holds_alternative<auth::UserPage>(service.ListUsers(*context)));

  for (const auto &invalid : {auth::AuthContext{1, context->session_id}, auth::AuthContext{0, "malformed"}})
  {
    const auto rejected = service.ListUsers(invalid);
    const auto *error = std::get_if<auth::Error>(&rejected);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, auth::ErrorCode::Unauthenticated);
  }

  ASSERT_TRUE(std::holds_alternative<std::monostate>(service.LogoutAdmin(*context)));
  const auto revoked = service.ListUsers(*context);
  const auto *error = std::get_if<auth::Error>(&revoked);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->code, auth::ErrorCode::Unauthenticated);
}

TEST_F(AdminHttp, PaginatesSearchResultsByDescendingIdAndValidatesSearchInput)
{
  db::MySql mysql(FixtureConfig().mysql);
  auto connection = db::Take(mysql.Acquire());
  db::Take(connection.Begin());
  for (int index = 0; index < 52; ++index)
  {
    std::string username = "admin_catalog_";
    username += static_cast<char>('a' + index / 26);
    username += static_cast<char>('a' + index % 26);
    const db::SqlValue email = index == 0 ? db::SqlValue(std::string("catalog@example.test")) : db::SqlValue(nullptr);
    db::Take(connection.Execute(
        "INSERT INTO users(username,password_hash,email,created_at,updated_at) VALUES(?,?,?,?,?)",
        {username, std::string("fixture account without a login password"), email, std::int64_t(100), std::int64_t(200)}));
  }
  db::Take(connection.Commit());

  Session admin;
  ASSERT_EQ(LoginAdmin(admin, password_).status, 200);
  const std::string search = "/api/admin/users?search=ADMIN%5fcatalog%5F";
  const auto response = admin.Get(search);
  ASSERT_EQ(response.status, 200) << response.body;
  const auto page = response.Json();
  ASSERT_EQ(page.at("items").size(), 50U);
  const auto cursor = page.at("next_before_id").get<std::string>();
  EXPECT_EQ(cursor, page.at("items").back().at("id"));

  const auto remaining = admin.Get(search + "&before_id=" + cursor);
  ASSERT_EQ(remaining.status, 200) << remaining.body;
  const auto last = remaining.Json();
  EXPECT_TRUE(last.at("next_before_id").is_null());
  ASSERT_EQ(last.at("items").size(), 2U);
  std::uint64_t previous = std::numeric_limits<std::uint64_t>::max();
  for (const auto &items : {page.at("items"), last.at("items")})
    for (const auto &item : items)
    {
      const auto id = std::stoull(item.at("id").get<std::string>());
      EXPECT_LT(id, previous);
      previous = id;
    }

  const auto by_email = admin.Get("/api/admin/users?search=CATALOG%40EXAMPLE.TEST");
  ASSERT_EQ(by_email.status, 200) << by_email.body;
  const auto matching = by_email.Json().at("items");
  ASSERT_EQ(matching.size(), 1U);
  EXPECT_EQ(matching.front().at("email"), "catalog@example.test");
  EXPECT_EQ(matching.front().at("username"), "admin_catalog_aa");
  EXPECT_EQ(matching.front().at("created_at"), 100);
  EXPECT_EQ(matching.front().at("updated_at"), 200);
  EXPECT_EQ(matching.front().at("disabled"), false);
  const auto by_id = admin.Get("/api/admin/users?search=" + matching.front().at("id").get<std::string>());
  ASSERT_EQ(by_id.status, 200);
  EXPECT_EQ(by_id.Json().at("items"), matching);

  ExpectError(admin.Get("/api/admin/users?search=%Ez"), 400, "invalid_request");
  ExpectError(admin.Get("/api/admin/users?search=" + std::string(255, 'a')), 400, "invalid_request");
  ExpectError(admin.Get(search + "&before_id=0"), 400, "invalid_request");
}

TEST_F(AdminHttp, RenamesDisablesAndRestoresAccountsAndRevokesTheirDevices)
{
  Session admin, first, second, independent;
  const auto registered = Register(first, "admin_accounts_target");
  ASSERT_EQ(registered.status, 201);
  const auto id = registered.Json().at("user").at("id");
  ASSERT_EQ(Login(second, "admin_accounts_target").status, 200);
  ASSERT_EQ(Register(independent, "admin_accounts_independent").status, 201);
  ASSERT_EQ(LoginAdmin(admin, password_).status, 200);

  const std::string update = "/api/admin/users/update";
  const std::string revoke = "/api/admin/users/logout";
  const std::string me = "/api/auth/me";
  ExpectError(admin.Post(update, {{"user_id", id}}), 400, "invalid_request");
  ExpectError(admin.Post(update, {{"user_id", id}, {"username", "admin_accounts_independent"}}), 409, "conflict");
  ExpectError(admin.Post(update, {{"user_id", "18446744073709551615"}, {"disabled", true}}), 404, "not_found");
  ExpectError(admin.Post(revoke, {{"user_id", "18446744073709551615"}}), 404, "not_found");
  EXPECT_EQ(admin.Post(update, {{"user_id", id}, {"disabled", false}}).status, 200);

  const auto renamed = admin.Post(update, {{"user_id", id}, {"username", "New_admin_target"}});
  ASSERT_EQ(renamed.status, 200) << renamed.body;
  EXPECT_EQ(renamed.Json().at("user").at("username"), "new_admin_target");
  EXPECT_EQ(first.Get(me).Json().at("user").at("username"), "new_admin_target");
  EXPECT_EQ(second.Get(me).status, 200);
  Session fresh;
  ExpectError(Login(fresh, "admin_accounts_target"), 401, "invalid_credentials");

  const auto disabled = admin.Post(update, {{"user_id", id}, {"disabled", true}});
  ASSERT_EQ(disabled.status, 200) << disabled.body;
  EXPECT_EQ(disabled.Json().at("user").at("disabled"), true);
  ExpectError(first.Get(me), 401, "unauthenticated");
  ExpectError(second.Get(me), 401, "unauthenticated");
  ExpectError(Login(fresh, "new_admin_target"), 403, "forbidden");
  EXPECT_EQ(independent.Get(me).status, 200);

  const auto restored = admin.Post(update, {{"user_id", id}, {"disabled", false}});
  ASSERT_EQ(restored.status, 200) << restored.body;
  EXPECT_EQ(restored.Json().at("user").at("disabled"), false);
  ExpectError(first.Get(me), 401, "unauthenticated");
  ASSERT_EQ(Login(first, "new_admin_target").status, 200);
  ASSERT_EQ(Login(second, "new_admin_target").status, 200);
  ASSERT_EQ(admin.Post(revoke, {{"user_id", id}}).status, 200);
  ExpectError(first.Get(me), 401, "unauthenticated");
  ExpectError(second.Get(me), 401, "unauthenticated");
  EXPECT_EQ(independent.Get(me).status, 200);
  EXPECT_EQ(admin.Get("/api/admin/me").status, 200);
}

TEST(AccountHttp, NormalizesUsernameAndEnforcesRegistrationBoundaries)
{
  Session first;
  const auto response = Register(first, "User_Normalized");
  ASSERT_EQ(response.status, 201) << response.body;
  EXPECT_EQ(response.Json().at("user").at("username"), "user_normalized");
  EXPECT_EQ(first.Get("/api/auth/me").Json(), json({
      {"session_id", response.Json().at("session_id")}, {"user", response.Json().at("user")}}));
  const auto cookie = response.Header("Set-Cookie");
  EXPECT_NE(cookie.find("HttpOnly"), cookie.npos);
  EXPECT_NE(cookie.find("SameSite=Lax"), cookie.npos);
  EXPECT_NE(cookie.find("Path=/"), cookie.npos);

  Session second;
  ExpectError(Register(second, "USER_NORMALIZED"), 409, "conflict");
  for (const auto &name : {"ab", "9user", "log in", "用户名", "quote'\\ SELECT"})
    ExpectError(Register(second, name), 400, "invalid_request");
  ExpectError(Register(second, std::string(33, 'z')), 400, "invalid_request");
  EXPECT_EQ(Register(second, "abc", "12345678").status, 201);
  EXPECT_EQ(Register(second, std::string(32, 'n'), std::string(128, 'p')).status, 201);
  ExpectError(Register(second, "short_password", "1234567"), 400, "invalid_request");
  ExpectError(Register(second, "long_password", std::string(129, 'p')), 400, "invalid_request");
  const auto unicode = second.Post("/api/auth/register",
      {{"username", "unicode_password"}, {"password", "  密码😀测试  x"}, {"email", nullptr}});
  ASSERT_EQ(unicode.status, 201) << unicode.body;
  EXPECT_EQ(unicode.Json().at("email_delivery"), "not_requested");
  Session login;
  ExpectError(Login(login, "unicode_password", "密码😀测试  x"), 401, "invalid_credentials");
  ExpectError(Login(login, "absent_user"), 401, "invalid_credentials");
  ExpectError(Login(login, std::string(255, 'x')), 401, "invalid_credentials");
  ExpectError(Login(login, "unicode_password", std::string(513, 'x')), 401, "invalid_credentials");
  const auto signed_in = Login(login, "UNICODE_PASSWORD", "  密码😀测试  x");
  ASSERT_EQ(signed_in.status, 200) << signed_in.body;
  EXPECT_EQ(signed_in.Json().size(), 2U);
  EXPECT_EQ(signed_in.Json().at("user").size(), 3U);
}

TEST(AccountHttp, ForbidsAdministratorLoginWithoutAConfiguredPassword)
{
  Session admin;
  const auto response = admin.Post("/api/admin/login", {{"password", "isolated unused administrator password"}});
  ExpectError(response, 403, "forbidden");
  EXPECT_TRUE(response.Header("Set-Cookie").empty());
}

TEST(AccountHttp, RejectsARequestWithAnOutdatedSessionHeaderWithoutRenewingTheCookie)
{
  Session previous, current;
  const auto registered = Register(previous, "session_header_owner");
  ASSERT_EQ(registered.status, 201) << registered.body;
  const auto login = Login(current, "session_header_owner");
  ASSERT_EQ(login.status, 200) << login.body;
  const auto old_session = registered.Json().at("session_id").get<std::string>();
  const auto current_session = login.Json().at("session_id").get<std::string>();
  ASSERT_NE(old_session, current_session);
  const auto cookie = login.Header("Set-Cookie");
  ASSERT_FALSE(cookie.empty());
  const auto credentials = "Cookie: " + cookie.substr(0, cookie.find(';'));

  const auto stale = Request("GET", "/api/auth/me", std::nullopt,
                             {credentials, "X-Chat-Session: " + old_session});
  ExpectError(stale, 409, "session_changed");
  EXPECT_TRUE(stale.Header("Set-Cookie").empty());

  const auto accepted = Request("GET", "/api/auth/me", std::nullopt,
                                {credentials, "X-Chat-Session: " + current_session});
  ASSERT_EQ(accepted.status, 200) << accepted.body;
  EXPECT_EQ(accepted.Json().at("session_id"), current_session);
  EXPECT_FALSE(accepted.Header("Set-Cookie").empty());
}

TEST(AccountHttp, PasswordVerificationRechecksAnAccountRemovedAfterAuthentication)
{
  const auto config = FixtureConfig();
  db::MySql mysql(config.mysql);
  db::Redis redis(config.redis);
  auth::Auth service(mysql, redis, config.auth);
  const auto registered = service.Register("removed_during_verification", password, std::nullopt, "", "", {});
  const auto *account = std::get_if<auth::Registration>(&registered);
  ASSERT_NE(account, nullptr);
  const auto *ticket = std::get_if<auth::SessionTicket>(&account->session);
  ASSERT_NE(ticket, nullptr);
  const auto authenticated = service.Authenticate(ticket->token);
  const auto *context = std::get_if<auth::AuthContext>(&authenticated);
  ASSERT_NE(context, nullptr);
  const auto user = service.Get(*context);
  ASSERT_TRUE(std::holds_alternative<auth::User>(user));

  auto connection = db::Take(mysql.Acquire());
  EXPECT_EQ(db::Take(connection.Execute("DELETE FROM users WHERE id=? AND username=?",
                                       {context->user_id, "removed_during_verification"})).affected_rows, 1u);
  const auto missing = service.Get(*context);
  const auto *missing_user = std::get_if<auth::Error>(&missing);
  ASSERT_NE(missing_user, nullptr);
  EXPECT_EQ(missing_user->code, auth::ErrorCode::Unauthenticated);
  const auto verified = service.VerifyPassword(*context, password);
  const auto *error = std::get_if<auth::Error>(&verified);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->code, auth::ErrorCode::Unauthenticated);
}

TEST(AccountHttp, RenamingAnAccountUpdatesLoginWithoutRevokingDevices)
{
  Session owner, second, independent;
  const auto registered = Register(owner, "profile_previous");
  ASSERT_EQ(registered.status, 201);
  const auto login = Login(second, "profile_previous");
  ASSERT_EQ(login.status, 200);
  ASSERT_EQ(Register(independent, "profile_occupied").status, 201);

  const std::string update = "/api/auth/username";
  constexpr auto me = "/api/auth/me";
  ExpectError(owner.Post(update, {{"username", "9invalid"}}), 400, "invalid_request");
  ExpectError(owner.Post(update, {{"username", "PROFILE_OCCUPIED"}}), 409, "conflict");
  EXPECT_EQ(owner.Get(me).Json().at("user"), registered.Json().at("user"));

  const auto renamed = owner.Post(update, {{"username", "PROFILE_RENAMED"}});
  ASSERT_EQ(renamed.status, 200) << renamed.body;
  const auto renamed_user = renamed.Json().at("user");
  EXPECT_EQ(renamed_user.at("username"), "profile_renamed");
  EXPECT_EQ(renamed_user.at("id"), registered.Json().at("user").at("id"));
  const auto original_session = owner.Get(me).Json();
  const auto second_session = second.Get(me).Json();
  EXPECT_EQ(original_session.at("user"), renamed_user);
  EXPECT_EQ(original_session.at("session_id"), registered.Json().at("session_id"));
  EXPECT_EQ(second_session.at("user"), renamed_user);
  EXPECT_EQ(second_session.at("session_id"), login.Json().at("session_id"));
  EXPECT_EQ(independent.Get(me).Json().at("user").at("username"), "profile_occupied");
  Session new_device;
  ExpectError(Login(new_device, "profile_previous"), 401, "invalid_credentials");
  EXPECT_EQ(Login(new_device, "profile_renamed").status, 200);
}

TEST(AccountHttp, RevokesOnlyTheRequestedAccountAndDevices)
{
  Session owner, other_device, outside;
  const auto registered = Register(owner, "device_owner");
  ASSERT_EQ(registered.status, 201);
  const auto other_login = Login(other_device, "device_owner");
  ASSERT_EQ(other_login.status, 200);
  const auto unrelated = Register(outside, "separate_account");
  ASSERT_EQ(unrelated.status, 201);
  const auto current_id = registered.Json().at("session_id");
  const auto second_id = other_login.Json().at("session_id");
  const auto unrelated_id = unrelated.Json().at("session_id");

  std::set<json> listed;
  std::string cursor = "0";
  for (int page = 0; page < 20; ++page)
  {
    const auto response = owner.Get("/api/auth/sessions?cursor=" + cursor);
    ASSERT_EQ(response.status, 200) << response.body;
    const auto result = response.Json();
    for (const auto &item : result.at("items"))
    {
      listed.insert(item.at("id"));
      EXPECT_EQ(item.at("current"), item.at("id") == current_id);
      ASSERT_TRUE(item.at("created_at").is_number_integer());
      ASSERT_TRUE(item.at("last_active_at").is_number_integer());
      ASSERT_TRUE(item.at("expires_at").is_number_integer());
      EXPECT_LE(item.at("created_at").get<std::int64_t>(), item.at("last_active_at").get<std::int64_t>());
      EXPECT_LT(item.at("last_active_at").get<std::int64_t>(), item.at("expires_at").get<std::int64_t>());
      EXPECT_FALSE(item.contains("token"));
    }
    cursor = result.at("next_cursor").get<std::string>();
    if (cursor == "0")
      break;
  }
  EXPECT_EQ(cursor, "0");
  EXPECT_EQ(listed, (std::set<json>{current_id, second_id}));
  ExpectError(owner.Post("/api/auth/sessions/revoke", {{"session_id", "malformed session"}}), 400, "invalid_request");
  ExpectError(owner.Post("/api/auth/sessions/revoke", {{"session_id", unrelated_id}}), 404, "not_found");
  ASSERT_EQ(owner.Post("/api/auth/sessions/revoke", {{"session_id", second_id}}).status, 200);
  ExpectError(owner.Post("/api/auth/sessions/revoke", {{"session_id", second_id}}), 404, "not_found");
  ExpectError(other_device.Get("/api/auth/me"), 401, "unauthenticated");
  EXPECT_EQ(owner.Get("/api/auth/me").status, 200);
  EXPECT_EQ(outside.Get("/api/auth/me").status, 200);
  ASSERT_EQ(Login(other_device, "device_owner").status, 200);

  const auto logout = owner.Post("/api/auth/logout", json::object());
  ASSERT_EQ(logout.status, 200);
  EXPECT_TRUE(logout.Header("Set-Cookie").empty());
  ExpectError(owner.Get("/api/auth/me"), 401, "unauthenticated");
  EXPECT_EQ(other_device.Get("/api/auth/me").status, 200);
  ASSERT_EQ(Login(owner, "device_owner").status, 200);
  ASSERT_EQ(owner.Post("/api/auth/logout/all", json::object()).status, 200);
  ExpectError(owner.Get("/api/auth/me"), 401, "unauthenticated");
  ExpectError(other_device.Get("/api/auth/me"), 401, "unauthenticated");
  EXPECT_EQ(outside.Get("/api/auth/me").status, 200);
  EXPECT_EQ(Login(owner, "device_owner").status, 200);
  const auto self = owner.Get("/api/auth/me").Json().at("session_id");
  ASSERT_EQ(owner.Post("/api/auth/sessions/revoke", {{"session_id", self}}).status, 200);
  ExpectError(owner.Get("/api/auth/me"), 401, "unauthenticated");
}

TEST(AccountHttp, PasswordChangeInvalidatesAllSessionsAndVerificationIsDeviceScoped)
{
  Session owner, other;
  ASSERT_EQ(Register(owner, "changing_password").status, 201);
  ASSERT_EQ(Login(other, "changing_password").status, 200);
  ExpectError(owner.Post("/api/auth/email/unbind", json::object()), 403, "reauthentication_required");
  ExpectError(owner.Post("/api/auth/password/verify", {{"password", std::string(513, 'x')}}),
              401, "invalid_credentials");
  const auto verified = owner.Post("/api/auth/password/verify", {{"password", password}});
  ASSERT_EQ(verified.status, 200) << verified.body;
  EXPECT_GT(verified.Json().at("expires_in").get<int>(), 0);
  ExpectError(other.Post("/api/auth/email/unbind", json::object()), 403, "reauthentication_required");

  const std::string current_password = "password with a refreshed account hash";
  db::MySql mysql(FixtureConfig().mysql);
  auto connection = db::Take(mysql.Acquire());
  ASSERT_EQ(db::Take(connection.Execute("UPDATE users SET password_hash=? WHERE username=?",
                                        {auth::detail::PasswordHash(current_password), "changing_password"})).affected_rows, 1u);
  EXPECT_EQ(owner.Get("/api/auth/me").status, 200);
  ExpectError(owner.Post("/api/auth/email/unbind", json::object()), 403, "reauthentication_required");
  ASSERT_EQ(owner.Post("/api/auth/password/verify", {{"password", current_password}}).status, 200);

  const std::string new_password = "a newly configured password";
  ExpectError(owner.Post("/api/auth/password", {{"old_password", "wrong password"}, {"new_password", new_password}}),
              401, "invalid_credentials");
  const auto changed = owner.Post("/api/auth/password", {{"old_password", current_password}, {"new_password", new_password}});
  ASSERT_EQ(changed.status, 200) << changed.body;
  ExpectError(owner.Get("/api/auth/me"), 401, "unauthenticated");
  ExpectError(other.Get("/api/auth/me"), 401, "unauthenticated");
  ExpectError(Login(owner, "changing_password"), 401, "invalid_credentials");
  EXPECT_EQ(Login(owner, "changing_password", new_password).status, 200);
  ExpectError(owner.Post("/api/auth/email/unbind", json::object()), 403, "reauthentication_required");
}

TEST(ChatHttp, ConversationRequestsRespectOwnershipAndInputBoundaries)
{
  Session owner, outside, anonymous;
  ASSERT_EQ(Register(owner, "conversation_owner").status, 201);
  ASSERT_EQ(Register(outside, "conversation_outside").status, 201);
  ExpectError(anonymous.Get("/api/models"), 401, "unauthenticated");
  ExpectError(anonymous.Get("/api/conversations"), 401, "unauthenticated");
  const auto models = owner.Get("/api/models");
  ASSERT_EQ(models.status, 200);
  EXPECT_EQ(models.Json(), json({{"models", {{{"provider", "local-test"}, {"model", "fixture"}}}}}));

  ExpectError(owner.Post("/api/conversations", {{"title", ""}}), 400, "invalid_request");
  ExpectError(owner.Post("/api/conversations", {{"title", std::string(257, 'a')}}), 400, "invalid_request");
  auto created = owner.Post("/api/conversations", {{"title", std::string(256, 'a')}});
  ASSERT_EQ(created.status, 201) << created.body;
  const auto id = created.Json().at("conversation").at("id").get<std::string>();
  ExpectError(outside.Get("/api/conversation?id=" + id), 404, "not_found");
  ExpectError(outside.Post("/api/conversation/delete", {{"conversation_id", id}}), 404, "not_found");
  ExpectError(outside.Post("/api/conversation/rename", {{"conversation_id", id}, {"title", "hidden"}}),
              404, "not_found");
  ExpectError(outside.Get("/api/conversation/messages?conversation_id=" + id), 404, "not_found");
  ExpectError(outside.Get("/api/conversation/context?conversation_id=" + id + "&last_message_id=1"),
              404, "not_found");
  ExpectError(outside.Post("/api/chat", {{"conversation_id", id}, {"request_id", "unowned"},
      {"provider", "local-test"}, {"model", "fixture"}, {"content", "unowned prompt"}}), 404, "not_found");
  ExpectError(owner.Get("/api/conversations?limit=101"), 400, "invalid_request");
  ExpectError(owner.Get("/api/conversation/messages?limit=501&conversation_id=" + id), 400, "invalid_request");
  ExpectError(owner.Get("/api/conversation?id=0"), 400, "invalid_request");
  ExpectError(owner.Get("/api/conversation?id=" + id + "&id=" + id), 400, "invalid_request");
  const std::string title = R"(Title 'literal' \ SELECT 'fixture')";
  ASSERT_EQ(owner.Post("/api/conversation/rename", {{"conversation_id", id}, {"title", title}}).status, 200);
  EXPECT_EQ(owner.Get("/api/conversation?id=" + id).Json().at("conversation").at("title"), title);
  ExpectError(outside.Get("/api/conversation?id=" + id), 404, "not_found");
  ASSERT_EQ(owner.Post("/api/conversation/delete", {{"conversation_id", id}}).status, 200);
  ExpectError(owner.Get("/api/conversation?id=" + id), 404, "not_found");
}

TEST(ChatHttp, ListsOnlyOwnedConversationsAndUsesTheIdToBreakCursorTies)
{
  Session owner, outsider;
  ASSERT_EQ(Register(owner, "cursor_list_owner").status, 201);
  ASSERT_EQ(Register(outsider, "cursor_list_outsider").status, 201);

  const std::string list = "/api/conversations";
  const auto create = [&](const Session &client, const char *title) {
    const auto response = client.Post(list, {{"title", title}});
    EXPECT_EQ(response.status, 201) << response.body;
    return response.Json().at("conversation").at("id").get<std::string>();
  };
  const auto first = create(owner, "山茶 + 100%_Plan");
  const auto second = create(owner, "方案 + 100ab");
  const auto old = create(owner, "会议纪要 · 山茶计划");
  create(outsider, "其他账号的山茶计划");

  db::MySql mysql(FixtureConfig().mysql);
  auto connection = db::Take(mysql.Acquire());
  constexpr std::int64_t tie_timestamp = 1710000000000LL;
  const auto set_time = [&](const std::string &id, std::int64_t time) {
    db::Take(connection.Execute("UPDATE conversations SET updated_at=? WHERE id=?",
                               {time, static_cast<std::uint64_t>(std::stoull(id))}));
  };
  set_time(first, tie_timestamp);
  set_time(second, tie_timestamp);
  set_time(old, tie_timestamp - 1);

  const auto check_pages = [&](const std::string &query, const std::vector<std::string> &ids) {
    const auto start = list + "?limit=1" + query;
    auto path = start;
    for (std::size_t index = 0; index < ids.size(); ++index)
    {
      const auto response = owner.Get(path);
      ASSERT_EQ(response.status, 200) << response.body;
      const auto page = response.Json();
      ASSERT_EQ(page.at("items").size(), 1U);
      EXPECT_EQ(page.at("items").front().at("id"), ids[index]);
      const auto &next = page.at("next");
      if (index + 1 == ids.size())
      {
        EXPECT_TRUE(next.is_null());
        break;
      }
      ASSERT_TRUE(next.is_object());
      EXPECT_EQ(next.at("before_id"), ids[index]);
      EXPECT_EQ(next.at("before_updated_at"), std::to_string(tie_timestamp));
      path = start + "&before_updated_at=" + next.at("before_updated_at").get<std::string>() +
          "&before_id=" + next.at("before_id").get<std::string>();
    }
  };
  check_pages("", {second, first, old});
  check_pages("&q=%E5%B1%B1%E8%8C%B6", {first, old});

  ExpectError(owner.Get(list + "?before_id=" + first), 400, "invalid_request");
  ExpectError(owner.Get(list + "?before_updated_at=" + std::to_string(tie_timestamp)), 400, "invalid_request");

  const auto literal = owner.Get(list + "?q=+%2B+100%25_").Json().at("items");
  ASSERT_EQ(literal.size(), 1u);
  EXPECT_EQ(literal.front().at("id"), first);
  EXPECT_EQ(owner.Get(list + "?q=PLAN").Json().at("items").size(), 1u);
  EXPECT_TRUE(owner.Get(list + "?q=missing").Json().at("items").empty());
  EXPECT_EQ(owner.Get(list + "?q=").Json(), owner.Get(list).Json());
  for (const auto &invalid : {"%Z1", "%E5", "1&q=2"})
    ExpectError(owner.Get(list + "?q=" + invalid), 400, "invalid_request");
  ExpectError(owner.Get(list + "?q=" + std::string(257, 'x')), 400, "invalid_request");
}

TEST(ChatHttp, RejectsChatActionAndFieldBoundariesBeforeGeneration)
{
  Session owner;
  ASSERT_EQ(Register(owner, "chat_input_owner").status, 201);
  const auto created = owner.Post("/api/conversations", {{"title", "validation"}});
  ASSERT_EQ(created.status, 201);
  const auto id = created.Json().at("conversation").at("id");
  const json valid{{"conversation_id", id}, {"request_id", std::string(80, 'a')},
                   {"provider", "local-test"}, {"model", "fixture"}, {"stream", false}, {"content", "valid"}};

  for (const auto &[field, bad] : std::vector<std::pair<std::string, json>>{
           {"request_id", ""}, {"request_id", "with spaces"}, {"request_id", std::string(81, 'a')},
           {"content", ""}, {"content", " \t\n"}, {"content", std::string(80001, 'a')},
           {"conversation_id", 1}, {"conversation_id", "0"}, {"model", "missing"},
           {"provider", "missing"}, {"stream", "false"}})
  {
    SCOPED_TRACE(field);
    auto body = valid;
    body[field] = bad;
    ExpectError(owner.Post("/api/chat", body), 400, "invalid_request");
  }
  auto empty_files = valid;
  empty_files["attachments"] = json::array();
  EXPECT_EQ(owner.Post("/api/chat", empty_files).Json().at("error"), "每条消息可发送一至四个附件。");
  for (const auto &field : {"stream", "model", "reasoning_effort"})
  {
    SCOPED_TRACE(field);
    auto body = empty_files;
    body[field] = "invalid";
    const auto response = owner.Post("/api/chat", body);
    ExpectError(response, 400, "invalid_request");
    EXPECT_EQ(response.Json().at("error"), "请求参数无效。");
  }
  auto ambiguous = valid;
  ambiguous["regenerate_message_id"] = "1";
  ExpectError(owner.Post("/api/chat", ambiguous), 400, "invalid_request");
  ambiguous.erase("content");
  ambiguous.erase("regenerate_message_id");
  ExpectError(owner.Post("/api/chat", ambiguous), 400, "invalid_request");
  ambiguous["continue_message_id"] = "1";
  ExpectError(owner.Post("/api/chat", ambiguous), 400, "invalid_request");
  ambiguous["continue_from"] = "stale";
  ExpectError(owner.Post("/api/chat", ambiguous), 400, "invalid_request");
  ambiguous.erase("provider");
  ExpectError(owner.Post("/api/chat", ambiguous), 400, "invalid_request");
  ambiguous.erase("model");
  ambiguous["reasoning_effort"] = "high";
  ExpectError(owner.Post("/api/chat", ambiguous), 400, "invalid_request");

  for (const auto &request_id : {std::string{}, std::string{"with spaces"}, std::string(81, 'a')})
  {
    SCOPED_TRACE(request_id);
    ExpectError(owner.Post("/api/chat/stop", {{"conversation_id", id}, {"request_id", request_id}}),
                400, "invalid_request");
  }
  ExpectError(owner.Post("/api/chat/stop", {{"conversation_id", id}, {"request_id", valid.at("request_id")}}),
              404, "not_found");

  const auto view = owner.Get("/api/conversation?id=" + id.get<std::string>()).Json();
  EXPECT_TRUE(view.at("messages").empty());
  EXPECT_TRUE(view.at("conversation").at("active_message_id").is_null());
}

TEST(ApiHttp, ValidatesBrowserRequestGuardsAndRejectsUnknownFields)
{
  const auto missing_guard = Request("POST", "/api/auth/login", "{}",
                                     {"Content-Type: application/json"});
  ExpectError(missing_guard, 403, "csrf_rejected");
  ExpectError(Request("POST", "/api/auth/login", "{}", {"X-Chat-Request: 1", "Content-Type: text/plain"}),
              403, "csrf_rejected");
  ExpectError(Request("OPTIONS", "/api/auth/login", std::nullopt, {"Origin: https://outside.example"}),
              403, "origin_rejected");
  const auto ready = Request("OPTIONS", "/api/auth/login", std::nullopt,
                             {"Origin: https://chat.example", "Sec-Fetch-Site: same-origin"});
  ASSERT_EQ(ready.status, 204);
  EXPECT_EQ(ready.Header("Access-Control-Allow-Origin"), "https://chat.example");
  EXPECT_EQ(ready.Header("Access-Control-Allow-Credentials"), "true");
  const auto allowed = Request("OPTIONS", "/api/auth/login", std::nullopt,
                               {"Origin: https://allowed.example.test"});
  ASSERT_EQ(allowed.status, 204);
  EXPECT_EQ(allowed.Header("Access-Control-Allow-Origin"), "https://allowed.example.test");
  EXPECT_EQ(allowed.Header("Access-Control-Allow-Methods"), "GET, POST, OPTIONS");
  EXPECT_NE(allowed.Header("Access-Control-Allow-Headers").find("X-Chat-Request"), std::string::npos);

  Session client;
  for (const auto &body : {json::array(), json{{"identifier", 2}, {"password", "whatever"}},
                           json{{"ignored", "field"}}, json::object()})
    ExpectError(client.Post("/api/auth/login", body), 400, "invalid_request");
  const auto public_config = client.Get("/api/auth/config");
  EXPECT_EQ(public_config.Header("Cache-Control"), "no-store");
  EXPECT_EQ(client.Get("/config.json").status, 404);
}

TEST(MultiInstanceHttp, ObservesSharedHistoryAndDeviceRevocation)
{
  const char *position = std::getenv("CHAT_TEST_PEER_PORT");
  ASSERT_NE(position, nullptr);
  const auto peer_port = static_cast<std::uint16_t>(std::stoul(position));
  const char *primary_position = std::getenv("CHAT_TEST_PORT");
  ASSERT_NE(primary_position, nullptr);
  ASSERT_NE(peer_port, std::stoul(primary_position));
  Session primary, peer(peer_port);
  const auto registered = Register(primary, "multi_instance_owner");
  ASSERT_EQ(registered.status, 201);
  peer.SaveCookie(registered);
  EXPECT_EQ(peer.Get("/api/auth/me").Json().at("session_id"), registered.Json().at("session_id"));
  const auto created = primary.Post("/api/conversations", {{"title", "shared conversation"}});
  ASSERT_EQ(created.status, 201);
  const auto id = created.Json().at("conversation").at("id").get<std::string>();
  EXPECT_EQ(peer.Get("/api/conversation?id=" + id).Json().at("conversation"), created.Json().at("conversation"));

  Session second_device(peer_port);
  ASSERT_EQ(Login(second_device, "multi_instance_owner").status, 200);
  ASSERT_EQ(second_device.Post("/api/auth/logout/all", json::object()).status, 200);
  ExpectError(primary.Get("/api/auth/me"), 401, "unauthenticated");
  ExpectError(peer.Get("/api/auth/me"), 401, "unauthenticated");
  ExpectError(second_device.Get("/api/auth/me"), 401, "unauthenticated");
}

TEST(IdleSessionHttp, RefreshesActiveSessionsAndOmitsExpiredDevices)
{
  using namespace std::chrono_literals;
  Session active, idle;
  ASSERT_EQ(Register(active, "idle_session_owner").status, 201);
  const auto stale = Login(idle, "idle_session_owner");
  ASSERT_EQ(stale.status, 200);
  for (int i = 0; i < 5; ++i)
  {
    std::this_thread::sleep_for(550ms);
    ASSERT_EQ(active.Get("/api/auth/me").status, 200);
  }
  ExpectError(idle.Get("/api/auth/me"), 401, "unauthenticated");
  const auto devices = active.Get("/api/auth/sessions").Json().at("items");
  ASSERT_EQ(devices.size(), 1U);
  EXPECT_NE(devices.at(0).at("id"), stale.Json().at("session_id"));
}

TEST(LoginWindowHttp, AllowsSignInOnceTheCaseInsensitiveWindowExpires)
{
  using namespace std::chrono_literals;
  Session owner, caller;
  ASSERT_EQ(Register(owner, "login_window_owner").status, 201);
  ExpectError(Login(caller, "login_window_owner", "incorrect password"), 401, "invalid_credentials");
  ExpectError(Login(caller, "LOGIN_WINDOW_OWNER", "incorrect password"), 401, "invalid_credentials");
  const auto denied = Login(caller, "Login_Window_Owner");
  ASSERT_EQ(denied.status, 429) << denied.body;
  EXPECT_EQ(denied.Json().at("code"), "rate_limited");
  const auto delay = std::stoi(denied.Header("Retry-After"));
  ASSERT_GE(delay, 1);
  ASSERT_LE(delay, 3);
  std::this_thread::sleep_for(std::chrono::seconds(delay) + 100ms);
  EXPECT_EQ(Login(caller, "login_window_owner").status, 200);
}
} // namespace
