#include "../support/http_client.hpp"

#include "common/Crypto.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <future>
#include <thread>

namespace
{
using chat::test::Request;
using chat::test::RequestUrl;
using chat::test::Response;
using nlohmann::json;
using namespace std::chrono_literals;

void ExpectStatus(const Response &response, long status)
{
  EXPECT_EQ(response.status, status) << response.body;
}

class AdminTurnstileTest : public testing::Test
{
protected:
  void SetUp() override
  {
    const auto *port = std::getenv("CHAT_TEST_SITEVERIFY_PORT");
    const auto *password = std::getenv("CHAT_TEST_ADMIN_PASSWORD");
    const auto *cookie_name = std::getenv("CHAT_TEST_ADMIN_COOKIE_NAME");
    const auto *site_key = std::getenv("CHAT_TEST_ADMIN_SITE_KEY");
    ASSERT_TRUE(port && password && cookie_name && site_key)
        << "Run the administrator Turnstile fixture to start the server and its mock Siteverify.";
    fixture_url_ = std::string("http://127.0.0.1:") + port;
    password_ = password;
    cookie_name_ = cookie_name;
    site_key_ = site_key;
  }

  Response Get(const std::string &path, const std::string &cookie = {}) const
  {
    return Request("GET", path, std::nullopt, Headers(cookie));
  }

  Response Post(const std::string &path, const json &body, const std::string &cookie = {}) const
  {
    auto headers = Headers(cookie);
    headers.emplace_back("Content-Type: application/json");
    headers.emplace_back("X-Chat-Request: 1");
    return Request("POST", path, body.dump(), headers);
  }

  std::string AdminLogin(const json &token = nullptr, const std::string &cookie = {}) const
  {
    const auto response = Login(token, password_, cookie);
    ExpectStatus(response, 200);
    EXPECT_EQ(response.Json(), (json{{"ok", true}}));
    const auto attributes = response.Header("Set-Cookie");
    EXPECT_NE(attributes.find("HttpOnly; SameSite=Lax; Max-Age=3600"), std::string::npos);
    return Cookie(response);
  }

  void ExpectLoginFailure(long status, const char *code, const json &token = nullptr,
                          const std::optional<std::string> &password = std::nullopt) const
  {
    const auto response = Login(token, password.value_or(password_), {});
    ExpectStatus(response, status);
    EXPECT_EQ(response.Json().at("code"), code);
    EXPECT_TRUE(response.Header("Set-Cookie").empty());
  }

  std::vector<std::string> Tokens() const
  {
    const auto response = RequestUrl("GET", fixture_url_ + "/fixture/tokens");
    ExpectStatus(response, 200);
    return response.Json().get<std::vector<std::string>>();
  }

  void Control(const std::string &action) const
  {
    ExpectStatus(RequestUrl("POST", fixture_url_ + "/fixture/" + action), 200);
  }

  static std::string Cookie(const Response &response)
  {
    const auto attributes = response.Header("Set-Cookie");
    EXPECT_FALSE(attributes.empty());
    return attributes.substr(0, attributes.find(';'));
  }

  std::string cookie_name_, site_key_;

private:
  static std::vector<std::string> Headers(const std::string &cookie)
  {
    if (cookie.empty())
      return {};
    return {"Cookie: " + cookie};
  }

  Response Login(const json &token, const std::string &password, const std::string &cookie) const
  {
    json body{{"password", password}};
    if (!token.is_null())
      body["turnstile_token"] = token;
    return Post("/api/admin/login", body, cookie);
  }

