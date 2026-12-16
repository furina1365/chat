#include "auth_http_client.hpp"
#include "../support/streaming_http_client.hpp"
#include "ServerConfig.hpp"
#include "ai/ModelManager.hpp"
#include "attachments/Store.hpp"
#include "generation/Generation.hpp"
#include "storage/Root.hpp"
#include "auth/Auth.hpp"
#include "core/src/ChatRoutes.hpp"
#include "db/MySql.hpp"
#include "db/Redis.hpp"
#include "history/History.hpp"
#include "http/HttpRouter.hpp"
#include "quota/Ledger.hpp"
#include "support/http_response_test_peer.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using chat::test::AuthClient;
using chat::test::CookieValue;
using chat::test::ExpectAuthStatus;
using chat::test::RequestUrl;
using chat::test::Response;
using chat::test::SseReader;
using chat::test::StreamingHttpConnection;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto required = "chat_credential_required";
using Event = std::pair<std::string, Json>;

std::string Env(const char *name)
{
  const char *value = std::getenv(name);
  if (!value)
    throw std::runtime_error(std::string("missing credential fixture environment: ") + name);
  return value;
}

void ExpectCode(const Response &response, long status, const std::string &code)
{
  ASSERT_EQ(response.status, status) << response.body;
  EXPECT_EQ(response.Json().at("code"), code);
}

class Stream
{
public:
  Stream(std::uint16_t port, const std::string &cookie, const Json &body) : peer_(port, 6)
  {
    peer_.SendChat(cookie, body);
    reader_ = std::make_unique<SseReader>(peer_);
  }

  std::optional<Event> Next()
  {
    while (const auto frame = reader_->Next())
    {
      if (const auto event = frame->find("event"); event != frame->end())
        return Event{event->second, Json::parse(frame->at("data"))};
    }
    return std::nullopt;
  }

  std::vector<Event> Remaining()
  {
    std::vector<Event> events;
    while (auto event = Next())
      events.push_back(std::move(*event));
    return events;
  }

  Event Terminal()
  {
    const auto remaining = Remaining();
    if (remaining.empty())
      throw std::runtime_error("credential test did not receive terminal SSE event");
    return remaining.back();
  }

private:
  StreamingHttpConnection peer_;
  std::unique_ptr<SseReader> reader_;
};

class ChatCredential : public testing::Test
{
protected:
  void SetUp() override
  {
    password_ = Env("CHAT_TEST_USER_PASSWORD");
    admin_password_ = Env("CHAT_TEST_ADMIN_PASSWORD");
    site_key_ = Env("CHAT_TEST_SITE_KEY");
    control_ = "http://127.0.0.1:" + Env("CHAT_TEST_CREDENTIAL_FIXTURE_PORT") + "/fixture";
  }

  Json Control(const char *action, Json body = Json::object()) const
  {
    body["action"] = action;
    const auto result = RequestUrl("POST", control_, body.dump(), {"Content-Type: application/json"}, 7000);
    if (result.status != 200)
      throw std::runtime_error("credential control " + std::string(action) + ": " + result.body);
    return result.Json();
  }

  AuthClient Start(const Json &options = Json::object())
  {
    port_ = Control("start", {{"options", options}}).get<std::uint16_t>();
    return AuthClient(port_);
  }

  AuthClient Restart(const Json &options)
  {
    port_ = Control("restart", {{"options", options}}).get<std::uint16_t>();
    return AuthClient(port_);
  }

  AuthClient Tab(const std::string &cookie = {}) const
  {
    AuthClient client(port_);
    client.cookie = cookie;
    return client;
  }

  std::string SignIn(AuthClient &client, const std::optional<std::string> &account = std::nullopt) const
  {
    const auto username = account.value_or("chat_proof_" + crypto::Random(8));
    if (!account)
      ExpectAuthStatus(client.Register(username, password_, true), 201);
    const auto response = client.Login(username, password_, "login-" + crypto::Random(16));
    ExpectAuthStatus(response, 200);
    client.cookie = CookieValue(response.Header("Set-Cookie"));
    EXPECT_FALSE(client.cookie.empty());
    return username;
  }

  Response AdminLogin(const AuthClient &client, const std::optional<std::string> &token = std::nullopt) const
  {
    Json body{{"password", admin_password_}};
    if (token)
      body["turnstile_token"] = *token;
    return client.Post("/api/admin/login", body);
  }

  void ExpectRegistered(AuthClient &client, const Response &registration, const std::string &username) const
  {
    ASSERT_EQ(registration.status, 201) << registration.body;
    const auto result = registration.Json();
    EXPECT_EQ(result.at("user").at("username"), username);
    EXPECT_TRUE(result.at("user").at("email").is_null());
    EXPECT_EQ(result.at("email_delivery"), "not_requested");
    const auto cookie = registration.Header("Set-Cookie");
    EXPECT_FALSE(cookie.empty());
    for (const auto *flag : {"HttpOnly", "SameSite=Lax", "Path=/"})
      EXPECT_NE(cookie.find(flag), std::string::npos);
    client.cookie = CookieValue(cookie);
    const auto session = client.Get("/api/auth/me");
    ASSERT_EQ(session.status, 200);
    EXPECT_EQ(session.Json(), (Json{{"user", result.at("user")}, {"session_id", result.at("session_id")}}));
  }

