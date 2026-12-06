#include "auth/Config.hpp"
#include "auth/Types.hpp"
#include "auth/src/Siteverify.hpp"
#include "support/allocation_fault.hpp"
#include "support/loopback_http.hpp"

#include <gtest/gtest.h>

#include <optional>

namespace
{
TEST(SiteverifyTransport, AcceptsTheResponseLimitAndRejectsOversizedOrUnsuccessfulReplies)
{
  using chat::test::LoopbackHttp;
  constexpr std::size_t limit = 16 * 1024;
  const std::string prefix = R"({"success":true,"padding":")";
  const std::string body = prefix + std::string(limit - prefix.size() - 2, 'x') + "\"}";
  ASSERT_EQ(body.size(), limit);
  auth::TurnstileConfig config;
  config.secret_key = "fixture-secret";

  LoopbackHttp exact({body});
  EXPECT_TRUE(auth::detail::Siteverify(exact.Url("/siteverify"), config, "fixture-token") == body);
  for (const auto &reply : {chat::test::HttpReply{body + " "}, chat::test::HttpReply{body, 404}})
  {
    SCOPED_TRACE(reply.status);
    LoopbackHttp rejected(reply);
    try
    {
      auth::detail::Siteverify(rejected.Url("/siteverify"), config, "fixture-token");
      ADD_FAILURE() << "Siteverify accepted the invalid upstream response";
    }
    catch (const auth::Error &error)
    {
      EXPECT_EQ(error.code, auth::ErrorCode::TurnstileUnavailable);
      EXPECT_EQ(error.origin, notify::ErrorOrigin::Turnstile);
    }
  }
}

TEST(SiteverifyTransport, ReportsUnavailableWhenTheResponseCannotBeStored)
{
  using chat::test::LoopbackHttp;
  const std::string body(793, 'x');
  LoopbackHttp upstream({body});
  auth::TurnstileConfig config;
  config.secret_key = "fixture-secret";
  const auto url = upstream.Url("/siteverify");
  const std::string token = "fixture-token";
  std::optional<auth::Error> failure;
  bool triggered;
  {
    chat::test::AllocationFault fault(body.size() + 1);
    try { auth::detail::Siteverify(url, config, token); }
    catch (const auth::Error &error) { failure = error; }
    triggered = fault.Triggered();
  }
  EXPECT_TRUE(triggered);
  ASSERT_TRUE(failure);
  EXPECT_EQ(failure->code, auth::ErrorCode::TurnstileUnavailable);
  EXPECT_EQ(failure->origin, notify::ErrorOrigin::Turnstile);
  EXPECT_EQ(upstream.Request().body, "secret=fixture-secret&response=fixture-token");

  const std::string good_body = R"({"success":true})";
  LoopbackHttp healthy({good_body});
  EXPECT_EQ(auth::detail::Siteverify(healthy.Url("/siteverify"), config, token), good_body);
}
} // namespace
