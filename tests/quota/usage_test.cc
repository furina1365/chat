#include "quota/Ledger.hpp"
#include "support/notification_test_peer.hpp"

#include <gtest/gtest.h>

#include <atomic>
#include <future>
#include <memory>
#include <stdexcept>

namespace quota
{
struct LedgerTestPeer
{
  static Ledger Create(Ledger::RedisCommand command, notify::Service *notifications = nullptr)
  {
    return Ledger(std::move(command), "fixture", 100, 300, notifications);
  }
};
}

namespace
{
using namespace std::chrono_literals;
using ReplyType = db::RedisReply::Type;

db::RedisReply ReportedUsage(std::int64_t tokens, std::int64_t missing, std::int64_t recover_at)
{
  db::RedisReply result;
  result.type = db::RedisReply::Type::Array;
  for (auto value : {tokens, missing, recover_at})
  {
    db::RedisReply field;
    field.type = db::RedisReply::Type::Integer;
    field.integer = value;
    result.elements.push_back(std::move(field));
  }
  return result;
}

TEST(QuotaUsage, PreservesLimitsAndDistinguishesUnknownRecoveryTime)
{
  const auto empty = quota::detail::ParseUsage(ReportedUsage(0, 0, 0), 150);
  EXPECT_EQ(empty.confirmed_tokens, 0U);
  EXPECT_EQ(empty.limit, 150U);
  EXPECT_FALSE(empty.missing_usage);
  EXPECT_FALSE(empty.recover_at);
  const auto exhausted = quota::detail::ParseUsage(ReportedUsage(161, 2, 1710000000000LL), 160);
  EXPECT_EQ(exhausted.confirmed_tokens, 161U);
  EXPECT_EQ(exhausted.limit, 160U);
  EXPECT_TRUE(exhausted.missing_usage);
  EXPECT_EQ(exhausted.recover_at, 1710000000000LL);
}

TEST(QuotaUsage, RejectsMalformedOrNegativeCounterFields)
{
  for (std::size_t index = 0; index < 3; ++index)
  {
    SCOPED_TRACE(index);
    auto wrong_type = ReportedUsage(1, 0, 0);
    wrong_type.elements[index].type = db::RedisReply::Type::String;
    EXPECT_THROW(quota::detail::ParseUsage(wrong_type, 100), db::Error);
    auto negative = ReportedUsage(1, 0, 0);
    negative.elements[index].integer = -1;
    EXPECT_THROW(quota::detail::ParseUsage(negative, 100), db::Error);
  }
  auto short_reply = ReportedUsage(1, 0, 0);
  short_reply.elements.pop_back();
  try
  {
    quota::detail::ParseUsage(short_reply, 100);
    FAIL() << "accepted a quota reply missing its recovery timestamp";
  }
  catch (const db::Error &error)
  {
    EXPECT_EQ(error.code, db::ErrorCode::Internal);
    EXPECT_EQ(error.origin, notify::ErrorOrigin::Redis);
  }
}

db::RedisReply Integer(std::int64_t value)
{
  db::RedisReply reply;
  reply.type = ReplyType::Integer;
  reply.integer = value;
  return reply;
}

db::RedisReply UsageReply(std::int64_t personal, std::int64_t site)
{
  auto reply = ReportedUsage(0, 0, 0);
  reply.elements = {ReportedUsage(personal, 1, 0), ReportedUsage(site, 0, 1710000000000LL)};
  return reply;
}

db::Error ReadFailure(const quota::Ledger &ledger)
{
  try { ledger.Read(7); }
  catch (const db::Error &error) { return error; }
  ADD_FAILURE() << "Expected quota read failure";
  return {db::ErrorCode::Internal, "Expected quota read failure"};
}

std::optional<quota::UsageSnapshot> WaitForReadable(const quota::Ledger &ledger)
{
  const auto until = std::chrono::steady_clock::now() + 4s;
  do
  {
    try { return ledger.Read(7); }
    catch (const db::Error &error)
    {
      if (error.code != db::ErrorCode::Unavailable) throw;
    }
    std::this_thread::sleep_for(10ms);
  } while (std::chrono::steady_clock::now() < until);
  return std::nullopt;
}

TEST(QuotaLedger, UsesBothScopeKeysAndSerializesChecksReadsAndSettlements)
{
  std::vector<std::vector<std::string>> requests;
  auto ledger = quota::LedgerTestPeer::Create([&](const auto &args) {
    requests.push_back(args);
    return args.at(7) == "settle" ? Integer(1) : UsageReply(87, 312);
  });

  const auto estimated = ledger.Read(7);
  EXPECT_EQ(estimated.personal.confirmed_tokens, 87U);
  EXPECT_EQ(estimated.personal.limit, 100U);
  EXPECT_TRUE(estimated.personal.missing_usage);
  EXPECT_EQ(estimated.site.confirmed_tokens, 312U);
  EXPECT_EQ(estimated.site.limit, 300U);
  EXPECT_EQ(estimated.site.recover_at, 1710000000000LL);
  ledger.Read(7, false);

  ai::TokenUsage exact;
  exact.total_tokens = 31;
  ledger.Settle(7, 19, "exact", exact);
  ai::TokenUsage partial;
  partial.output_tokens = 8;
  ledger.Settle(7, 20, "partial", partial);

  ASSERT_EQ(requests.size(), 4U);
  const std::vector<std::string> keys{
    "4", "fixture:personal:7:times", "fixture:personal:7:records", "fixture:site:times", "fixture:site:records"};
  for (const auto &args : requests)
  {
    ASSERT_GE(args.size(), 10U);
    EXPECT_EQ(args[0], "EVAL");
    EXPECT_FALSE(args[1].empty());
    EXPECT_EQ(std::vector<std::string>(args.begin() + 2, args.begin() + 7), keys);
    EXPECT_EQ(args[8], "100");
    EXPECT_EQ(args[9], "300");
  }
  EXPECT_EQ(requests[0][7], "read");
  EXPECT_EQ(requests[1][7], "check");
  ASSERT_EQ(requests[2].size(), 14U);
  ASSERT_EQ(requests[3].size(), 14U);
  EXPECT_EQ(requests[2][7], "settle");
  EXPECT_EQ(requests[2][10], "19:exact");
  EXPECT_EQ(requests[2][11], "31");
  EXPECT_EQ(requests[2][12], "0");
  EXPECT_GT(std::stoll(requests[2][13]), 0);
  EXPECT_EQ(requests[3][10], "20:partial");
  EXPECT_EQ(requests[3][11], "8");
  EXPECT_EQ(requests[3][12], "1");
}

TEST(QuotaLedger, BoundsIncompleteReadsAndRejectsIncorrectRedisResponses)
{
  int reads = 0;
  db::RedisReply incomplete;
  incomplete.type = ReplyType::Array;
  auto eventually_readable = quota::LedgerTestPeer::Create([&](const auto &) {
    return ++reads < 4 ? incomplete : UsageReply(12, 17);
  });
  EXPECT_EQ(eventually_readable.Read(7).personal.confirmed_tokens, 12U);
  EXPECT_EQ(reads, 4);

  reads = 0;
  auto too_many = quota::LedgerTestPeer::Create([&](const auto &) {
    ++reads;
    return incomplete;
  });
  EXPECT_EQ(ReadFailure(too_many).code, db::ErrorCode::Unavailable);
  EXPECT_EQ(reads, 4);

  auto wrong_type = quota::LedgerTestPeer::Create([](const auto &) { return Integer(0); });
  EXPECT_EQ(ReadFailure(wrong_type).code, db::ErrorCode::Internal);
  auto wrong_count = quota::LedgerTestPeer::Create([](const auto &) { return ReportedUsage(1, 0, 0); });
  EXPECT_EQ(ReadFailure(wrong_count).code, db::ErrorCode::Internal);
}

TEST(QuotaLedger, QueuesUnacknowledgedSettlementsAndRetriesInOrderWithOriginalArguments)
{
  notify::Service notifications({}, "127.0.0.1", 0);
  auto warning = std::make_unique<notify::RecordingChannel>();
  auto *recording = warning.get();
  notify::ServiceTestPeer::UseChannels(notifications, nullptr, std::move(warning), nullptr);
  std::mutex mutex;
  std::vector<std::vector<std::string>> attempts;
  std::vector<std::string> accepted;
  auto ledger = quota::LedgerTestPeer::Create([&](const auto &args) {
    if (args.at(7) != "settle") return UsageReply(13, 40);
    std::lock_guard<std::mutex> lock(mutex);
    attempts.push_back(args);
    if (attempts.size() == 1) return db::RedisReply{};
    if (attempts.size() == 2) return Integer(0);
    accepted.push_back(args.at(10));
    return Integer(1);
  }, &notifications);
  EXPECT_EQ(ledger.Notifications(), &notifications);
  ledger.Settle(7, 19, "first", {});
  EXPECT_EQ(ReadFailure(ledger).code, db::ErrorCode::Unavailable);
  ledger.Settle(7, 20, "second", {});
  EXPECT_EQ(ReadFailure(ledger).code, db::ErrorCode::Unavailable);

  notify::ServiceTestPeer::ProcessPending(notifications);
  ASSERT_EQ(recording->alerts.size(), 1U);
  EXPECT_EQ(recording->alerts.front().event.event_code, "quota_settlement_pending");
  EXPECT_EQ(recording->alerts.front().event.db_code, "internal");

  const auto readable = WaitForReadable(ledger);
  ASSERT_TRUE(readable);
  EXPECT_EQ(readable->personal.confirmed_tokens, 13U);
  std::lock_guard<std::mutex> lock(mutex);
  ASSERT_EQ(attempts.size(), 4U);
  EXPECT_EQ(attempts[1], attempts.front());
  EXPECT_EQ(attempts[2], attempts.front());
  EXPECT_EQ(accepted, (std::vector<std::string>{"19:first", "20:second"}));
}

TEST(QuotaLedger, ConcurrentSettlementFailuresOpenThePendingQueueOnlyOnce)
{
  notify::Service notifications({}, "127.0.0.1", 0);
  auto warning = std::make_unique<notify::RecordingChannel>();
  auto *recording = warning.get();
  notify::ServiceTestPeer::UseChannels(notifications, nullptr, std::move(warning), nullptr);
  std::promise<void> concurrent;
  auto both_in_redis = concurrent.get_future().share();
  std::atomic<int> writes{0};
  auto ledger = quota::LedgerTestPeer::Create([&](const auto &args) {
    const int settlement = args.at(10) == "19:parallel-first" ? 1 : 2;
    const int previous = writes.fetch_or(settlement);
    if (previous != 0 && previous != settlement && previous != 3) concurrent.set_value();
    if (both_in_redis.wait_for(4s) != std::future_status::ready)
      throw db::Error{db::ErrorCode::Timeout, "Two quota settlements did not reach Redis"};
    return Integer(0);
  }, &notifications);

  auto first = std::async(std::launch::async, [&] { ledger.Settle(7, 19, "parallel-first", {}); });
  auto second = std::async(std::launch::async, [&] { ledger.Settle(7, 20, "parallel-second", {}); });
  first.get();
  second.get();
  EXPECT_EQ(both_in_redis.wait_for(0s), std::future_status::ready);
  EXPECT_EQ(ReadFailure(ledger).code, db::ErrorCode::Unavailable);
  notify::ServiceTestPeer::ProcessPending(notifications);
  ASSERT_EQ(recording->alerts.size(), 1U);
  EXPECT_EQ(recording->alerts.front().event.event_code, "quota_settlement_pending");
}

TEST(QuotaLedger, DiscardsStaleReadIfSettlementQueuedAndRetriedWhileRedisWasReading)
{
  const quota::Ledger *active = nullptr;
  int reads = 0;
  std::atomic<int> settlements{0};
  auto ledger = quota::LedgerTestPeer::Create([&](const auto &args) {
    if (args.at(7) == "settle")
      return Integer(settlements.fetch_add(1) == 0 ? 0 : 1);
    if (++reads == 1)
    {
      active->Settle(7, 21, "overlapping-read", {});
      if (!WaitForReadable(*active)) throw std::runtime_error("queued quota settlement did not complete");
      return UsageReply(0, 0);
    }
    return UsageReply(39, 62);
  });
  active = &ledger;
  const auto current = ledger.Read(7);
  EXPECT_EQ(current.personal.confirmed_tokens, 39U);
  EXPECT_EQ(current.site.confirmed_tokens, 62U);
  EXPECT_EQ(reads, 3);
  EXPECT_EQ(settlements.load(), 2);
}

TEST(QuotaLedger, RejectsAReadIfAnUnacknowledgedSettlementAppearsDuringRedisCall)
{
  const quota::Ledger *active = nullptr;
  int reads = 0;
  auto ledger = quota::LedgerTestPeer::Create([&](const auto &args) {
    if (args.at(7) == "settle") return Integer(0);
    ++reads;
    active->Settle(7, 21, "competing-settlement", {});
    return UsageReply(0, 0);
  });
  active = &ledger;
  EXPECT_EQ(ReadFailure(ledger).code, db::ErrorCode::Unavailable);
  EXPECT_EQ(reads, 1);
}
} // namespace