  Response Issue(const AuthClient &client, const std::string &token = crypto::Random(16)) const
  { return client.Post("/api/auth/chat-credential", {{"turnstile_token", token}}); }

  void Reject(const AuthClient &client, const Json &body, long status = 403, const char *code = required) const
  { ExpectCode(client.Post("/api/chat", body), status, code); }

  Json Generate(const AuthClient &client, const Json &body) const
  {
    auto response = client.Post("/api/chat", body);
    ExpectAuthStatus(response, 200);
    return response.Json();
  }

  Json ReadHistory(const AuthClient &client, const Json &request) const
  {
    const auto response = client.Get("/api/conversation?id=" + request.at("conversation_id").get<std::string>());
    ExpectAuthStatus(response, 200);
    return response.Json();
  }

  void ExpectEmptyHistory(const AuthClient &client, const Json &request) const
  {
    const auto history = ReadHistory(client, request);
    EXPECT_TRUE(history.at("conversation").at("active_message_id").is_null());
    EXPECT_TRUE(history.at("messages").empty());
  }

  int Calls(const char *name) const { return Control("calls").value(name, 0); }

  int Total(const char *action) const
  {
    int total = 0;
    for (const auto &count : Control(action))
      total += count.get<int>();
    return total;
  }

  Json Regenerate(const Json &request, const Json &reply) const
  {
    auto result = request;
    result.erase("content");
    result["request_id"] = crypto::Random(16);
    result["regenerate_message_id"] = reply.at("user_message_id");
    return result;
  }

  Json Continue(const Json &request, const Json &reply, bool stream = false) const
  {
    return {{"conversation_id", request.at("conversation_id")}, {"request_id", crypto::Random(16)},
            {"stream", stream}, {"continue_message_id", reply.at("assistant_message_id")},
            {"continue_from", request.at("request_id")}};
  }

  bool WaitForModel(const char *name) const
  { return Control("wait_model", {{"name", name}}).get<bool>(); }

  void ReleaseModel(const char *name) const
  { Control("release_model", {{"name", name}}); }

  std::uint16_t port_{};
  std::string password_, admin_password_, site_key_;

private:
  std::string control_;
};

TEST_F(ChatCredential, RejectsObsoleteIndependentTurnstileSwitch)
{
  for (const bool old : {false, true})
  {
    const auto attempt = Control("start", {{"options", {{"legacy", old}}}});
    EXPECT_EQ(attempt.at("status"), 1);
    EXPECT_NE(attempt.at("output").get<std::string>().find(
        "Remove auth.turnstile.chat.enabled and set auth.turnstile.enabled"), std::string::npos);
  }
}

TEST_F(ChatCredential, DefaultGrantIsSharedAcrossTabsAndReplayIsFree)
{
  auto client = Start({{"default_grant", true}});
  const auto public_config = client.Get("/api/auth/config");
  ASSERT_EQ(public_config.status, 200);
  EXPECT_EQ(public_config.Json().at("turnstile"), (Json{{"enabled", true}, {"site_key", site_key_}}));
  ExpectCode(Issue(client, "without-login"), 401, "unauthenticated");
  EXPECT_EQ(Control("tokens").value("without-login", 0), 0);
  SignIn(client);
  const auto request = client.Question("first-admission");
  const auto reply = Generate(Tab(client.cookie), request);
  EXPECT_EQ(Generate(client, request), reply);
  EXPECT_EQ(Calls("first-admission"), 1);
  EXPECT_EQ(Total("tokens"), 2);
  const auto granted = Issue(client);
  ASSERT_EQ(granted.status, 200) << granted.body;
  const auto credential = granted.Json();
  EXPECT_GE(credential.at("expires_in").get<int>(), 1790);
  EXPECT_LE(credential.at("expires_in").get<int>(), 1800);
  EXPECT_EQ(credential.at("max_generations"), 10);
}

