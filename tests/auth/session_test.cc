#include "auth/src/Session.hpp"
#include "auth/src/Support.hpp"
#include "common/Crypto.hpp"

#include <gtest/gtest.h>

namespace
{
using auth::Error;
using auth::ErrorCode;
using auth::SessionTicket;
using auth::detail::CreateSession;
using db::RedisReply;
using namespace std::chrono_literals;

constexpr auto expiry = 1710000000123ms;
const db::Error unknown{db::ErrorCode::OutcomeUnknown, "connection lost after sending session write",
                        17, {}, {"redis.cc", 41, "Run"}, notify::ErrorOrigin::Redis};

RedisReply IntegerReply(std::int64_t value)
{
  return {RedisReply::Type::Integer, {}, value, {}};
}

void ExpectUnknown(const auth::Result<SessionTicket> &result)
{
  const auto *error = std::get_if<Error>(&result);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->code, ErrorCode::OutcomeUnknown);
  EXPECT_EQ(error->origin, notify::ErrorOrigin::Redis);
  EXPECT_EQ(error->db_code, "outcome_unknown(17)");
  EXPECT_STREQ(error->location.file, "redis.cc");
  EXPECT_EQ(error->location.line, 41);
}

TEST(AuthSession, RejectsZeroUserBeforeIssuingRedisCommand)
{
  const auto result = CreateSession({}, 0, "agent", {}, [](const auto &) {
    ADD_FAILURE() << "Invalid user reached Redis";
    return RedisReply{};
  });
  const auto *error = std::get_if<Error>(&result);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->code, ErrorCode::InvalidRequest);
}

TEST(AuthSession, CreatesAnOrdinarySessionWithoutAnEligibleReplacement)
{
  auth::Config config;
  config.session_namespace = "test:sessions";
  config.session_idle_timeout = 25s;
  for (const auto &old_token : {std::string{}, std::string(64, 'A')})
  {
    SCOPED_TRACE(old_token);
    std::vector<std::string> command;
    const auto result = CreateSession(config, 42, "user\nagent", {old_token}, [&](const auto &args) {
      command = args;
      return IntegerReply(expiry.count());
    });
    const auto *ticket = std::get_if<SessionTicket>(&result);
    ASSERT_NE(ticket, nullptr);
    ASSERT_EQ(command.size(), 18U);
    EXPECT_EQ(command[0], "EVAL");
    EXPECT_EQ(ticket->context.user_id, 42U);
    EXPECT_EQ(ticket->token.size(), 64U);
    EXPECT_EQ(ticket->context.session_id, crypto::Hash(ticket->token));
    EXPECT_EQ(ticket->expires_at.time_since_epoch(), expiry);
    EXPECT_EQ(command[7].size(), 32U);
    const std::vector<std::string> expected{
        "3", "test:sessions:" + ticket->context.session_id, "test:sessions:user:42", "test:sessions:devices:42",
        "42", command[7], "25000", ticket->context.session_id, "user agent", "test:sessions:devices:", "", "",
        "1800", "10", "300", "0",
    };
    EXPECT_EQ(std::vector<std::string>(command.begin() + 2, command.end()), expected);
  }
}

TEST(AuthSession, SendsHashedReplacementKeysAndExplicitRecoveryFlag)
{
  auth::Config config;
  config.session_namespace = "test:sessions";
  config.turnstile.enabled = true;
  config.turnstile.chat.credential_ttl = 90s;
  config.turnstile.chat.credential_max_generations = 4;
  const auto old_token = std::string(64, 'b');
  const auto old_id = crypto::Hash(old_token);
  for (const bool recover : {false, true})
  {
    SCOPED_TRACE(recover);
    std::vector<std::string> command;
    const auto result = CreateSession(config, 42, "agent", {old_token, recover}, [&](const auto &args) {
      command = args;
      return IntegerReply(expiry.count());
    });
    ASSERT_NE(std::get_if<SessionTicket>(&result), nullptr);
    ASSERT_EQ(command.size(), 20U);
    EXPECT_EQ(command[2], "5");
    EXPECT_EQ(command[6], "test:sessions:" + old_id);
    EXPECT_EQ(command[7], "test:sessions:replaced:" + old_id);
    EXPECT_EQ(command[14], old_id);
    EXPECT_EQ(command[15].size(), 64U);
    EXPECT_EQ(command[16], "90");
    EXPECT_EQ(command[17], "4");
    EXPECT_EQ(command[18], "300");
    EXPECT_EQ(command[19], recover ? "1" : "0");
  }
}

TEST(AuthSession, MapsDirectRedisRepliesWithoutRetrying)
{
  for (const auto &reply : {RedisReply{RedisReply::Type::String, "123", 123, {}},
                           IntegerReply(0), IntegerReply(-2), IntegerReply(-1)})
  {
    SCOPED_TRACE(reply.integer);
    int calls = 0;
    const auto result = CreateSession({}, 42, "agent", {std::string(64, 'b')}, [&](const auto &) {
      ++calls;
      return reply;
    });
    const auto *error = std::get_if<Error>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(calls, 1);
    if (reply.integer == -1)
      EXPECT_EQ(error->code, ErrorCode::SessionChanged);
    else
    {
      EXPECT_EQ(error->code, ErrorCode::Unavailable);
      EXPECT_EQ(error->origin, notify::ErrorOrigin::Redis);
    }
  }
}

