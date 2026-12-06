#include "auth/src/Mailer.hpp"
#include "auth/src/Support.hpp"
#include "support/curl_call_fault.hpp"

#include <gtest/gtest.h>

#include <cstring>
#include <cstdlib>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace
{
using auth::Error;
using auth::ErrorCode;
using namespace auth::detail;

thread_local const std::optional<std::uint32_t> *code_draw = nullptr;

class EmailCodeDraws
{
public:
  explicit EmailCodeDraws(const std::optional<std::uint32_t> *draws) { code_draw = draws; }
  ~EmailCodeDraws() { code_draw = nullptr; }
};

TEST(AuthEmailCode, DiscardsBiasedDrawsAndKeepsLeadingZeros)
{
  const std::optional<std::uint32_t> draws[]{4294000000U, 42U, std::nullopt};
  const EmailCodeDraws source(draws);
  EXPECT_EQ(GenerateEmailCode(), "000042");
  EXPECT_EQ(code_draw, draws + 2);
}

TEST(AuthEmailCode, ReportsFailureWhenOpenSslCannotGenerateRandomBytes)
{
  const std::optional<std::uint32_t> draws[]{std::nullopt};
  const EmailCodeDraws source(draws);
  EXPECT_THROW(GenerateEmailCode(), std::runtime_error);
}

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
  for (const auto &sample : cases)
  {
    const auto result = Guard<int>([&]() -> int {
      throw db::Error{sample.input, "database detail", 2013, "HY000", location, notify::ErrorOrigin::MySql};
    });
    const auto &dependency_error = std::get<Error>(result);
    EXPECT_EQ(dependency_error.code, sample.output);
    EXPECT_EQ(dependency_error.message, sample.message);
    EXPECT_EQ(dependency_error.db_code, sample.db_code);
    if (sample.output == auth::ErrorCode::Conflict)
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

TEST(AuthRateLimit, AcceptsTheLastOperationAndRejectsTheNextOne)
{
  db::RedisReply reply;
  reply.type = db::RedisReply::Type::Integer;
  reply.integer = 3;
  EXPECT_NO_THROW(CheckOperationLimit(reply, 3));

  reply.integer = 4;
  const auto limited = Guard<bool>([&] {
    CheckOperationLimit(reply, 3);
    return true;
  });
  const auto *error = std::get_if<Error>(&limited);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->code, ErrorCode::RateLimited);
  EXPECT_EQ(error->retry_after, std::chrono::seconds(60));
}

TEST(AuthRateLimit, ConvertsLoginDelayAndHandlesAnUnknownExpiry)
{
  db::RedisReply reply;
  reply.type = db::RedisReply::Type::Integer;
  EXPECT_NO_THROW(CheckLoginLimit(reply));

  for (const auto delay : {-1, 27})
  {
    SCOPED_TRACE(delay);
    reply.integer = delay;
    const auto limited = Guard<bool>([&] {
      CheckLoginLimit(reply);
      return true;
    });
    const auto *error = std::get_if<Error>(&limited);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, ErrorCode::RateLimited);
    if (delay > 0)
    {
      EXPECT_EQ(error->retry_after, std::chrono::seconds(27));
      EXPECT_EQ(error->message, "操作过于频繁，请在 27 秒后重试。");
    }
    else
    {
      EXPECT_FALSE(error->retry_after);
      EXPECT_EQ(error->message, "操作过于频繁，请稍后重试。");
    }
  }
}

TEST(AuthRateLimit, RejectsNonIntegerRepliesWithAServiceError)
{
  db::RedisReply malformed;
  malformed.type = db::RedisReply::Type::String;
  malformed.text = "0";
  const auto operation = Guard<bool>([&] {
    CheckOperationLimit(malformed, 3);
    return true;
  });
  const auto login = Guard<bool>([&] {
    CheckLoginLimit(malformed);
    return true;
  });
  for (const auto *result : {&operation, &login})
  {
    const auto *error = std::get_if<Error>(result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, ErrorCode::Internal);
    EXPECT_EQ(error->message, "处理请求失败，请稍后重试。");
    EXPECT_FALSE(error->retry_after);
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

TEST(AuthMailer, ReportsSmtpUnavailableWhenCurlCannotCreateARequest)
{
  auth::SmtpConfig config;
  config.host = "127.0.0.1";
  config.from_address = "sender@example.test";
  chat::test::CurlCallFault fault(chat::test::CurlEasyCall::Create);
  auto result = Mailer(config).Send("to@example.test", "subject", "body");
  EXPECT_TRUE(fault.Triggered());
  const auto *error = std::get_if<Error>(&result);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->code, ErrorCode::Unavailable);
  EXPECT_EQ(error->origin, notify::ErrorOrigin::Smtp);
  EXPECT_FALSE(error->location.Empty());
}
} // namespace

extern "C" int __real_RAND_bytes(unsigned char *buffer, int length);
extern "C" int __wrap_RAND_bytes(unsigned char *buffer, int length)
{
  if (!code_draw || length != static_cast<int>(sizeof(std::uint32_t)))
    return __real_RAND_bytes(buffer, length);
  const auto &draw = *code_draw;
  if (!draw)
    return 0;
  std::memcpy(buffer, &*draw, sizeof(*draw));
  ++code_draw;
  return 1;
}