TEST_F(ChatCredential, UpgradeRetainsSessionsAndHistoryButRequiresANewGrant)
{
  auto before = Start({{"enabled", false}, {"admin", true}});
  SignIn(before);
  const auto original_session = before.Get("/api/auth/me");
  ASSERT_EQ(original_session.status, 200);
  const auto session = original_session.Json();
  const auto original_admin = AdminLogin(before);
  ASSERT_EQ(original_admin.status, 200);
  const auto admin_cookie = CookieValue(original_admin.Header("Set-Cookie"));
  const auto original = before.Question("pre-upgrade-generation");
  const auto reply = Generate(before, original);

  const std::string old_token(64, 'a');
  EXPECT_EQ(Control("seed_legacy_grant", {{"digest", crypto::Hash(old_token)}, {"session", session.at("session_id")}}),
            "OK");
  auto tab = Restart({{"enabled", true}});
  tab.cookie = before.cookie + "; " + admin_cookie;
  EXPECT_EQ(tab.Get("/api/auth/me").Json(), session);
  ExpectAuthStatus(tab.Get("/api/admin/me"), 200);
  ReadHistory(tab, original);
  EXPECT_EQ(Generate(tab, original), reply);
  EXPECT_EQ(Calls("pre-upgrade-generation"), 1);

  const auto request = tab.Question("post-upgrade-generation");
  auto with_legacy_token = request;
  with_legacy_token["chat_credential"] = old_token;
  Reject(tab, with_legacy_token, 400, "invalid_request");
  Reject(tab, request);
  ExpectEmptyHistory(tab, request);
  EXPECT_TRUE(Control("tokens").empty());
  EXPECT_EQ(Calls("post-upgrade-generation"), 0);
  ExpectAuthStatus(Issue(tab), 200);
  Generate(tab, request);
  EXPECT_EQ(Calls("post-upgrade-generation"), 1);
  ExpectAuthStatus(tab.Post("/api/admin/logout", Json::object()), 200);
  ExpectCode(AdminLogin(tab), 403, "turnstile_failed");
  const auto successor = AdminLogin(tab, "admin_login-after-upgrade");
  ASSERT_EQ(successor.status, 200);
  EXPECT_NE(CookieValue(successor.Header("Set-Cookie")), admin_cookie);
  EXPECT_EQ(tab.Get("/api/auth/me").Json(), session);
}

TEST_F(ChatCredential, GlobalSwitchControlsAllChallengesIndependentlyOfRegistration)
{
  for (const bool enabled : {false, true})
  {
    SCOPED_TRACE(enabled);
    auto client = Start({{"enabled", enabled}, {"uses", 1}, {"admin", true}});
    const auto before = Control("tokens");
    const auto public_config = client.Get("/api/auth/config");
    ASSERT_EQ(public_config.status, 200);
    EXPECT_EQ(public_config.Json(),
              (Json{{"registration_enabled", true}, {"turnstile", {{"enabled", enabled}, {"site_key", site_key_}}}}));
    const auto name = "turnstile_" + crypto::Random(7);
    Json registration{{"username", name}, {"password", password_}};
    if (enabled)
    {
      ExpectCode(client.Post("/api/auth/register", registration), 403, "turnstile_failed");
      registration["turnstile_token"] = "register-global-switch";
    }
    ExpectRegistered(client, client.Post("/api/auth/register", registration), name);
    const std::string suffix = enabled ? "True" : "False";
    Generate(client, client.Question("registration-switch-" + suffix));
    Json login{{"identifier", name}, {"password", password_}};
    if (enabled)
    {
      ExpectCode(client.Post("/api/auth/login", login), 403, "turnstile_failed");
      ExpectCode(AdminLogin(client), 403, "turnstile_failed");
      login["turnstile_token"] = "login-global-switch";
    }
    const auto auth = client.Post("/api/auth/login", login);
    ASSERT_EQ(auth.status, 200);
    client.cookie = CookieValue(auth.Header("Set-Cookie"));
    const auto admin = AdminLogin(client, enabled ? std::optional<std::string>{"admin_login-global-switch"} : std::nullopt);
    ASSERT_EQ(admin.status, 200);
    client.cookie += "; " + CookieValue(admin.Header("Set-Cookie"));
    ExpectAuthStatus(client.Get("/api/admin/me"), 200);
    Generate(client, client.Question("first-login-switch-" + suffix));
    const auto request = client.Question("second-login-switch-" + suffix);
    if (enabled)
    {
      Reject(client, request);
      ExpectCode(client.Post("/api/auth/chat-credential", Json::object()), 403, "turnstile_failed");
      const auto issued = Issue(client, "chat-global-switch");
      ASSERT_EQ(issued.status, 200);
      EXPECT_EQ(issued.Json(), (Json{{"expires_in", 30}, {"max_generations", 1}}));
    }
    else
    {
      ExpectCode(Issue(client), 403, "chat_credential_disabled");
      const auto disabled_config = LoadServerConfig(Env("CHAT_TEST_CREDENTIAL_CONFIG").c_str());
      db::MySql mysql(disabled_config.mysql);
      db::Redis redis(disabled_config.redis);
      auth::Auth service(mysql, redis, disabled_config.auth);
      EXPECT_FALSE(service.ChatCredentialEnabled());
      EXPECT_TRUE(std::holds_alternative<std::monostate>(service.CheckChatCredential({}, {})));
      EXPECT_TRUE(std::holds_alternative<std::monostate>(service.AdmitChat({}, {})));
    }
    Generate(client, request);

    auto expected = before;
    if (enabled)
    {
      for (const auto *action : {"register", "login", "admin_login", "chat"})
        expected[std::string(action) + "-global-switch"] = 1;
    }
    EXPECT_EQ(Control("tokens"), expected);

    auto registration_closed = Restart({{"registration_enabled", false}});
    const auto config = registration_closed.Get("/api/auth/config");
    ASSERT_EQ(config.status, 200);
    EXPECT_EQ(config.Json().at("registration_enabled"), false);
    EXPECT_EQ(config.Json().at("turnstile").at("enabled"), enabled);
    ExpectCode(registration_closed.Register("turnstile_" + crypto::Random(7), password_, false),
               403, "registration_closed");
  }
}