TEST(AuthSession, LeavesKnownRedisFailureUnretried)
{
  int calls = 0;
  const auto result = CreateSession({}, 42, "agent", {}, [&](const auto &) -> RedisReply {
    ++calls;
    throw db::Error{db::ErrorCode::Timeout, "connection timed out", 0, {}, {}, notify::ErrorOrigin::Redis};
  });
  const auto *error = std::get_if<Error>(&result);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->code, ErrorCode::Timeout);
  EXPECT_EQ(error->origin, notify::ErrorOrigin::Redis);
  EXPECT_EQ(calls, 1);
}

TEST(AuthSession, RetriesAnUnknownWriteWithTheIdenticalCommandAndKeepsConfirmedTicket)
{
  auth::Config config;
  config.turnstile.enabled = true;
  const auto old_token = std::string(64, 'b');
  std::vector<std::vector<std::string>> commands;
  const auto result = CreateSession(config, 42, "agent", {old_token, true}, [&](const auto &args) {
    commands.push_back(args);
    if (commands.size() == 1)
      throw unknown;
    return IntegerReply(expiry.count());
  });
  ASSERT_EQ(commands.size(), 2U);
  EXPECT_EQ(commands[0], commands[1]);
  const auto *ticket = std::get_if<SessionTicket>(&result);
  ASSERT_NE(ticket, nullptr);
  ASSERT_GE(commands[0].size(), 4U);
  EXPECT_EQ(commands[0][3], config.session_namespace + ":" + crypto::Hash(ticket->token));
  EXPECT_EQ(ticket->expires_at.time_since_epoch(), expiry);
}

TEST(AuthSession, PreservesOriginalUnknownOutcomeWhenRetryReplyCannotConfirmWrite)
{
  for (const auto &reply : {RedisReply{RedisReply::Type::String, "123", 123, {}}, IntegerReply(0), IntegerReply(-1)})
  {
    SCOPED_TRACE(reply.integer);
    int calls = 0;
    const auto result = CreateSession({}, 42, "agent", {std::string(64, 'b')}, [&](const auto &) {
      if (++calls == 1)
        throw unknown;
      return reply;
    });
    EXPECT_EQ(calls, 2);
    ExpectUnknown(result);
  }
}

TEST(AuthSession, PreservesOriginalUnknownOutcomeWhenRetryFails)
{
  int calls = 0;
  const auto result = CreateSession({}, 42, "agent", {}, [&](const auto &) -> RedisReply {
    if (++calls == 1)
      throw unknown;
    throw db::Error{db::ErrorCode::Unavailable, "retry connection refused", 59, {}, {}, notify::ErrorOrigin::Redis};
  });
  EXPECT_EQ(calls, 2);
  ExpectUnknown(result);
}

TEST(AuthSession, DecodesTheRenewedSessionIdAndMapsMissingSessions)
{
  const RedisReply valid{RedisReply::Type::String, "42", 0, {}};
  const auto live = auth::detail::ReadAuthenticatedSession(valid, "device-id");
  EXPECT_EQ(live.user_id, 42U);
  EXPECT_EQ(live.session_id, "device-id");
  const auto expired = auth::detail::Guard<auth::AuthContext>([] {
    return auth::detail::ReadAuthenticatedSession({}, "device-id");
  });
  EXPECT_EQ(std::get<Error>(expired).code, ErrorCode::Unauthenticated);
}

TEST(AuthSession, DecodesDevicePagesAndMarksTheCurrentDevice)
{
  const auto string = [](const char *value) { return RedisReply{RedisReply::Type::String, value, 0, {}}; };
  const auto array = [](std::initializer_list<RedisReply> items) {
    return RedisReply{RedisReply::Type::Array, {}, 0, items};
  };
  const auto page = auth::detail::ReadSessionPage(
      array({string("12"), array({
          array({string("current"), string("Browser"), string("100"), string("200"), string("300")}),
          array({string("other"), string(""), string("400"), string("500"), string("600")}),
      })}), "current");
  EXPECT_EQ(page.next_cursor, "12");
  ASSERT_EQ(page.items.size(), 2U);
  EXPECT_EQ(page.items[0].id, "current");
  EXPECT_EQ(page.items[0].user_agent, "Browser");
  EXPECT_EQ(page.items[0].created_at.time_since_epoch(), 100ms);
  EXPECT_EQ(page.items[0].last_active_at.time_since_epoch(), 200ms);
  EXPECT_EQ(page.items[0].expires_at.time_since_epoch(), 300ms);
  EXPECT_TRUE(page.items[0].current);
  EXPECT_EQ(page.items[1].id, "other");
  EXPECT_FALSE(page.items[1].current);
  const auto empty = auth::detail::ReadSessionPage(array({string("0"), array({})}), "current");
  EXPECT_TRUE(empty.items.empty());
  const auto expired = auth::detail::Guard<auth::SessionPage>([] {
    return auth::detail::ReadSessionPage({}, "current");
  });
  EXPECT_EQ(std::get<Error>(expired).code, ErrorCode::Unauthenticated);
}

TEST(AuthSession, DistinguishesRevokedDevicesFromExpiredCallingSessions)
{
  const auto result = [](std::int64_t reply) {
    return auth::detail::Guard<std::monostate>([&] {
      auth::detail::CheckDeviceLogout(IntegerReply(reply));
      return std::monostate{};
    });
  };
  EXPECT_EQ(std::get<Error>(result(-1)).code, ErrorCode::Unauthenticated);
  EXPECT_EQ(std::get<Error>(result(0)).code, ErrorCode::NotFound);
  EXPECT_TRUE(std::holds_alternative<std::monostate>(result(1)));
}
} // namespace
