#include "auth_http_client.hpp"

#include <array>
#include <chrono>
#include <future>
#include <stdexcept>

namespace
{
using chat::test::AuthClient;
using chat::test::CookieValue;
using chat::test::ExpectAuthError;
using chat::test::ExpectAuthStatus;
using chat::test::RequestUrl;
using Json = nlohmann::json;
using namespace std::chrono_literals;

std::string Environment(const char *name)
{
  const char *value = std::getenv(name);
  if (!value)
    throw std::runtime_error(std::string("missing test fixture environment: ") + name);
  return value;
}

void ExpectCookieFlags(const std::string &cookie)
{
  EXPECT_FALSE(cookie.empty());
  for (const auto *attribute : {"HttpOnly", "SameSite=Lax", "Path=/"})
    EXPECT_NE(cookie.find(attribute), std::string::npos) << cookie;
}

class UserLoginTurnstile : public testing::Test
{
protected:
  void SetUp() override
  {
    password_ = Environment("CHAT_TEST_USER_PASSWORD");
    prefix_ = Environment("CHAT_TEST_LOGIN_PREFIX");
    url_ = "http://127.0.0.1:" + Environment("CHAT_TEST_SITEVERIFY_PORT") + "/fixture";
  }

  std::string Register(AuthClient &client) const
  {
    const auto username = "turnstile_" + crypto::Random(7);
    const auto response = client.Register(username, password_, true);
    ExpectAuthStatus(response, 201);
    const auto data = response.Json();
    EXPECT_EQ(data.at("user").at("username"), username);
    EXPECT_TRUE(data.at("user").at("email").is_null());
    EXPECT_EQ(data.at("email_delivery"), "not_requested");
    const auto set_cookie = response.Header("Set-Cookie");
    ExpectCookieFlags(set_cookie);
    client.cookie = CookieValue(set_cookie);
    const auto me = client.Get("/api/auth/me");
    ExpectAuthStatus(me, 200);
    EXPECT_EQ(me.Json(), (Json{{"user", data.at("user")}, {"session_id", data.at("session_id")}}));
    return username;
  }

  Json Control(const char *action, Json body = Json::object()) const
  {
    body["action"] = action;
    const auto response = RequestUrl("POST", url_, body.dump(), {"Content-Type: application/json"});
    if (response.status != 200)
      throw std::runtime_error("fixture action " + std::string(action) + ": " + response.body);
    return response.Json();
  }

  std::string Redis(const Json &command) const
  { return Control("redis", {{"command", command}}).get<std::string>(); }

  int SecondsLeft(const std::string &key) const
  {
    const auto ttl_ms = std::stoi(Redis({"PTTL", key}));
    EXPECT_GT(ttl_ms, 0);
    return (ttl_ms + 999) / 1000;
  }