TEST_F(ChatCredential, StartupIdentifiesMalformedCredentialSettings)
{
  const auto verify = [&](const char *section, const char *field, const Json &value, const std::string &prefix) {
    SCOPED_TRACE(testing::Message() << field << ": " << value.dump());
    const auto attempt = Control("start", {{"options", {{"invalid_config", {section, field, value}}}}});
    EXPECT_EQ(attempt.at("status"), 1);
    EXPECT_NE(attempt.at("output").get<std::string>().find(prefix + field), std::string::npos);
  };
  for (const auto *field : {"credential_ttl_seconds", "credential_max_generations"})
    for (const auto &value : {Json(0), Json(-1), Json(1.5), Json("1")})
      verify("chat", field, value, "auth.turnstile.chat.");
  for (const auto &[field, value] : {std::pair{"site_key", Json("")}, std::pair{"secret_key", Json("")},
                                  std::pair{"expected_hostnames", Json::array()}, std::pair{"timeout_ms", Json(0)}})
    verify("turnstile", field, value, "auth.turnstile.");
}

TEST_F(ChatCredential, GrantSigningRenewalAndRevocationAreSessionBound)
{
  auto client = Start({{"uses", 2}});
  const auto username = SignIn(client);
  for (const auto &body : {Json::object(), Json{{"turnstile_token", 1}}, Json{{"turnstile_token", std::string(2049, 'x')}}})
    ExpectCode(client.Post("/api/auth/chat-credential", body), 403, "turnstile_failed");
  ExpectCode(Issue(client, "register-wrong-action"), 403, "turnstile_failed");
  ExpectCode(Issue(client, "invalid"), 403, "turnstile_failed");
  ExpectCode(Issue(client, "unavailable"), 503, "turnstile_unavailable");
  const auto token = "duplicate-" + crypto::Random(16);
  auto first = std::async(std::launch::async, [&] { return Issue(client, token); });
  auto second = std::async(std::launch::async, [&] { return Issue(client, token); });
  const auto first_result = first.get();
  const auto second_result = second.get();
  auto statuses = std::vector<long>{first_result.status, second_result.status};
  std::sort(statuses.begin(), statuses.end());
  EXPECT_EQ(statuses, (std::vector<long>{200, 403}));

  auto other = Tab();
  SignIn(other, username);
  Generate(other, other.Question("other-session-first"));
  Generate(other, other.Question("other-session-second"));
  const auto bound = other.Question("bound-to-session");
  Reject(other, bound);
  EXPECT_EQ(Calls("bound-to-session"), 0);
  Generate(client, bound);

  const auto another_tab = Tab(client.cookie);
  auto first_renewal = std::async(std::launch::async, [&] { return Issue(client); });
  auto other_renewal = std::async(std::launch::async, [&] { return Issue(another_tab); });
  for (const auto &renewal : {first_renewal.get(), other_renewal.get()})
  {
    ASSERT_EQ(renewal.status, 200) << renewal.body;
    const auto received = renewal.Json();
    EXPECT_EQ(received.size(), 2);
    EXPECT_TRUE(received.contains("expires_in"));
    EXPECT_TRUE(received.contains("max_generations"));
  }
  Generate(another_tab, another_tab.Question("last-shared-generation"));
  Reject(client, client.Question("shared-exhaustion"));
  ExpectAuthStatus(Issue(client), 200);
  ExpectAuthStatus(Issue(other), 200);

  auto independent = std::async(std::launch::async, [&] { return Issue(client, "slow-independent"); });
  ASSERT_EQ(Control("wait_siteverify"), true);
  ExpectAuthStatus(other.Get("/api/auth/me"), 200);
  ExpectAuthStatus(client.Get("/api/conversations"), 200);
  Generate(client, client.Question("credential-while-siteverify-busy"));
  EXPECT_EQ(independent.wait_for(0s), std::future_status::timeout);
  Control("release_siteverify");
  ASSERT_EQ(independent.wait_for(5s), std::future_status::ready);
  ExpectAuthStatus(independent.get(), 200);

  Control("reset_siteverify");
  auto revoked_grant = std::async(std::launch::async, [&] { return Issue(client, "slow-revocation"); });
  EXPECT_EQ(Control("wait_siteverify"), true);
  ExpectAuthStatus(client.Post("/api/auth/logout", Json::object()), 200);
  Control("release_siteverify");
  ASSERT_EQ(revoked_grant.wait_for(5s), std::future_status::ready);
  ExpectCode(revoked_grant.get(), 401, "unauthenticated");

  const auto revoked = other.Question("revoked");
  Reject(client, revoked, 401, "unauthenticated");
  Generate(other, revoked);
  EXPECT_EQ(Calls("revoked"), 1);
  auto replacement = Tab();
  SignIn(replacement, username);
  const auto device = other.Get("/api/auth/me");
  ASSERT_EQ(device.status, 200);
  ExpectAuthStatus(replacement.Post("/api/auth/sessions/revoke", {{"session_id", device.Json().at("session_id")}}), 200);
  Reject(other, revoked, 401, "unauthenticated");
  Generate(replacement, replacement.Question("new-session-after-revocation"));
  EXPECT_EQ(Control("redacted_log"), true);
}

