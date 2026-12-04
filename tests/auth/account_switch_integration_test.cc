#include "auth_http_client.hpp"

#include <chrono>
#include <future>
#include <stdexcept>
#include <string>
#include <thread>

namespace
{
using chat::test::AuthClient;
using chat::test::CookieValue;
using chat::test::ExpectAuthError;
using chat::test::ExpectAuthStatus;
using chat::test::RequestUrl;
using chat::test::Response;
using Json = nlohmann::json;
using namespace std::chrono_literals;

std::string Env(const char *key)
{
  const char *value = std::getenv(key);
  if (!value)
    throw std::runtime_error(std::string("required account-switch fixture environment: ") + key);
  return value;
}

std::string RenewalCookie(std::string cookie)
{
  const auto delimiter = cookie.find('=');
  if (delimiter == std::string::npos)
    throw std::runtime_error("session cookie missing name or value");
  cookie.insert(delimiter, "_renewal");
  return cookie;
}

class AccountSwitch : public testing::Test
{
protected:
  void SetUp() override
  {
    password_ = Env("CHAT_TEST_USER_PASSWORD");
    admin_password_ = Env("CHAT_TEST_ADMIN_PASSWORD");
    control_url_ = "http://127.0.0.1:" + Env("CHAT_TEST_SITEVERIFY_PORT") + "/fixture";
  }

  std::string Register(const AuthClient &client) const
  {
    const auto name = "switch_" + crypto::Random(8);
    ExpectAuthStatus(client.Register(name, password_, true), 201);
    return name;
  }

  Response Login(const AuthClient &client, const std::string &username,
                 const std::optional<std::string> &password = std::nullopt) const
  { return client.Login(username, password.value_or(password_), "login-" + crypto::Random(16)); }

  static std::string SuccessfulCookie(const Response &response)
  {
    ExpectAuthStatus(response, 200);
    const auto cookie = CookieValue(response.Header("Set-Cookie"));
    EXPECT_FALSE(cookie.empty()) << response.body;
    return cookie;
  }

  void ExpectAccount(const AuthClient &client, const std::string &username) const
  {
    const auto me = client.Get("/api/auth/me");
    ASSERT_EQ(me.status, 200) << me.body;
    EXPECT_EQ(me.Json().at("user").at("username"), username);
  }

  Json Control(const char *action) const
  {
    const auto response = RequestUrl("POST", control_url_, Json({{"action", action}}).dump(),
                                     {"Content-Type: application/json"});
    if (response.status != 200)
      throw std::runtime_error("account-switch fixture action " + std::string(action) + ": " + response.body);
    return response.Json();
  }

  void OverlappingSwitch(const std::string &late_kind) const;