  std::string password_;
  std::string prefix_;

private:
  std::string url_;
};

TEST_F(UserLoginTurnstile, RejectsMissingMalformedAndOversizedTokensBeforeSiteverify)
{
  AuthClient registered, anonymous;
  const auto username = Register(registered);
  const auto before = Control("tokens");
  for (const auto &token : {Json(nullptr), Json(123), Json(std::string(2049, 'x'))})
    ExpectAuthError(anonymous.Login(username, password_, token), 403, "turnstile_failed");
  EXPECT_EQ(Control("tokens"), before);
}

TEST_F(UserLoginTurnstile, FailedSwitchesPreserveSessionAndSuccessfulLoginMovesTheGrant)
{
  AuthClient client, other;
  const auto first = Register(client);
  const auto previous = client.Get("/api/auth/me");
  ASSERT_EQ(previous.status, 200);
  const auto second = Register(other);

  for (const auto *token : {"register-wrong-action", "admin_login-wrong-action", "chat-wrong-action",
                            "login-invalid", "login-wrong-host"})
    ExpectAuthError(client.Login(second, password_, token), 403, "turnstile_failed");
  ExpectAuthError(client.Login(second, password_, "login-unavailable"), 503, "turnstile_unavailable");
  ExpectAuthError(client.Login(second, "wrong password", "login-bad-password"), 401, "invalid_credentials");
  ExpectAuthError(client.Login(second, password_, "login-bad-password"), 403, "turnstile_failed");

  ASSERT_EQ(Control("disable_hset"), "OK");
  ExpectAuthError(client.Login(second, password_, "login-session-unavailable"), 503, "unavailable");
  ASSERT_EQ(Control("enable_hset"), "OK");
  const auto after_failed = client.Get("/api/auth/me");
  ASSERT_EQ(after_failed.status, 200);
  EXPECT_EQ(after_failed.Json(), previous.Json());
  ExpectAuthStatus(client.Post("/api/chat", client.Question("grant-after-failed-switch")), 200);

  const auto switched = client.Login(second, password_, "login-success");
  ASSERT_EQ(switched.status, 200) << switched.body;
  const auto response = switched.Json();
  EXPECT_EQ(response.at("user").at("username"), second);
  EXPECT_NE(response.at("session_id"), previous.Json().at("session_id"));
  const auto new_cookie = switched.Header("Set-Cookie");
  ExpectCookieFlags(new_cookie);
  ExpectAuthStatus(client.Get("/api/auth/me"), 401);

  client.cookie = CookieValue(new_cookie);
  const auto active = client.Get("/api/auth/me");
  ASSERT_EQ(active.status, 200);
  EXPECT_EQ(active.Json(), response);
  const auto independent = other.Get("/api/auth/me");
  ASSERT_EQ(independent.status, 200);
  EXPECT_EQ(independent.Json().at("user").at("username"), second);
  ExpectAuthStatus(client.Post("/api/chat", client.Question("first-chat-after-login")), 200);
  const auto exhausted = client.Post("/api/chat", client.Question("exhausted-login-grant"));
  ASSERT_EQ(exhausted.status, 403);
  EXPECT_EQ(exhausted.Json().at("code"), "chat_credential_required");

  ExpectAuthStatus(client.Post("/api/auth/logout", Json::object()), 200);
  ExpectAuthStatus(client.Get("/api/auth/me"), 401);
  ExpectAuthError(client.Login(second, password_, "login-success"), 403, "turnstile_failed");
  ExpectAuthError(client.Login(first, password_), 403, "turnstile_failed");
  const auto signed_in = client.Login(second, password_, "login-after-logout");
  ASSERT_EQ(signed_in.status, 200);
  EXPECT_NE(signed_in.Header("Set-Cookie"), new_cookie);
}

TEST_F(UserLoginTurnstile, SlowSiteverifyDoesNotDelayHistoryOrSessionRoutes)
{
  AuthClient client;
  const auto username = Register(client);
  const auto start = [&](int index) {
    return std::async(std::launch::async, [&, index] {
      return AuthClient().Login(username, "wrong password", "login-slow-" + std::to_string(index));
    });
  };
  auto first = start(0);
  auto second = start(1);
  Control("wait_for_slow_requests");
  ExpectAuthStatus(client.Get("/api/conversations"), 200);
  ExpectAuthStatus(client.Get("/api/auth/me"), 200);
  ExpectAuthStatus(client.Get("/api/auth/sessions"), 200);
  EXPECT_EQ(first.wait_for(0s), std::future_status::timeout) << "history or session queries waited for Siteverify";
  EXPECT_EQ(second.wait_for(0s), std::future_status::timeout) << "history or session queries waited for Siteverify";
  Control("release");
  ASSERT_EQ(first.wait_for(5s), std::future_status::ready);
  ASSERT_EQ(second.wait_for(5s), std::future_status::ready);
  ExpectAuthError(first.get(), 401, "invalid_credentials");
  ExpectAuthError(second.get(), 401, "invalid_credentials");
}

TEST_F(UserLoginTurnstile, RateLimitPrecedesSiteverify)
{
  AuthClient client;
  const auto username = Register(client);
  ExpectAuthError(client.Login(username, password_), 403, "turnstile_failed");
  ExpectAuthError(client.Login(username, password_, "login-rate-limited"), 429, "rate_limited");
  EXPECT_EQ(Control("tokens").value("login-rate-limited", 0), 0);
}

TEST_F(UserLoginTurnstile, DisabledChallengeDoesNotCallSiteverify)
{
  AuthClient client;
  const auto username = Register(client);
  const auto before = Control("tokens");
  ExpectAuthError(client.Login(username, "wrong password"), 401, "invalid_credentials");
  const auto accepted = client.Login(username, password_);
  ASSERT_EQ(accepted.status, 200);
  EXPECT_FALSE(accepted.Header("Set-Cookie").empty());
  EXPECT_EQ(Control("tokens"), before);
}

TEST_F(UserLoginTurnstile, RetryAfterUsesTheLongestBlockingScope)
{
  AuthClient client, anonymous;
  const auto username = Register(client);
  const auto global_key = prefix_ + "global";
  const auto identifier_key = prefix_ + crypto::Hash(username);
  struct Limit
  {
    int global_count;
    const char *global_ttl;
    const char *identifier_ttl;
    std::string blocking_key;
    const char *final_identifier_count;
  };
  const std::array<Limit, 4> cases{{
      {100, "3500", "8500", identifier_key, "1"},
      {100, "8500", "3500", global_key, "1"},
      {99, "8500", "3500", global_key, "2"},
      {98, "8500", "3500", identifier_key, "2"},
  }};
  for (const auto &test : cases)
  {
    SCOPED_TRACE(testing::Message() << test.global_count << ' ' << test.global_ttl << ' ' << test.identifier_ttl);
    ASSERT_EQ(Redis({"SET", global_key, std::to_string(test.global_count), "PX", test.global_ttl}), "OK");
    ASSERT_EQ(Redis({"SET", identifier_key, "1", "PX", test.identifier_ttl}), "OK");
    const auto before = SecondsLeft(test.blocking_key);
    const auto response = anonymous.Login(username, password_);
    ASSERT_EQ(response.status, 429) << response.body;
    const auto body = response.Json();
    EXPECT_EQ(body.at("code"), "rate_limited");
    const auto wait = std::stoi(response.Header("Retry-After"));
    const auto after = SecondsLeft(test.blocking_key);
    EXPECT_LE(after, wait);
    EXPECT_LE(wait, before);
    EXPECT_EQ(body.at("error"), "操作过于频繁，请在 " + std::to_string(wait) + " 秒后重试。");
    EXPECT_EQ(Redis({"GET", global_key}), std::to_string(test.global_count + 1));
    EXPECT_EQ(Redis({"GET", identifier_key}), test.final_identifier_count);
  }
}
} // namespace