TEST_F(ChatCredential, RenewalDoesNotExtendFixedExpiryOrInterruptAdmittedStream)
{
  auto client = Start({{"ttl", 3}, {"uses", 4}});
  SignIn(client);
  ExpectAuthStatus(Issue(client), 200);
  const auto issued_at = Clock::now();
  const auto original = client.Question("capped");
  const auto reply = Generate(client, original);
  auto active_request = client.Question("worker-first");
  active_request["stream"] = true;
  Stream active(port_, client.cookie, active_request);
  const auto meta = active.Next();
  const auto delta = active.Next();
  ASSERT_TRUE(meta && delta);
  EXPECT_EQ(meta->first, "meta");
  EXPECT_EQ(delta->first, "delta");

  std::this_thread::sleep_until(issued_at + 1500ms);
  const auto renewed = Issue(client);
  ASSERT_EQ(renewed.status, 200);
  EXPECT_LE(renewed.Json().at("expires_in").get<int>(), 2);
  std::this_thread::sleep_until(issued_at + 3200ms);
  const auto expired = client.Question("after-expiry");
  Reject(client, expired);
  EXPECT_EQ(Generate(client, original), reply);
  EXPECT_EQ(Calls("capped"), 1);
  ExpectAuthStatus(client.Post("/api/chat/stop", {
      {"conversation_id", active_request.at("conversation_id")}, {"request_id", active_request.at("request_id")}}), 200);
  EXPECT_EQ(active.Remaining(),
            (std::vector<Event>{{"error", {{"code", "generation_failed"}, {"error", "生成已停止。"}}}}));
  ReleaseModel("worker-first");

  const auto regenerate = Regenerate(original, reply);
  const auto continuation = Continue(original, reply);
  Reject(client, continuation);
  Reject(client, regenerate);
  EXPECT_EQ(Calls("after-expiry"), 0);
  EXPECT_EQ(Calls("continued-capped"), 0);
  ExpectAuthStatus(Issue(client), 200);
  Generate(client, expired);
  Generate(client, continuation);
  Generate(client, regenerate);
  EXPECT_EQ(Calls("after-expiry"), 1);
  EXPECT_EQ(Calls("continued-capped"), 1);
  EXPECT_EQ(Calls("capped"), 2);
}

TEST_F(ChatCredential, SimultaneousAdmissionsConsumeTheGrantExactlyOnce)
{
  auto client = Start({{"uses", 1}});
  SignIn(client);
  auto first_renewal = std::async(std::launch::async, [&] { return Issue(client); });
  auto second_renewal = std::async(std::launch::async, [&] { return Issue(client); });
  ExpectAuthStatus(first_renewal.get(), 200);
  ExpectAuthStatus(second_renewal.get(), 200);

  std::mutex mutex;
  std::condition_variable barrier;
  int ready = 0;
  constexpr int callers = 6;
  std::vector<std::future<Response>> replies;
  for (int index = 0; index < callers; ++index)
  {
    auto request = client.Question("concurrent-" + std::to_string(index));
    replies.push_back(std::async(std::launch::async, [&, request = std::move(request)] {
      {
        std::unique_lock<std::mutex> lock(mutex);
        ++ready;
        barrier.notify_all();
        if (!barrier.wait_for(lock, 5s, [&] { return ready == callers; }))
          throw std::runtime_error("concurrent credential admission barrier timed out");
      }
      return client.Post("/api/chat", request);
    }));
  }
  std::vector<long> statuses;
  for (auto &pending : replies)
  {
    const auto reply = pending.get();
    statuses.push_back(reply.status);
    if (reply.status != 200)
    {
      EXPECT_EQ(reply.Json().at("code"), required);
    }
  }
  std::sort(statuses.begin(), statuses.end());
  EXPECT_EQ(statuses, (std::vector<long>{200, 403, 403, 403, 403, 403}));
  EXPECT_EQ(Total("calls"), 1);

  ExpectAuthStatus(Issue(client), 200);
  auto body = client.Question("worker-first");
  body["stream"] = true;
  Stream active(port_, client.cookie, body);
  EXPECT_TRUE(WaitForModel("worker-first"));
  Reject(client, body, 409, "chat_request_in_progress");
  EXPECT_EQ(Calls("worker-first"), 1);
  ReleaseModel("worker-first");
  EXPECT_EQ(active.Terminal().first, "done");
  ExpectAuthStatus(Issue(client), 200);
  body["stream"] = false;
  Generate(client, body);
  Generate(client, client.Question("retained-renewal-balance"));
  Reject(client, client.Question("renewal-exhausted"));
}