  std::string password_, admin_password_;

private:
  std::string control_url_;
};

TEST_F(AccountSwitch, SwitchOnlyInvalidatesTheReplacedOrdinarySession)
{
  AuthClient browser, backup, original;
  const auto first = Register(browser);
  const auto second = Register(browser);
  backup.cookie = SuccessfulCookie(Login(backup, first));
  original.cookie = SuccessfulCookie(Login(original, first));
  const auto admin = SuccessfulCookie(browser.Post("/api/admin/login",
      {{"password", admin_password_}, {"turnstile_token", "admin_login-" + crypto::Random(16)}}));
  browser.cookie = original.cookie + "; " + admin;

  ExpectAuthError(Login(browser, second, "incorrect password"), 401, "invalid_credentials");
  ExpectAccount(browser, first);
  const auto request = browser.Question("first session survives failed switch");
  ExpectAuthStatus(browser.Post("/api/chat", request), 200);

  browser.cookie = SuccessfulCookie(Login(browser, second)) + "; " + RenewalCookie(original.cookie) + "; " + admin;
  ExpectAccount(browser, second);
  ExpectAuthStatus(original.Get("/api/auth/me"), 401);
  ExpectAuthStatus(original.Post("/api/chat", request), 401);
  ExpectAccount(backup, first);
  ExpectAuthStatus(backup.Post("/api/chat", backup.Question("other device survives successful switch")), 200);
  ExpectAuthStatus(browser.Get("/api/admin/me"), 200);
}

TEST_F(AccountSwitch, RenewalCookieKeepsSessionUntilIdleExpiry)
{
  AuthClient client;
  const auto username = Register(client);
  const auto session_cookie = SuccessfulCookie(Login(client, username));
  client.cookie = session_cookie;
  for (int attempt = 0; attempt < 3; ++attempt)
  {
    std::this_thread::sleep_for(1100ms);
    const auto renewed = client.Get("/api/auth/me");
    ASSERT_EQ(renewed.status, 200) << renewed.body;
    EXPECT_EQ(renewed.Json().at("user").at("username"), username);
    const auto attributes = renewed.Header("Set-Cookie");
    EXPECT_EQ(CookieValue(attributes), RenewalCookie(session_cookie));
    EXPECT_NE(attributes.find("Max-Age=3"), std::string::npos);
    EXPECT_NE(attributes.find("HttpOnly"), std::string::npos);
    client.cookie = CookieValue(attributes);
  }
  std::this_thread::sleep_for(3200ms);
  ExpectAuthStatus(client.Get("/api/auth/me"), 401);
}

void AccountSwitch::OverlappingSwitch(const std::string &late_kind) const
{
  AuthClient setup, winner, late;
  const auto first = Register(setup);
  const auto winner_name = Register(setup);
  const bool registering = late_kind == "register";
  const auto late_name = registering ? "late_" + crypto::Random(8) : Register(setup);
  winner.cookie = late.cookie = SuccessfulCookie(Login(winner, first));

  auto pending = std::async(std::launch::async, [&] {
    return late.Post("/api/auth/" + late_kind,
        {{registering ? "username" : "identifier", late_name}, {"password", password_},
         {"turnstile_token", late_kind + "-slow-" + crypto::Random(16)}});
  });
  Control("wait_for_slow_request");
  winner.cookie = SuccessfulCookie(Login(winner, winner_name));
  Control("release");
  ASSERT_EQ(pending.wait_for(5s), std::future_status::ready);
  const auto rejected = pending.get();
  ExpectAuthError(rejected, 409, "session_changed");
  if (registering)
  {
    EXPECT_EQ(rejected.Json().at("user").at("username"), late_name);
  }
  ExpectAccount(winner, winner_name);
  ExpectAuthStatus(late.Get("/api/auth/me"), 401);

  const auto stale_attempt = Login(late, late_name);
  ASSERT_EQ(stale_attempt.status, 409) << stale_attempt.body;
  EXPECT_EQ(stale_attempt.Json().at("code"), "session_changed");
  Json recovery{{"identifier", late_name}, {"password", password_},
                {"recover_session", true}, {"turnstile_token", "login-invalid"}};
  ExpectAuthError(late.Post("/api/auth/login", recovery), 403, "turnstile_failed");
  recovery["turnstile_token"] = "login-" + crypto::Random(16);
  late.cookie = SuccessfulCookie(late.Post("/api/auth/login", recovery));
  ExpectAccount(late, late_name);
  ExpectAccount(winner, winner_name);
}

TEST_F(AccountSwitch, ConcurrentLateLoginCannotReplaceTheWinningSession)
{ OverlappingSwitch("login"); }

TEST_F(AccountSwitch, ConcurrentLateRegistrationCannotReplaceTheWinningSession)
{ OverlappingSwitch("register"); }

TEST_F(AccountSwitch, DroppedRedisReplyRetriesTheAppliedSwitch)
{
  AuthClient original, browser;
  const auto first = Register(original);
  const auto target = Register(browser);
  original.cookie = browser.cookie = SuccessfulCookie(Login(original, first));

  Control("arm_confirmed_retry");
  browser.cookie = SuccessfulCookie(Login(browser, target));
  const auto outcome = Control("outcome");
  EXPECT_EQ(outcome.at("write_applied"), true);
  EXPECT_EQ(outcome.at("retry_confirmed"), true);
  EXPECT_TRUE(outcome.at("faults").empty());
  ExpectAuthStatus(original.Get("/api/auth/me"), 401);
  ExpectAccount(browser, target);
}

TEST_F(AccountSwitch, UnknownRedisOutcomeRequiresExplicitRecovery)
{
  AuthClient client;
  const auto first = Register(client);
  const auto target = Register(client);
  for (const std::string method : {"login", "register"})
  {
    SCOPED_TRACE(method);
    client.cookie = SuccessfulCookie(Login(AuthClient{}, first));
    const bool registering = method == "register";
    const auto target_name = registering ? "unknown_" + crypto::Random(8) : target;
    const Json request{{registering ? "username" : "identifier", target_name}, {"password", password_},
                       {"turnstile_token", method + "-" + crypto::Random(16)}};
    Control("arm_unknown_outcome");
    const auto result = client.Post("/api/auth/" + method, request);
    const auto outcome = Control("outcome");
    EXPECT_EQ(outcome.at("write_applied"), true);
    EXPECT_TRUE(outcome.at("faults").empty());
    ExpectAuthError(result, 503, registering ? "registration_session_outcome_unknown" : "outcome_unknown");
    if (registering)
    {
      EXPECT_EQ(result.Json().at("user").at("username"), target_name);
    }
    ExpectAuthStatus(client.Get("/api/auth/me"), 401);
    client.cookie = SuccessfulCookie(client.Post("/api/auth/login", {
        {"identifier", target_name}, {"password", password_},
        {"recover_session", true}, {"turnstile_token", "login-" + crypto::Random(16)},
    }));
    ExpectAccount(client, target_name);
  }
}
} // namespace
