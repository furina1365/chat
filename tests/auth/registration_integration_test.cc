#include "support/http_client.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <thread>

namespace
{
using chat::test::RequestUrl;
using chat::test::Response;
using chat::test::Session;
using nlohmann::json;
using namespace std::chrono_literals;

std::string Env(const char *key)
{
  const char *value = std::getenv(key);
  if (!value)
    throw std::runtime_error(std::string("missing fixture environment: ") + key);
  return value;
}

class RegistrationTest : public testing::Test
{
protected:
  json Body(const std::string &username, const char *token = nullptr) const
  {
    json request{{"username", username}, {"password", password_}};
    if (token)
      request["turnstile_token"] = token;
    return request;
  }

  Response Login(const Session &session, const std::string &username)
  {
    return session.Post("/api/auth/login", {{"identifier", username}, {"password", password_},
        {"turnstile_token", "login-" + std::to_string(++login_count_)}});
  }

  void CheckSignedIn(Session &session, const json &request, const char *delivery)
  {
    const auto response = session.Post("/api/auth/register", request);
    ASSERT_EQ(response.status, 201) << response.body;
    const auto data = response.Json();
    EXPECT_EQ(data.at("user").at("username"), request.at("username"));
    EXPECT_TRUE(data.at("user").at("email").is_null());
    EXPECT_EQ(data.at("email_delivery"), delivery);
    const auto cookie = response.Header("Set-Cookie");
    for (const auto *flag : {"HttpOnly", "SameSite=Lax", "Path=/"})
      EXPECT_NE(cookie.find(flag), cookie.npos) << flag;
    session.SaveCookie(response);
    EXPECT_EQ(session.Get("/api/auth/me").Json(),
              JsonObjectUserSession(data));
  }

  void CheckRejection(Session &session, const json &body, long status, const char *code)
  {
    const auto response = session.Post("/api/auth/register", body);
    EXPECT_EQ(response.status, status) << response.body;
    EXPECT_EQ(response.Json().at("code"), code);
    EXPECT_EQ(Login(session, body.at("username").get<std::string>()).status, 401);
  }

  json Fixture(const std::string &endpoint, const json *body = nullptr) const
  {
    const auto url = "http://127.0.0.1:" + Env("CHAT_TEST_SITEVERIFY_PORT") + "/fixture/" + endpoint;
    const auto response = body ? RequestUrl("POST", url, body->dump()) : RequestUrl("GET", url);
    if (response.status != 200)
      throw std::runtime_error("registration fixture " + endpoint + ": " + response.body);
    return response.Json();
  }

  bool NoRegistrationChallenges() const
  {
    const auto tokens = Fixture("state").at("tokens");
    return std::all_of(tokens.begin(), tokens.end(), [](const auto &token) {
      return token.template get<std::string>().rfind("login-", 0) == 0;
    });
  }

  void Chaos(bool allow) const
  {
    const json change{{"allow", allow}};
    Fixture("acl", &change);
  }

  const std::string password_ = Env("CHAT_TEST_REGISTER_PASSWORD");
  const std::string site_key_ = Env("CHAT_TEST_REGISTER_SITE_KEY");

private:
  static json JsonObjectUserSession(const json &data)
  { return {{"user", data.at("user")}, {"session_id", data.at("session_id")}}; }