  std::string password_, fixture_url_;
};

TEST_F(AdminTurnstileTest, RequiresChallenge)
{
  const auto config = Get("/api/auth/config");
  ASSERT_EQ(config.status, 200);
  const auto turnstile = config.Json().at("turnstile");
  EXPECT_EQ(turnstile.at("enabled"), true);
  EXPECT_EQ(turnstile.at("site_key"), site_key_);

  for (const auto &token : {json(nullptr), json(42), json(std::string(2049, 'x'))})
    ExpectLoginFailure(403, "turnstile_failed", token);
  EXPECT_TRUE(Tokens().empty());
  for (const auto *token : {"register-wrong-action", "admin_login-wrong-host", "admin_login-invalid"})
    ExpectLoginFailure(403, "turnstile_failed", token);
  ExpectLoginFailure(503, "turnstile_unavailable", "admin_login-unavailable");
  ExpectLoginFailure(401, "invalid_credentials", "admin_login-wrong-password", "bad password");
  ExpectLoginFailure(403, "turnstile_failed", "admin_login-wrong-password");
  ExpectStatus(Get("/api/admin/me"), 401);

  const auto admin = AdminLogin("admin_login-accepted");
  EXPECT_EQ(admin.rfind(cookie_name_ + "_admin=", 0), 0u);
  ExpectStatus(Get("/api/admin/me", admin), 200);
  ExpectStatus(Get("/api/auth/me", admin), 401);
  ExpectStatus(Post("/api/auth/chat-credential", {{"turnstile_token", "admin_login-accepted"}}, admin), 401);
  ExpectStatus(Post("/api/admin/logout", json::object(), admin), 200);
  ExpectStatus(Get("/api/admin/me", admin), 401);
  ExpectLoginFailure(403, "turnstile_failed", "admin_login-accepted");
  EXPECT_NE(AdminLogin("admin_login-fresh"), admin);
}

TEST_F(AdminTurnstileTest, RateLimit)
{
  ExpectLoginFailure(403, "turnstile_failed");
  ExpectLoginFailure(429, "rate_limited", "admin_login-limited");
  const auto tokens = Tokens();
  EXPECT_EQ(std::find(tokens.begin(), tokens.end(), "admin_login-limited"), tokens.end());
}

TEST_F(AdminTurnstileTest, IndependentSessions)
{
  const auto old_tokens = Tokens();
  const auto config = Get("/api/auth/config");
  ASSERT_EQ(config.status, 200);
  EXPECT_EQ(config.Json().at("turnstile").at("enabled"), false);
  ExpectLoginFailure(401, "invalid_credentials", nullptr, "bad password");
  const auto admin = AdminLogin();

  const auto username = "adminfixture_" + crypto::Random(8);
  constexpr auto password = "isolated user regression password";
  ExpectStatus(Post("/api/auth/register", {{"username", username}, {"password", password}}), 201);
  const auto signed_in = Post("/api/auth/login", {{"identifier", username}, {"password", password}});
  ASSERT_EQ(signed_in.status, 200);
  const auto ordinary = Cookie(signed_in);
  ExpectStatus(Get("/api/admin/me", ordinary), 401);
  EXPECT_EQ(Tokens(), old_tokens);

  Control("restart");
  const auto combined = ordinary + "; " + admin;
  ExpectStatus(Get("/api/admin/me", combined), 200);
  ExpectStatus(Get("/api/auth/me", combined), 200);
  EXPECT_EQ(Tokens(), old_tokens);

  auto first = std::async(std::launch::async, [&] { return AdminLogin("admin_login-slow-0", combined); });
  auto second = std::async(std::launch::async, [&] { return AdminLogin("admin_login-slow-1", combined); });
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  bool both_arrived = false;
  do
  {
    const auto tokens = Tokens();
    both_arrived = std::find(tokens.begin(), tokens.end(), "admin_login-slow-0") != tokens.end() &&
                   std::find(tokens.begin(), tokens.end(), "admin_login-slow-1") != tokens.end();
    if (both_arrived)
      break;
    std::this_thread::sleep_for(10ms);
  } while (std::chrono::steady_clock::now() < deadline);
  EXPECT_TRUE(both_arrived) << "Both pending logins must contact Siteverify";
  ExpectStatus(Get("/api/conversations", combined), 200);
  ExpectStatus(Get("/api/admin/me", combined), 200);
  EXPECT_NE(first.wait_for(0ms), std::future_status::ready);
  EXPECT_NE(second.wait_for(0ms), std::future_status::ready);
  Control("release");
  EXPECT_NE(first.get(), admin);
  EXPECT_NE(second.get(), admin);

  ExpectStatus(Post("/api/admin/logout", json::object(), combined), 200);
  ExpectStatus(Get("/api/admin/me", combined), 401);
  ExpectStatus(Get("/api/auth/me", combined), 200);
  const auto fresh = ordinary + "; " + AdminLogin("admin_login-after-logout", combined);
  ExpectStatus(Post("/api/auth/logout", json::object(), fresh), 200);
  ExpectStatus(Get("/api/auth/me", fresh), 401);
  ExpectStatus(Get("/api/admin/me", fresh), 200);
}
} // namespace
