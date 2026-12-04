#include "auth/src/Mailer.hpp"
#include "auth/src/Support.hpp"

#include <gtest/gtest.h>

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
  const auto table = {
      std::pair{ErrorCode::Conflict, auth::ErrorCode::Conflict},
      std::pair{ErrorCode::OutcomeUnknown, auth::ErrorCode::OutcomeUnknown},
      std::pair{ErrorCode::Timeout, auth::ErrorCode::Timeout},
      std::pair{ErrorCode::Unavailable, auth::ErrorCode::Unavailable},
  };
  for (const auto &[input, outcome] : table)
  {
    auto result = Guard<int>([&]() -> int {
      throw db::Error{input, "database detail"};
    });
    EXPECT_EQ(std::get<Error>(result).code, outcome);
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