TEST_F(ChatCredential, FullWorkerQueueLeavesCreditsAndHistoryUnchanged)
{
  auto client = Start({{"uses", 4}, {"server", {{"worker_threads", 1}, {"model_queue_size", 1}}}});
  const auto username = SignIn(client);
  ExpectAuthStatus(Issue(client), 200);
  const auto original = client.Question("capped");
  const auto reply = Generate(client, original);
  const auto before = ReadHistory(client, original);
  const auto regenerate = Regenerate(original, reply);
  const auto continuation = Continue(original, reply);
  auto blocked = client.Question("queue-full");
  blocked["stream"] = true;
  auto invalid_question = blocked;
  invalid_question["content"] = " ";
  Reject(client, invalid_question, 400, "invalid_request");
  auto invalid_regenerate = regenerate;
  invalid_regenerate["regenerate_message_id"] = reply.at("assistant_message_id");
  Reject(client, invalid_regenerate, 400, "invalid_request");

  auto fill = Tab();
  SignIn(fill, username);
  ExpectAuthStatus(Issue(fill), 200);
  auto running = fill.Question("worker-first");
  running["stream"] = true;
  auto queued = fill.Question("worker-queued");
  queued["stream"] = true;
  Stream active(port_, fill.cookie, running);
  EXPECT_TRUE(WaitForModel("worker-first"));
  Stream waiting(port_, fill.cookie, queued);
  for (const auto &request : {blocked, regenerate, continuation})
  {
    const auto response = client.Post("/api/chat", request);
    ExpectCode(response, 503, "unavailable");
    EXPECT_EQ(response.Json().at("reason"), "model_queue_full");
  }
  EXPECT_EQ(ReadHistory(client, original), before);
  ExpectEmptyHistory(client, blocked);
  ReleaseModel("worker-first");
  EXPECT_EQ(active.Terminal().first, "done");
  EXPECT_EQ(waiting.Terminal().first, "done");

  const auto continued = Generate(client, continuation);
  EXPECT_EQ(continued.at("assistant_message_id"), reply.at("assistant_message_id"));
  EXPECT_EQ(continued.at("reply"), "answeranswer");
  const auto regenerated = Generate(client, regenerate);
  EXPECT_EQ(regenerated.at("user_message_id"), reply.at("user_message_id"));
  EXPECT_NE(regenerated.at("assistant_message_id"), reply.at("assistant_message_id"));
  EXPECT_EQ(Stream(port_, client.cookie, blocked).Terminal().first, "done");
  Reject(client, client.Question("exhausted"));
  EXPECT_EQ(Calls("queue-full"), 1);
  EXPECT_EQ(Calls("continued-capped"), 1);
  EXPECT_EQ(Calls("exhausted"), 0);
}

TEST_F(ChatCredential, DroppedDebitReplyConsumesOnlyOneGeneration)
{
  auto client = Start({{"uses", 2}, {"redis_gate", "drop_after_debit"}});
  SignIn(client);
  ExpectAuthStatus(Issue(client), 200);

  const auto first = client.Question("debit-reply-lost");
  const auto reply = Generate(client, first);
  EXPECT_EQ(Control("forwarded_before_disconnect"), true);
  EXPECT_EQ(Control("debit_attempts"), 2);
  EXPECT_EQ(Generate(client, first), reply);
  EXPECT_EQ(Calls("debit-reply-lost"), 1);
  EXPECT_EQ(Control("debit_attempts"), 2);

  Generate(client, client.Question("remaining-generation"));
  EXPECT_EQ(Calls("remaining-generation"), 1);
  EXPECT_EQ(Control("debit_attempts"), 3);
  const auto exhausted = client.Question("no-generation-left");
  Reject(client, exhausted);
  ExpectEmptyHistory(client, exhausted);
  EXPECT_EQ(Calls("no-generation-left"), 0);
}

TEST_F(ChatCredential, LostCredentialPrecheckReplyAllowsAnExplicitRetryWithoutDebiting)
{
  auto client = Start({{"uses", 1}, {"redis_gate", "drop_after_check"}});
  SignIn(client);
  ExpectAuthStatus(Issue(client), 200);

  const auto request = client.Question("credential-check-reply-lost");
  Reject(client, request, 503, "chat_credential_unavailable");
  ASSERT_EQ(Control("forwarded_before_disconnect"), true);
  EXPECT_EQ(Control("check_attempts"), 1);
  EXPECT_EQ(Control("debit_attempts"), 0);
  EXPECT_EQ(Calls("credential-check-reply-lost"), 0);
  ExpectEmptyHistory(client, request);

  Generate(client, request);
  EXPECT_EQ(Control("check_attempts"), 2);
  EXPECT_EQ(Control("debit_attempts"), 1);
  EXPECT_EQ(Calls("credential-check-reply-lost"), 1);
  Reject(client, client.Question("credential-check-no-generation-left"));
}