  int login_count_ = 0;
};

TEST_F(RegistrationTest, Default)
{
  Session client;
  EXPECT_EQ(client.Get("/api/auth/config").Json(),
            json({{"registration_enabled", true}, {"turnstile", {{"enabled", false}, {"site_key", ""}}}}));
  CheckSignedIn(client, Body("registration_default"), "not_requested");
  Session no_address;
  auto body = Body("registration_empty_address");
  body["email"] = "";
  CheckSignedIn(no_address, body, "not_requested");
  EXPECT_TRUE(Fixture("state").at("tokens").empty());
}

TEST_F(RegistrationTest, Configuration)
{
  std::ifstream file(Env("CHAT_TEST_CONFIG"));
  const auto base = json::parse(file);
  const std::vector<std::pair<std::string, std::vector<json>>> cases{
      {"site_key", {"", "with whitespace"}}, {"secret_key", {"", "with whitespace"}},
      {"expected_hostnames", {json::array(), "chat.example.test", json::array({"*.example.test"}),
                               json::array({"localhost"}), json::array({"127.0.0.1"})}},
      {"timeout_ms", {1, 30001, 1000.5}},
  };
  for (const auto &[field, values] : cases)
    for (const auto &value : values)
    {
      SCOPED_TRACE(field + "=" + value.dump());
      auto config = base;
      config["auth"]["turnstile"][field] = value;
      const auto result = Fixture("config", &config);
      EXPECT_EQ(result.at("status"), 1);
      const auto output = result.at("output").get<std::string>();
      EXPECT_NE(output.find("auth.turnstile." + field), output.npos);
      EXPECT_EQ(output.find(Env("CHAT_TEST_REGISTER_SECRET")), output.npos);
    }

  for (const auto *invalid_port : {"", "0", "65536", "1234x", "private-invalid-port"})
  {
    SCOPED_TRACE(invalid_port);
    const json candidate{{"config", base}, {"port", invalid_port}};
    const auto result = Fixture("config/siteverify-port", &candidate);
    EXPECT_EQ(result.at("status"), 1);
    const auto output = result.at("output").get<std::string>();
    EXPECT_NE(output.find("Invalid CHAT_TEST_SITEVERIFY_PORT"), output.npos) << output;
    EXPECT_EQ(output.find("private-invalid-port"), output.npos);
    EXPECT_EQ(output.find(Env("CHAT_TEST_REGISTER_SECRET")), output.npos);
  }
}

TEST_F(RegistrationTest, Closed)
{
  Session client;
  EXPECT_EQ(client.Get("/api/auth/config").Json().at("registration_enabled"), false);
  CheckRejection(client, Body("registration_closed", "closed"), 403, "registration_closed");
  EXPECT_TRUE(NoRegistrationChallenges());
}

TEST_F(RegistrationTest, Limited)
{
  Session client;
  CheckRejection(client, Body("registration_limited_a"), 403, "turnstile_failed");
  CheckRejection(client, Body("registration_limited_b", "rate-limited"), 429, "rate_limited");
  EXPECT_TRUE(NoRegistrationChallenges());
}

TEST_F(RegistrationTest, Enabled)
{
  Session client;
  EXPECT_EQ(client.Get("/api/auth/config").Json(),
            json({{"registration_enabled", true}, {"turnstile", {{"enabled", true}, {"site_key", site_key_}}}}));
  auto rejected = Body("registration_rejected");
  rejected["email"] = "rejected@example.test";
  CheckRejection(client, rejected, 403, "turnstile_failed");
  rejected["username"] = "registration_numeric_token";
  rejected["turnstile_token"] = 123;
  CheckRejection(client, rejected, 403, "turnstile_failed");
  rejected["username"] = "registration_long_token";
  rejected["turnstile_token"] = std::string(2049, 'x');
  CheckRejection(client, rejected, 403, "turnstile_failed");
  EXPECT_EQ(client.Post("/api/auth/register", Body("invalid username", "invalid-fields")).status, 400);
  EXPECT_TRUE(NoRegistrationChallenges());

  for (const auto &[token, status, code] : std::vector<std::tuple<const char *, long, const char *>>{
           {"invalid-token", 403, "turnstile_failed"}, {"wrong-action", 403, "turnstile_failed"},
           {"wrong-host", 403, "turnstile_failed"}, {"service-error", 503, "turnstile_unavailable"},
           {"invalid-response", 503, "turnstile_unavailable"}, {"upstream-error", 503, "turnstile_unavailable"},
           {"oversized-response", 503, "turnstile_unavailable"}, {"invalid-json", 503, "turnstile_unavailable"}})
  {
    SCOPED_TRACE(token);
    auto username = "registration_" + std::string(token);
    std::replace(username.begin(), username.end(), '-', '_');
    rejected["username"] = username;
    rejected["turnstile_token"] = token;
    CheckRejection(client, rejected, status, code);
  }
  EXPECT_EQ(Fixture("state").at("smtp_attempted"), false);

  const auto accepted = Body("registration_accepted", "valid&form+encoding");
  ASSERT_NO_FATAL_FAILURE(CheckSignedIn(client, accepted, "not_requested"));
  EXPECT_EQ(Fixture("state").at("tokens").back(), accepted.at("turnstile_token"));
  const auto old_session = client;
  Session other_device;
  const auto other_login = Login(other_device, "registration_accepted");
  ASSERT_EQ(other_login.status, 200) << other_login.body;
  other_device.SaveCookie(other_login);

  auto ask = [&](const char *content) {
    const auto conversation = client.Post("/api/conversations", {{"title", content}});
    EXPECT_EQ(conversation.status, 201);
    return client.Post("/api/chat", {{"conversation_id", conversation.Json().at("conversation").at("id")},
        {"request_id", content}, {"provider", "deepseek"}, {"model", "deepseek-flash"},
        {"stream", false}, {"content", content}});
  };
  EXPECT_EQ(ask("first-generation-from-registration").status, 200);
  EXPECT_EQ(Fixture("state").at("model_calls").at("first-generation-from-registration"), 1);
  const auto exhausted = ask("exhausted-registration-grant");
  EXPECT_EQ(exhausted.status, 403);
  EXPECT_EQ(exhausted.Json().at("code"), "chat_credential_required");

  auto submit = [&](const char *username, const char *token) {
    return std::async(std::launch::async, [&, username, token] {
      return Session{}.Post("/api/auth/register", Body(username, token));
    });
  };
  auto first = submit("registration_duplicate_a", "duplicate");
  auto second = submit("registration_duplicate_b", "duplicate");
  const auto first_result = first.get();
  const auto second_result = second.get();
  ASSERT_TRUE((first_result.status == 201 && second_result.status == 403) ||
              (first_result.status == 403 && second_result.status == 201));
  EXPECT_EQ((first_result.status == 403 ? first_result : second_result).Json().at("code"), "turnstile_failed");
  EXPECT_EQ(Login(client, first_result.status == 403 ? "registration_duplicate_a" :
                  "registration_duplicate_b").status, 401);

  auto slow_first = submit("registration_slow_a", "slow-first");
  auto slow_second = submit("registration_slow_b", "slow-second");
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  bool both_started = false;
  do
  {
    const auto tokens = Fixture("state").at("tokens");
    both_started = std::find(tokens.begin(), tokens.end(), "slow-first") != tokens.end() &&
                   std::find(tokens.begin(), tokens.end(), "slow-second") != tokens.end();
    if (!both_started)
      std::this_thread::sleep_for(20ms);
  } while (!both_started && std::chrono::steady_clock::now() < deadline);
  EXPECT_TRUE(both_started);
  EXPECT_EQ(client.Get("/api/conversations").status, 200);
  EXPECT_EQ(slow_first.wait_for(0s), std::future_status::timeout);
  EXPECT_EQ(slow_second.wait_for(0s), std::future_status::timeout);
  for (auto *pending : {&slow_first, &slow_second})
  {
    const auto timeout = pending->get();
    EXPECT_EQ(timeout.status, 503);
    EXPECT_EQ(timeout.Json().at("code"), "turnstile_unavailable");
  }
  EXPECT_EQ(Login(client, "registration_slow_a").status, 401);
  EXPECT_EQ(Login(client, "registration_slow_b").status, 401);
  const auto logs = Fixture("log").get<std::string>();
  EXPECT_EQ(logs.find(Env("CHAT_TEST_REGISTER_SECRET")), logs.npos);
  EXPECT_EQ(logs.find("valid&form+encoding"), logs.npos);

  const auto partial = Body("registration_partial", "valid-session-unavailable");
  Chaos(false);
  const auto failed = client.Post("/api/auth/register", partial);
  Chaos(true);
  EXPECT_EQ(failed.status, 503);
  const auto result = failed.Json();
  EXPECT_EQ(result.at("code"), "registration_session_failed");
  EXPECT_FALSE(result.contains("session_id"));
  EXPECT_EQ(result.at("user").at("username"), partial.at("username"));
  EXPECT_EQ(result.at("email_delivery"), "not_requested");
  EXPECT_TRUE(failed.Header("Set-Cookie").empty());
  EXPECT_EQ(client.Get("/api/auth/me").status, 200);
  Session recovered;
  const auto login = Login(recovered, "registration_partial");
  ASSERT_EQ(login.status, 200);
  recovered.SaveCookie(login);
  EXPECT_EQ(recovered.Get("/api/auth/me").Json().at("user"), result.at("user"));

  auto emailed = Body("registration_email_failed", "valid-with-email");
  emailed["email"] = "verify@example.test";
  CheckSignedIn(client, emailed, "failed");
  EXPECT_EQ(Fixture("state").at("smtp_attempted"), true);
  EXPECT_EQ(old_session.Get("/api/auth/me").status, 401);
  const auto other = other_device.Get("/api/auth/me");
  ASSERT_EQ(other.status, 200);
  EXPECT_EQ(other.Json().at("user").at("username"), "registration_accepted");
}

TEST_F(RegistrationTest, TrustedMail)
{
  Session client;
  auto body = Body("registration_trusted_mail");
  body["email"] = "registration@example.test";
  ASSERT_NO_FATAL_FAILURE(CheckSignedIn(client, body, "sent"));
  const auto inbox = std::filesystem::path(Env("CHAT_TEST_SMTP_INBOX"));
  std::ifstream file(inbox / "registration@example.test");
  const std::string mail{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  EXPECT_NE(mail.find("To: <registration@example.test>"), mail.npos);
  const std::string prompt = "您的验证码：";
  const auto pos = mail.find(prompt);
  ASSERT_NE(pos, mail.npos);
  ASSERT_EQ(client.Post("/api/auth/password/verify", {{"password", password_}}).status, 200);
  const auto bound = client.Post("/api/auth/email/bind",
      {{"email", body.at("email")}, {"code", mail.substr(pos + prompt.size(), 6)}});
  ASSERT_EQ(bound.status, 200) << bound.body;
  EXPECT_EQ(bound.Json().at("user").at("email"), body.at("email"));
}

TEST_F(RegistrationTest, AccountChangesDuringMail)
{
  for (const auto &[username, email, login_status] : std::vector<std::tuple<const char *, const char *, long>>{
           {"register_disabled_during_mail", "disabled-during-registration@example.test", 403},
           {"register_hash_changed_in_mail", "credentials-during-registration@example.test", 401}})
  {
    SCOPED_TRACE(username);
    Session client;
    auto body = Body(username, username);
    body["email"] = email;
    const auto response = client.Post("/api/auth/register", body);
    ASSERT_EQ(response.status, 503) << response.body;
    const auto result = response.Json();
    EXPECT_EQ(result.at("code"), "registration_session_failed");
    EXPECT_EQ(result.at("user").at("username"), username);
    EXPECT_EQ(result.at("email_delivery"), "sent");
    EXPECT_FALSE(result.contains("session_id"));
    EXPECT_TRUE(response.Header("Set-Cookie").empty());
    EXPECT_EQ(Login(client, username).status, login_status);
  }
}
} // namespace
