#include "auth/src/Siteverify.hpp"
#include "auth/Types.hpp"

#include <gtest/gtest.h>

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

TEST(Siteverify, ChecksTokenLengthBeforeSending)
{
  EXPECT_NO_THROW(auth::detail::ValidateSiteverifyToken("fixture"));
  EXPECT_NO_THROW(auth::detail::ValidateSiteverifyToken(std::string(2048, 'x')));
  EXPECT_THROW(auth::detail::ValidateSiteverifyToken(""), auth::Error);
  EXPECT_THROW(auth::detail::ValidateSiteverifyToken(std::string(2049, 'x')), auth::Error);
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
} // namespace