TEST_F(ChatCredential, RecoversTheSameRequestAfterBothDebitRepliesAreLost)
{
  auto client = Start({{"uses", 1}, {"redis_gate", "drop_after_both_debits"}});
  SignIn(client);
  ExpectAuthStatus(Issue(client), 200);

  const auto request = client.Question("both-debit-replies-lost");
  Reject(client, request, 503, "chat_credential_unavailable");
  EXPECT_EQ(Control("debit_attempts"), 2);
  EXPECT_EQ(Control("forwarded_before_disconnect"), true);
  EXPECT_EQ(Calls("both-debit-replies-lost"), 0);
  ExpectEmptyHistory(client, request);

  Generate(client, request);
  EXPECT_EQ(Control("debit_attempts"), 3);
  EXPECT_EQ(Calls("both-debit-replies-lost"), 1);
  const auto other = client.Question("both-debit-replies-no-generation-left");
  Reject(client, other);
  EXPECT_EQ(Calls("both-debit-replies-no-generation-left"), 0);
}

TEST_F(ChatCredential, SiteQuotaMayReleaseAQueuedContinuationForRetry)
{
  auto client = Start({{"uses", 1}, {"redis_gate", "observe"},
                       {"server", {{"worker_threads", 1}, {"site_token_quota", 36}}}});
  SignIn(client);
  ExpectAuthStatus(Issue(client), 200);
  const auto original = client.Question("capped");
  const auto reply = Generate(client, original);
  const auto before = ReadHistory(client, original);
  ExpectAuthStatus(Issue(client), 200);
  auto running = client.Question("worker-first");
  running["stream"] = true;
  auto continuation = Continue(original, reply, true);
  Stream active(port_, client.cookie, running);
  EXPECT_TRUE(WaitForModel("worker-first"));
  ExpectAuthStatus(Issue(client), 200);
  Stream waiting(port_, client.cookie, continuation);
  ReleaseModel("worker-first");
  EXPECT_EQ(active.Terminal().first, "done");
  const auto error = waiting.Terminal();
  EXPECT_EQ(error.first, "error");
  EXPECT_EQ(error.second.at("code"), "site_token_quota_exceeded");
  EXPECT_EQ(ReadHistory(client, original), before);
  EXPECT_EQ(Calls("continued-capped"), 0);
  Reject(client, continuation, 429, "site_token_quota_exceeded");

  ExpectAuthStatus(Issue(client), 200);
  const auto held = client.Question("held-by-quota");
  Reject(client, held, 429, "site_token_quota_exceeded");
  EXPECT_EQ(Calls("held-by-quota"), 0);
  Control("clear_site_quota");
  const auto user = client.Get("/api/auth/me");
  ASSERT_EQ(user.status, 200);
  EXPECT_EQ(Control("clear_admission_receipt",
      {{"user", user.Json().at("user").at("id")}, {"conversation", continuation.at("conversation_id")},
       {"request_id", continuation.at("request_id")}}), "1");
  auto changed = original;
  changed["request_id"] = continuation.at("request_id");
  Reject(client, changed, 409, "conflict");
  continuation["stream"] = false;
  const auto checks_before = Control("check_attempts").get<int>();
  const auto debits_before = Control("debit_attempts").get<int>();
  Control("drop_second_check");
  Reject(client, continuation, 503, "chat_credential_unavailable");
  EXPECT_EQ(Control("check_attempts"), checks_before + 2);
  EXPECT_EQ(Control("debit_attempts"), debits_before);
  EXPECT_EQ(Control("forwarded_before_disconnect"), true);
  EXPECT_EQ(ReadHistory(client, original), before);
  EXPECT_EQ(Calls("continued-capped"), 0);

  const auto continued = Generate(client, continuation);
  EXPECT_EQ(continued.at("assistant_message_id"), reply.at("assistant_message_id"));
  EXPECT_EQ(continued.at("reply"), "answeranswer");
  Generate(client, held);
  EXPECT_EQ(Calls("continued-capped"), 1);
  EXPECT_EQ(Calls("held-by-quota"), 1);
}

TEST_F(ChatCredential, DisconnectBeforeDebitLeavesTheGrantAndTheConversationAvailable)
{
  auto client = Start({{"uses", 1}, {"redis_gate", "check"}, {"server", {{"io_threads", 1}}}});
  SignIn(client);
  ExpectAuthStatus(Issue(client), 200);
  const auto request = client.Question("disconnected-before-debit");
  StreamingHttpConnection connection(port_, 5);
  connection.SendChat(client.cookie, request);
  ASSERT_EQ(Control("wait_redis"), true) << "Redis did not receive the credential precheck";
  connection.Reset();
  // The server handles the next request on the same I/O loop as the disconnected stream.
  EXPECT_EQ(client.Get("/api/models").status, 200);
  Control("release_redis");

  const auto renamed = client.Post("/api/conversation/rename",
      {{"conversation_id", request.at("conversation_id")}, {"title", "Retry after disconnect"}});
  ASSERT_EQ(renamed.status, 200) << renamed.body;
  const auto deadline = Clock::now() + 3s;
  bool restored = false;
  while (Clock::now() < deadline)
  {
    const auto view = ReadHistory(client, request);
    if (view.at("conversation").at("active_message_id").is_null() && view.at("messages").empty())
    {
      restored = true;
      break;
    }
    std::this_thread::sleep_for(25ms);
  }
  ASSERT_TRUE(restored);
  EXPECT_EQ(Control("debit_attempts"), 0);
  EXPECT_EQ(Calls("disconnected-before-debit"), 0);
  Generate(client, request);
  EXPECT_EQ(Control("debit_attempts"), 1);
  EXPECT_EQ(Calls("disconnected-before-debit"), 1);
}

