#include "support/http_client.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>

namespace
{
using chat::test::Response;
using chat::test::Session;
using nlohmann::json;
using namespace std::chrono_literals;

constexpr auto password = "mail fixture password";

void Error(const Response &response, long status, const char *code)
{
  ASSERT_EQ(response.status, status) << response.body;
  EXPECT_EQ(response.Json().at("code"), code);
}

void Register(Session &session, const char *name)
{
  const auto response = session.Post("/api/auth/register", {{"username", name}, {"password", password}});
  ASSERT_EQ(response.status, 201) << response.body;
  session.SaveCookie(response);
}

void Verify(Session &session)
{
  const auto response = session.Post("/api/auth/password/verify", {{"password", password}});
  ASSERT_EQ(response.status, 200) << response.body;
  EXPECT_EQ(response.Json().at("expires_in"), 3);
}

Response Bind(const Session &session, const std::string &email, const std::string &code)
{ return session.Post("/api/auth/email/bind", {{"email", email}, {"code", code}}); }

Response Send(const Session &session, const std::string &email)
{ return session.Post("/api/auth/email/code", {{"email", email}}); }

std::string Code(const std::string &email, const std::string &purpose = "绑定或更换邮箱")
{
  const char *root = std::getenv("CHAT_TEST_SMTP_INBOX");
  if (!root)
    throw std::runtime_error("CHAT_TEST_SMTP_INBOX is required");
  const auto path = std::filesystem::path(root) / email;
  constexpr std::string_view marker = "您的验证码：";
  const auto deadline = std::chrono::steady_clock::now() + 3s;
  do
  {
    std::ifstream file(path);
    const std::string mail{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    const auto start = mail.find(marker);
    if (start != mail.npos && mail.find(purpose) != mail.npos)
    {
      const auto code = mail.substr(start + marker.size(), 6);
      if (code.size() != 6 || code.find_first_not_of("0123456789") != code.npos)
        throw std::runtime_error("Verification code missing from test mail");
      return code;
    }
    std::this_thread::sleep_for(25ms);
  } while (std::chrono::steady_clock::now() < deadline);
  throw std::runtime_error("No verification mail arrived for " + email);
}

std::string WrongCode(std::string code)
{
  code.front() = code.front() == '0' ? '1' : '0';
  return code;
}

TEST(EmailHttp, UsesSmtpAuthenticationAndEncodesTheSenderDisplayName)
{
  Session user;
  constexpr auto recipient = "sender-display@example.test";
  const auto registered = user.Post("/api/auth/register",
      {{"username", "smtp_display_name"}, {"password", password}, {"email", recipient}});
  ASSERT_EQ(registered.status, 201) << registered.body;
  ASSERT_EQ(registered.Json().at("email_delivery"), "sent");

  const char *root = std::getenv("CHAT_TEST_SMTP_INBOX");
  ASSERT_NE(root, nullptr);
  std::ifstream file(std::filesystem::path(root) / recipient);
  std::string from;
  ASSERT_TRUE(std::getline(file, from));
  EXPECT_EQ(from, "From: =?UTF-8?B?6IGK5aSp5Yqp5omL?= <sender@example.test>\r");
}

TEST(EmailHttp, BindsChangesAndUnbindsOnlyAfterCurrentSessionVerification)
{
  Session owner, other;
  Register(owner, "email_owner");
  Register(other, "email_other");
  const std::string first = "first@example.test";
  const std::string replacement = "replacement@example.test";
  Error(Send(owner, first), 403, "reauthentication_required");
  Error(Bind(owner, first, "123456"), 403, "reauthentication_required");
  Error(owner.Post("/api/auth/email/unbind", json::object()), 403, "reauthentication_required");

  Verify(owner);
  Error(Send(owner, R"(test'\ SELECT 'fixture'@example.test)"), 400, "invalid_request");
  ASSERT_EQ(Send(owner, first).status, 200);
  Error(Send(owner, first), 429, "rate_limited");
  const auto first_code = Code(first);
  ASSERT_EQ(Bind(owner, first, first_code).status, 200);
  Error(Bind(owner, first, first_code), 400, "invalid_code");
  Session login;
  EXPECT_EQ(login.Post("/api/auth/login", {{"identifier", " FIRST@EXAMPLE.TEST "}, {"password", password}}).status, 200);

  Verify(other);
  ASSERT_EQ(Send(other, first).status, 200);
  Error(Bind(other, first, Code(first)), 409, "conflict");
  EXPECT_TRUE(other.Get("/api/auth/me").Json().at("user").at("email").is_null());

  std::this_thread::sleep_for(2100ms);
  Verify(owner);
  ASSERT_EQ(Send(owner, replacement).status, 200);
  const auto replacement_code = Code(replacement);
  Error(Bind(owner, replacement, WrongCode(replacement_code)), 400, "invalid_code");
  EXPECT_EQ(owner.Get("/api/auth/me").Json().at("user").at("email"), first);
  ASSERT_EQ(Bind(owner, replacement, replacement_code).status, 200);
  EXPECT_EQ(owner.Get("/api/auth/me").Json().at("user").at("email"), replacement);
  const auto unbound = owner.Post("/api/auth/email/unbind", json::object());
  ASSERT_EQ(unbound.status, 200);
  EXPECT_TRUE(unbound.Json().at("user").at("email").is_null());
  Error(login.Post("/api/auth/login", {{"identifier", replacement}, {"password", password}}),
        401, "invalid_credentials");
  EXPECT_EQ(login.Post("/api/auth/login", {{"identifier", "email_owner"}, {"password", password}}).status, 200);
}

TEST(EmailHttp, RejectsConsumedExhaustedAndExpiredCodes)
{
  Session owner;
  Register(owner, "email_expiry");
  const std::string attempted = "attempts@example.test";
  const std::string expired = "expired@example.test";
  Verify(owner);
  ASSERT_EQ(Send(owner, attempted).status, 200);
  const auto attempted_code = Code(attempted);
  for (int i = 0; i < 2; ++i)
    Error(Bind(owner, attempted, WrongCode(attempted_code)), 400, "invalid_code");
  Error(Bind(owner, attempted, attempted_code), 400, "invalid_code");

  std::this_thread::sleep_for(2100ms);
  Verify(owner);
  ASSERT_EQ(Send(owner, expired).status, 200);
  const auto expired_code = Code(expired);
  std::this_thread::sleep_for(4100ms);
  Error(Bind(owner, expired, expired_code), 403, "reauthentication_required");
  EXPECT_EQ(owner.Get("/api/auth/me").status, 200);
  Verify(owner);
  Error(Bind(owner, expired, expired_code), 400, "invalid_code");
}

TEST(EmailHttp, PasswordResetAcknowledgesUnknownAddressesAndInvalidatesOldSessions)
{
  Session owner, anonymous;
  Register(owner, "email_reset");
  const std::string email = "reset@example.test";
  Verify(owner);
  ASSERT_EQ(Send(owner, email).status, 200);
  ASSERT_EQ(Bind(owner, email, Code(email)).status, 200);
  const auto known = anonymous.Post("/api/auth/password/forgot", {{"email", email}});
  const auto unknown = anonymous.Post("/api/auth/password/forgot", {{"email", "unknown@example.test"}});
  ASSERT_EQ(known.status, 202) << known.body;
  ASSERT_EQ(unknown.status, 202) << unknown.body;
  EXPECT_EQ(known.Json(), unknown.Json());

  Error(anonymous.Post("/api/auth/password/reset",
      {{"email", "unknown@example.test"}, {"code", "123456"}, {"new_password", "updated email password"}}),
      400, "invalid_code");

  const auto reset = anonymous.Post("/api/auth/password/reset",
      {{"email", email}, {"code", Code(email, "重置密码")}, {"new_password", "updated email password"}});
  ASSERT_EQ(reset.status, 200) << reset.body;
  Error(owner.Get("/api/auth/me"), 401, "unauthenticated");
  Error(anonymous.Post("/api/auth/login", {{"identifier", email}, {"password", password}}),
        401, "invalid_credentials");
  EXPECT_EQ(anonymous.Post("/api/auth/login",
      {{"identifier", email}, {"password", "updated email password"}}).status, 200);
}

TEST(EmailHttp, DeliversAChangeNoticeToTheBoundAddressAndRevokesTheOldSession)
{
  Session owner;
  const std::string recipient = "password-notice@example.test";
  const std::string new_password = "password after sending a change notice";
  Register(owner, "email_change_notice");
  Verify(owner);
  ASSERT_EQ(Send(owner, recipient).status, 200);
  ASSERT_EQ(Bind(owner, recipient, Code(recipient)).status, 200);

  ASSERT_EQ(owner.Post("/api/auth/password", {{"old_password", password}, {"new_password", new_password}}).status, 200);
  Error(owner.Get("/api/auth/me"), 401, "unauthenticated");
  const char *root = std::getenv("CHAT_TEST_SMTP_INBOX");
  ASSERT_NE(root, nullptr);
  std::ifstream file(std::filesystem::path(root) / recipient);
  ASSERT_TRUE(file.is_open());
  const std::string mail{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
  EXPECT_NE(mail.find("\r\nSubject: Password changed\r\n"), mail.npos);
  EXPECT_NE(mail.find("\r\nTo: <" + recipient + ">\r\n"), mail.npos);
  EXPECT_EQ(mail.find(new_password), mail.npos);
}

TEST(EmailTlsHttp, UntrustedCertificateFailsDeliveryWithoutBindingTheAddress)
{
  Session client;
  const auto registered = client.Post("/api/auth/register",
      {{"username", "untrusted_smtp"}, {"password", password}, {"email", "untrusted@example.test"}});
  ASSERT_EQ(registered.status, 201) << registered.body;
  EXPECT_EQ(registered.Json().at("email_delivery"), "failed");
  EXPECT_TRUE(registered.Json().at("user").at("email").is_null());
  client.SaveCookie(registered);
  EXPECT_EQ(client.Get("/api/auth/me").status, 200);
}
} // namespace
