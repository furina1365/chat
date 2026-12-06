#pragma once

#include "../support/http_client.hpp"

#include "common/Crypto.hpp"

#include <gtest/gtest.h>

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace chat::test
{
inline std::string CookieValue(std::string_view cookie)
{ return std::string(cookie.substr(0, cookie.find(';'))); }

inline void ExpectAuthStatus(const Response &response, long status)
{ EXPECT_EQ(response.status, status) << response.body; }

inline void ExpectAuthError(const Response &response, long status, const char *code)
{
  ASSERT_EQ(response.status, status) << response.body;
  EXPECT_EQ(response.Json().at("code"), code);
  EXPECT_TRUE(response.Header("Set-Cookie").empty());
}

class AuthClient
{
public:
  AuthClient() = default;
  explicit AuthClient(std::uint16_t port) : port_(port) {}

  Response Get(const std::string &path) const { return Request("GET", path, std::nullopt, Headers(), port_); }
  Response Post(const std::string &path, const nlohmann::json &body) const
  {
    auto headers = Headers();
    headers.emplace_back("X-Chat-Request: 1");
    headers.emplace_back("Content-Type: application/json");
    return Request("POST", path, body.dump(), headers, port_);
  }

  Response Login(const std::string &username, const std::string &password, const nlohmann::json &token = nullptr) const
  {
    nlohmann::json body{{"identifier", username}, {"password", password}};
    if (!token.is_null())
      body["turnstile_token"] = token;
    return Post("/api/auth/login", body);
  }

  Response Register(const std::string &username, const std::string &password, bool protected_registration) const
  {
    nlohmann::json body{{"username", username}, {"password", password}};
    if (protected_registration)
      body["turnstile_token"] = "register-" + crypto::Random(16);
    return Post("/api/auth/register", body);
  }

  nlohmann::json Question(const std::string &content) const
  {
    const auto created = Post("/api/conversations", {{"title", content}});
    ExpectAuthStatus(created, 201);
    return {{"conversation_id", created.Json().at("conversation").at("id")}, {"request_id", crypto::Random(16)},
            {"provider", "deepseek"}, {"model", "deepseek-flash"}, {"content", content}, {"stream", false}};
  }

  std::string cookie;

private:
  std::vector<std::string> Headers() const
  { return cookie.empty() ? std::vector<std::string>{} : std::vector<std::string>{"Cookie: " + cookie}; }

  std::optional<std::uint16_t> port_;
};
} // namespace chat::test