TEST_F(ChatCredential, StoppingBeforeWorkerAuthorizationRollsBackTheNewTurnWithoutDebiting)
{
  auto client = Start({{"uses", 1}});
  SignIn(client);
  ExpectAuthStatus(Issue(client), 200);
  const auto request = client.Question("stop-before-debit");
  const auto path = Env("CHAT_TEST_CREDENTIAL_CONFIG");
  const auto config = LoadServerConfig(path.c_str());
  ASSERT_EQ(config.mysql.database.rfind("chatregression_", 0), 0u);
  db::MySql mysql(config.mysql);
  db::Redis redis(config.redis);
  auth::Auth auth(mysql, redis, config.auth);
  history::History history(mysql, config.generation_lease);
  const auto files = storage::OpenRoot(mysql, std::filesystem::path(path).parent_path(), config.library.legacy_retention);
  attachments::Store attachment_store(mysql, files.attachments);
  const ai::ModelManager models(path);
  const quota::Ledger quota(redis, config.auth.key_namespace + ":token-quota",
                            config.personal_token_quota, config.site_token_quota);
  const chat::AuthHttpConfig http{config.cookie_name, config.secure_cookie, config.allowed_origins,
                                  config.auth.session_idle_timeout};
  const std::vector<std::pair<std::string, std::string>> headers{
      {"x-chat-request", "1"}, {"content-type", "application/json"}, {"cookie", client.cookie}};
  HttpRouter router;
  bool at_authorization = false;
  generation::Generation generation(auth, history, models, quota, attachment_store,
      [&](auto, auto authorize, const auto &) {
        EXPECT_TRUE(authorize);
        const auto stopped = std::make_shared<HttpResponse>();
        HttpResponseTestPeer::SetWake(*stopped);
        const Json command{{"conversation_id", request.at("conversation_id")}, {"request_id", request.at("request_id")}};
        router({"POST", "/api/chat/stop", command.dump(), headers}, stopped);
        EXPECT_EQ(HttpResponseTestPeer::Output(*stopped).rfind("HTTP/1.1 200 OK\r\n", 0), 0u);
        at_authorization = true;
        authorize();
        ADD_FAILURE() << "The stopped request was admitted";
        return false;
      });
  chat::RegisterChatRoutes(router, auth, history, models, quota, generation,
                           [](auto run) { run(); return true; }, http);
  const auto response = std::make_shared<HttpResponse>();
  HttpResponseTestPeer::SetWake(*response);
  router({"POST", "/api/chat", request.dump(), headers}, response);

  ASSERT_TRUE(at_authorization);
  const auto wire = HttpResponseTestPeer::Output(*response);
  EXPECT_EQ(wire.rfind("HTTP/1.1 503 Service Unavailable\r\n", 0), 0u);
  EXPECT_NE(wire.find("请求在入队前已取消。"), wire.npos);
  ExpectEmptyHistory(client, request);
  EXPECT_EQ(Calls("stop-before-debit"), 0);

  Generate(client, client.Question("other-request-after-stop"));
  EXPECT_EQ(Calls("other-request-after-stop"), 1);
  Reject(client, request);
  ExpectAuthStatus(Issue(client), 200);
  Generate(client, request);
  EXPECT_EQ(Calls("stop-before-debit"), 1);
}

TEST_F(ChatCredential, DisconnectDuringAdmissionRollsBackTheProvisionalHistory)
{
  auto client = Start({{"uses", 1}, {"redis_gate", true}, {"server", {{"generation_lease_ms", 1000}}}});
  SignIn(client);
  ExpectAuthStatus(Issue(client), 200);
  const auto request = client.Question("interrupted-admission");
  StreamingHttpConnection connection(port_, 5);
  connection.SendChat(client.cookie, request);
  ASSERT_EQ(Control("wait_redis"), true) << "Redis did not receive admission";
  connection.Reset();

  std::this_thread::sleep_for(1500ms);
  const auto history = ReadHistory(client, request);
  EXPECT_FALSE(history.at("conversation").at("active_message_id").is_null());
  Reject(client, request, 409, "chat_request_in_progress");
  Control("release_redis");
  const auto deadline = Clock::now() + 3s;
  bool restored = false;
  while (Clock::now() < deadline)
  {
    if (ReadHistory(client, request).at("messages").empty())
    {
      restored = true;
      break;
    }
    std::this_thread::sleep_for(100ms);
  }
  ASSERT_TRUE(restored) << "provisional history was not rolled back";
  EXPECT_EQ(Calls("interrupted-admission"), 0);
  Generate(client, request);
  EXPECT_EQ(Calls("interrupted-admission"), 1);
}
} // namespace
