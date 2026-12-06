#include "auth/Config.hpp"
#include "auth/src/Siteverify.hpp"
#include "auth/src/ChatGrant.hpp"
#include "auth/src/Turnstile.hpp"
#include "auth/Types.hpp"
#include "db/Types.hpp"
#include "support/curl_call_fault.hpp"

#include <gtest/gtest.h>

#include <functional>

namespace
{
using auth::ErrorCode;

const std::vector<std::string> hosts{"chat.example.test", "second.example.test"};

void ExpectSiteverifyError(const std::string &body, ErrorCode code)
{
  try
  {
    auth::detail::ValidateSiteverifyResponse(body, "login", hosts);
    FAIL() << "verification reply unexpectedly accepted";
  }
  catch (const auth::Error &error)
  {
    EXPECT_EQ(error.code, code);
    if (code == ErrorCode::TurnstileUnavailable)
    {
      EXPECT_FALSE(error.location.Empty());
      EXPECT_EQ(error.origin, notify::ErrorOrigin::Turnstile);
    }
  }
}

db::RedisReply IntegerReply(std::int64_t value)
{
  db::RedisReply reply;
  reply.type = db::RedisReply::Type::Integer;
  reply.integer = value;
  return reply;
}

void ExpectGrantError(const std::function<void()> &operation, ErrorCode code)
{
  try
  {
    operation();
    FAIL() << "chat grant operation unexpectedly accepted";
  }
  catch (const auth::Error &error)
  {
    EXPECT_EQ(error.code, code);
  }
}

TEST(Siteverify, ChecksTokenLengthBeforeSending)
{
  EXPECT_NO_THROW(auth::detail::ValidateSiteverifyToken("fixture"));
  EXPECT_NO_THROW(auth::detail::ValidateSiteverifyToken(std::string(2048, 'x')));
  EXPECT_THROW(auth::detail::ValidateSiteverifyToken(""), auth::Error);
  EXPECT_THROW(auth::detail::ValidateSiteverifyToken(std::string(2049, 'x')), auth::Error);
}

TEST(Siteverify, DistinguishesAUsedChallengeFromAnUnexpectedRedisReply)
{
  using auth::detail::ValidateChallengeConsumption;
  const notify::SourceLocation location{"fixture.cc", 1, "Verify"};
  const db::RedisReply accepted{db::RedisReply::Type::String, "OK", 0, {}};
  EXPECT_NO_THROW(ValidateChallengeConsumption(accepted, location));
  ExpectGrantError([&] { ValidateChallengeConsumption({}, location); }, ErrorCode::TurnstileFailed);

  const db::RedisReply unexpected{db::RedisReply::Type::String, "unexpected", 0, {}};
  for (const auto &reply : {IntegerReply(1), unexpected})
  {
    try
    {
      ValidateChallengeConsumption(reply, location);
      ADD_FAILURE() << "Unexpected Redis reply consumed the challenge";
    }
    catch (const auth::Error &error)
    {
      EXPECT_EQ(error.code, ErrorCode::TurnstileUnavailable);
      EXPECT_EQ(error.origin, notify::ErrorOrigin::Redis);
      EXPECT_EQ(error.location.line, 1);
    }
  }
}

TEST(Siteverify, ReportsUnavailableIfCurlCannotPrepareTheRequest)
{
  using chat::test::CurlCallFault;
  using chat::test::CurlEasyCall;
  auth::TurnstileConfig config;
  config.secret_key = "fixture-secret";
  for (const auto call : {CurlEasyCall::Create, CurlEasyCall::Escape})
  {
    CurlCallFault fault(call);
    try
    {
      auth::detail::Siteverify("http://127.0.0.1:1/siteverify", config, "fixture-token");
      ADD_FAILURE() << "Siteverify continued after it could not prepare the request";
    }
    catch (const auth::Error &error)
    {
      EXPECT_EQ(error.code, ErrorCode::TurnstileUnavailable);
      EXPECT_EQ(error.origin, notify::ErrorOrigin::Turnstile);
      EXPECT_FALSE(error.location.Empty());
    }
    EXPECT_TRUE(fault.Triggered());
  }
}

TEST(Siteverify, RequiresTheExpectedHostnameAndActionOnSuccess)
{
  EXPECT_NO_THROW(auth::detail::ValidateSiteverifyResponse(
      R"({"success":true,"hostname":"second.example.test","action":"login"})", "login", hosts));
  for (const auto *reply : {
      R"({"success":true,"hostname":"outside.example.test","action":"login"})",
      R"({"success":true,"hostname":"chat.example.test","action":"register"})"})
    ExpectSiteverifyError(reply, ErrorCode::TurnstileFailed);
}

TEST(Siteverify, DistinguishesChallengeRejectionsFromInvalidServiceReplies)
{
  for (const auto *reply : {
      R"({"success":false})",
      R"({"success":false,"error-codes":[]})",
      R"({"success":false,"error-codes":["invalid-input-response","timeout-or-duplicate"]})"})
    ExpectSiteverifyError(reply, ErrorCode::TurnstileFailed);
  for (const auto *reply : {
      "{", "[]", "{}", R"({"success":0})",
      R"({"success":true,"hostname":"chat.example.test"})",
      R"({"success":true,"hostname":"chat.example.test","action":1})",
      R"({"success":true,"action":"login"})",
      R"({"success":true,"hostname":17,"action":"login"})",
      R"({"success":false,"error-codes":{}})",
      R"({"success":false,"error-codes":[false]})",
      R"({"success":false,"error-codes":["internal-error"]})",
      R"({"success":false,"error-codes":["invalid-input-secret"]})",
      R"({"success":false,"error-codes":["missing-input-secret"]})",
      R"({"success":false,"error-codes":["bad-request"]})"})
  {
    SCOPED_TRACE(reply);
    ExpectSiteverifyError(reply, ErrorCode::TurnstileUnavailable);
  }
}

TEST(ChatGrant, DecodesIssuedCredentialsAndRejectsMalformedResults)
{
  using auth::detail::DecodeIssuedCredential;
  using Type = db::RedisReply::Type;
  db::RedisReply issued;
  issued.type = Type::Array;
  issued.elements = {IntegerReply(120), IntegerReply(10)};
  const auto grant = DecodeIssuedCredential(issued);
  EXPECT_EQ(grant.expires_in, std::chrono::seconds(120));
  EXPECT_EQ(grant.max_generations, 10);
  ExpectGrantError([] { DecodeIssuedCredential(IntegerReply(-1)); }, ErrorCode::Unauthenticated);
  ExpectGrantError([] { DecodeIssuedCredential(IntegerReply(0)); }, ErrorCode::TurnstileFailed);
  ExpectGrantError([] { DecodeIssuedCredential(IntegerReply(1)); }, ErrorCode::TurnstileUnavailable);
  for (std::size_t index = 0; index < 2; ++index)
  {
    auto malformed = issued;
    malformed.elements[index].type = Type::Nil;
    ExpectGrantError([&] { DecodeIssuedCredential(malformed); }, ErrorCode::TurnstileUnavailable);
  }
  issued.elements.pop_back();
  ExpectGrantError([&] { DecodeIssuedCredential(issued); }, ErrorCode::TurnstileUnavailable);
}

TEST(ChatGrant, DistinguishesExpiredSessionsConflictsAndMissingGrants)
{
  using auth::detail::CheckChatAuthorization;
  EXPECT_NO_THROW(CheckChatAuthorization(IntegerReply(1)));
  ExpectGrantError([] { CheckChatAuthorization(IntegerReply(-1)); }, ErrorCode::Unauthenticated);
  ExpectGrantError([] { CheckChatAuthorization(IntegerReply(-2)); }, ErrorCode::Conflict);
  ExpectGrantError([] { CheckChatAuthorization(IntegerReply(0)); }, ErrorCode::ChatCredentialRequired);
  ExpectGrantError([] { CheckChatAuthorization(IntegerReply(-3)); }, ErrorCode::ChatCredentialUnavailable);
  ExpectGrantError([] { CheckChatAuthorization({}); }, ErrorCode::ChatCredentialUnavailable);
}
} // namespace
