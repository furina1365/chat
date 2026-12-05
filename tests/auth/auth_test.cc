#include "auth/src/Mailer.hpp"
#include "auth/src/Support.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <stdexcept>
#include <string_view>

namespace
{
using auth::Error;
using auth::ErrorCode;
using namespace auth::detail;

TEST(AuthInput, TrimsAndCanonicalizesIdentifiers)
{
  EXPECT_EQ(Lower(" \t Alice_01 \r\n"), "alice_01");
  EXPECT_EQ(Lower(" \t\r\n"), "");
  EXPECT_EQ(Username(" User_01 "), "user_01");
  EXPECT_EQ(Username(std::string(32, 'Z')), std::string(32, 'z'));
  for (const auto &name : {"aa", "4name", "name space", "用户", "name-hyphen"})
    EXPECT_THROW(Username(name), Error) << name;
  EXPECT_THROW(Username(std::string(33, 'z')), Error);

  EXPECT_EQ(EmailAddress("  A.Name+Label@Example.CoM\r\n"), "a.name+label@example.com");
  for (const auto &address : {"person", "person@example", "person@.example.com",
                             "person@example..com", "a b@example.com", "person@example.c"})
    EXPECT_THROW(EmailAddress(address), Error) << address;
  EXPECT_THROW(EmailAddress(std::string(245, 'a') + "@example.com"), Error);
}

TEST(AuthInput, RejectsInvalidPasswordSessionAndVerificationConfiguration)
{
  using namespace std::chrono_literals;
  const auth::Config defaults;
  EXPECT_NO_THROW(ValidateConfig(defaults));
  for (auto adjust : {
      +[](auth::Config &config) { config.min_password_length = 0; },
      +[](auth::Config &config) { config.max_password_length = 7; },
      +[](auth::Config &config) { config.max_password_length = 129; },
      +[](auth::Config &config) { config.password_verification_timeout = 0s; },
      +[](auth::Config &config) { config.password_verification_timeout = 3601s; },
      +[](auth::Config &config) { config.session_namespace.clear(); },
      +[](auth::Config &config) { config.session_idle_timeout = 0s; },
      +[](auth::Config &config) { config.code_timeout = 0s; },
      +[](auth::Config &config) { config.resend_interval = 0s; },
      +[](auth::Config &config) { config.max_code_attempts = 0; },
  })
  {
    auto config = defaults;
    adjust(config);
    EXPECT_THROW(ValidateConfig(config), std::invalid_argument);
  }
}

TEST(AuthInput, CountsPasswordCharactersAndChecksTheByteLimit)
{
  const auth::Config config;
  EXPECT_NO_THROW(ValidatePassword(u8"密钥🔑密码测试值", config));
  EXPECT_THROW(ValidatePassword(u8"密钥🔑密码测试", config), Error);
  EXPECT_NO_THROW(ValidatePassword(std::string(128, 'x'), config));
  EXPECT_THROW(ValidatePassword(std::string(129, 'x'), config), Error);
  std::string multi_byte;
  for (int i = 0; i < 128; ++i)
    multi_byte += u8"🔑";
  ASSERT_EQ(multi_byte.size(), 512U);
  EXPECT_NO_THROW(ValidatePassword(multi_byte, config));
  EXPECT_THROW(ValidatePassword(multi_byte + "x", config), Error);
}

TEST(AuthInput, RejectsInvalidSessionIdentifiersCursorsAndEmailCodes)
{
  EXPECT_TRUE(ValidSessionId(std::string(64, 'a')));
  EXPECT_FALSE(ValidSessionId(std::string(63, 'a')));
  EXPECT_FALSE(ValidSessionId(std::string(65, 'a')));
  EXPECT_FALSE(ValidSessionId(std::string(64, 'A')));
  EXPECT_NO_THROW(ValidateSessionCursor("0"));
  EXPECT_NO_THROW(ValidateSessionCursor("18446744073709551615"));
  for (const auto *cursor : {"", "-1", "1a", "18446744073709551616", "100000000000000000000"})
    EXPECT_THROW(ValidateSessionCursor(cursor), Error) << cursor;
  EXPECT_NO_THROW(ValidateEmailCode("000001"));
  for (const auto *code : {"", "12345", "1234567", "12a456", "123 45"})
    EXPECT_THROW(ValidateEmailCode(code), Error) << code;
}

TEST(AuthInput, ReplacesControlBytesAndBoundsTheStoredUserAgent)
{
  EXPECT_EQ(SessionUserAgent(""), "");
  const auto input = std::string("a\0\t\r\n\x7f", 6) + u8"普通" + std::string(512, 'x');
  const auto sanitized = SessionUserAgent(input);
  EXPECT_EQ(sanitized.size(), 512U);
  EXPECT_EQ(sanitized, std::string(u8"a     普通") + std::string(500, 'x'));
}

TEST(AuthPassword, VerifiesTheExactPasswordAndRejectsMalformedStoredHashes)
{
  const auto stored = PasswordHash("  exact 密码  ", "0123456789abcdef0123456789abcdef");
  EXPECT_EQ(stored.find("scrypt$32768$8$3$0123456789abcdef0123456789abcdef$"), 0U);
  EXPECT_TRUE(VerifyPassword("  exact 密码  ", stored));
  EXPECT_FALSE(VerifyPassword("exact 密码", stored));
  EXPECT_FALSE(VerifyPassword(std::string(513, 'p'), stored));
  EXPECT_FALSE(VerifyPassword("  exact 密码  ", stored.substr(0, stored.size() - 1)));
  EXPECT_FALSE(VerifyPassword("  exact 密码  ", "X" + stored.substr(1)));
}

#if defined(OPENSSL_VERSION_MAJOR) && OPENSSL_VERSION_MAJOR >= 3
TEST(AuthPasswordDeathTest, FailsWhenOpenSslCannotProvideScrypt)
{
  EXPECT_EXIT({
    if (EVP_set_default_properties(nullptr, "provider=missing_chat_test_provider") != 1)
      std::_Exit(2);
    try { PasswordHash("fixture password", "0123456789abcdef0123456789abcdef"); }
    catch (const std::runtime_error &error)
    {
      std::exit(std::string_view(error.what()) == "Password hashing failed" ? 0 : 1);
    }
    std::exit(1);
  }, ::testing::ExitedWithCode(0), "");
}
#endif

TEST(AuthResults, PreservesApplicationErrorsAndTranslatesDependencyOutcomes)
{
  EXPECT_EQ(Take(Guard<int>([] { return 42; })), 42);
  const auto rejected = Guard<int>([]() -> int {
    throw Error{ErrorCode::Forbidden, "test rejection", std::chrono::seconds(6)};
  });
  const auto &error = std::get<Error>(rejected);
  EXPECT_EQ(error.code, ErrorCode::Forbidden);
  EXPECT_EQ(error.retry_after, std::chrono::seconds(6));
  EXPECT_THROW(Take(rejected), Error);
  EXPECT_EQ(std::get<Error>(Guard<int>([]() -> int {
    throw std::runtime_error("unexpected");
  })).code, ErrorCode::Internal);

  using db::ErrorCode;
  const auto location = CHAT_NOTIFY_LOC;
  const struct
  {
    ErrorCode input;
    auth::ErrorCode output;
    const char *message;
    const char *db_code;
  } cases[] = {
      {ErrorCode::Conflict, auth::ErrorCode::Conflict, "用户名或邮箱已被使用。", ""},
      {ErrorCode::OutcomeUnknown, auth::ErrorCode::OutcomeUnknown,
       "操作结果尚未确认，请重新登录或刷新后确认。", "outcome_unknown(2013)"},
      {ErrorCode::Timeout, auth::ErrorCode::Timeout, "服务暂不可用，请稍后重试。", "timeout(2013)"},
      {ErrorCode::Unavailable, auth::ErrorCode::Unavailable, "服务暂不可用，请稍后重试。", "unavailable(2013)"},
  };
  for (const auto &[input, output, message, db_code] : cases)
  {
    const auto result = Guard<int>([&]() -> int {
      throw db::Error{input, "database detail", 2013, "HY000", location, notify::ErrorOrigin::MySql};
    });
    const auto &dependency_error = std::get<Error>(result);
    EXPECT_EQ(dependency_error.code, output);
    EXPECT_EQ(dependency_error.message, message);
    EXPECT_EQ(dependency_error.db_code, db_code);
    if (output == auth::ErrorCode::Conflict)
    {
      EXPECT_TRUE(dependency_error.location.Empty());
      EXPECT_TRUE(dependency_error.sql_state.empty());
    }
    else
    {
      EXPECT_EQ(dependency_error.location.line, location.line);
      EXPECT_EQ(dependency_error.origin, notify::ErrorOrigin::MySql);
      EXPECT_EQ(dependency_error.sql_state, "HY000");
    }
  }
}

TEST(AuthUser, DecodesPublicAccountFieldsFromStorage)
{
  using namespace std::chrono;
  const auto unbound = ReadUser({"42", "account", std::nullopt, "1000", "2000", "hash", "0"});
  EXPECT_EQ(unbound.id, 42U);
  EXPECT_EQ(unbound.username, "account");
  EXPECT_FALSE(unbound.email);
  EXPECT_EQ(unbound.created_at.time_since_epoch(), milliseconds(1000));
  EXPECT_EQ(unbound.updated_at.time_since_epoch(), milliseconds(2000));
  EXPECT_FALSE(unbound.disabled);

  const auto bound = ReadUser({"43", "disabled_account", "bound@example.test", "1000", "2000", "hash", "1"});
  EXPECT_EQ(bound.email, "bound@example.test");
  EXPECT_TRUE(bound.disabled);
}

TEST(AuthMailer, RejectsInvalidAddressesAndReportsMissingConfiguration)
{
  auth::SmtpConfig config;
  auto unavailable = Mailer(config).Send("to@example.test", "subject", "body");
  EXPECT_EQ(std::get<Error>(unavailable).code, ErrorCode::Unavailable);

  config.host = "127.0.0.1";
  config.from_address = "invalid";
  EXPECT_THROW(Mailer{config}, std::invalid_argument);
  config.from_address = " Sender@Example.Test ";
  EXPECT_NO_THROW(Mailer{config});
  config.from_name = "line\nbreak";
  EXPECT_THROW(Mailer{config}, std::invalid_argument);
  config.from_name.clear();
  config.host = "127.0.0.1/path";
  EXPECT_THROW(Mailer{config}, std::invalid_argument);
}
} // namespace
