#include "ServerConfig.hpp"
#include "common/Crypto.hpp"
#include "db/Redis.hpp"
#include "quota/Ledger.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <thread>

namespace
{
using namespace std::chrono_literals;

std::int64_t NowMs()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

ai::TokenUsage Reported(std::uint64_t total)
{
  return {std::nullopt, std::nullopt, total};
}

class QuotaLedgerIntegration : public testing::Test
{
protected:
  void SetUp() override
  {
    const char *path = std::getenv("CHAT_TEST_CONFIG");
    ASSERT_TRUE(path && *path) << "Run the quota CTest entry to prepare an isolated Redis namespace.";
    const auto config = LoadServerConfig(path);
    ASSERT_EQ(config.auth.key_namespace.find("chat-regression:"), 0u);
    namespace_ = config.auth.key_namespace + ":ledger:" + crypto::Random(8);
    redis_ = std::make_unique<db::Redis>(config.redis);
  }

  db::RedisReply RedisCommand(const std::vector<std::string> &arguments)
  {
    auto lease = redis_->Acquire();
    if (const auto *error = std::get_if<db::Error>(&lease))
      throw std::runtime_error(error->message);
    auto result = std::get<db::Redis::Connection>(lease).Command(arguments);
    if (const auto *error = std::get_if<db::Error>(&result))
      throw std::runtime_error(error->message);
    return std::get<db::RedisReply>(std::move(result));
  }

  std::int64_t MoveSettlementNearExpiry(std::uint64_t user, const std::string &entry,
                                        std::chrono::milliseconds offset)
  {
    // Move existing fixture entries against the Redis clock and verify expiration through Ledger::Read.
    const auto script = R"lua(
local clock = redis.call('TIME')
local expires_at = clock[1] * 1000 + math.floor(clock[2] / 1000) + tonumber(ARGV[2])
for i = 1, 2 do
  if not redis.call('ZSCORE', KEYS[i], ARGV[1]) then return redis.error_reply('missing settlement') end
  redis.call('ZADD', KEYS[i], 'XX', expires_at - 86400000, ARGV[1])
end
return expires_at
)lua";
    const auto changed = RedisCommand({"EVAL", script, "2", namespace_ + ":personal:" + std::to_string(user) + ":times",
                                       namespace_ + ":site:times", entry, std::to_string(offset.count())});
    if (changed.type != db::RedisReply::Type::Integer)
      throw std::runtime_error("Redis did not return the adjusted expiration time");
    return changed.integer;
  }

  std::unique_ptr<db::Redis> redis_;
  std::string namespace_;
};

TEST_F(QuotaLedgerIntegration, SettlementIsIdempotentAcrossLedgerInstances)
{
  const quota::Ledger first(*redis_, namespace_, 100, 1000);
  const quota::Ledger second(*redis_, namespace_, 100, 1000);
  auto usage = first.Read(1);
  EXPECT_EQ(usage.personal.confirmed_tokens, 0u);
  EXPECT_EQ(usage.personal.limit, 100u);
  EXPECT_EQ(usage.site.confirmed_tokens, 0u);
  EXPECT_EQ(usage.site.limit, 1000u);

  first.Settle(1, 101, "initial", Reported(18));
  second.Settle(1, 101, "initial", Reported(99));
  second.Settle(1, 101, "continuation", Reported(4));
  first.Settle(2, 102, "initial", Reported(8));

  usage = second.Read(1);
  EXPECT_EQ(usage.personal.confirmed_tokens, 22u);
  EXPECT_EQ(usage.site.confirmed_tokens, 30u);
  EXPECT_FALSE(usage.personal.missing_usage);
  EXPECT_FALSE(usage.site.missing_usage);
  EXPECT_FALSE(usage.personal.recover_at);
  EXPECT_FALSE(usage.site.recover_at);
  const auto other = first.Read(2);
  EXPECT_EQ(other.personal.confirmed_tokens, 8u);
  EXPECT_EQ(other.site.confirmed_tokens, 30u);
}

TEST_F(QuotaLedgerIntegration, ChargesConfirmedTokensAndTracksMissingUsageInBothScopes)
{
  const quota::Ledger ledger(*redis_, namespace_, 100, 1000);
  ledger.Settle(1, 101, "unreported", {});
  auto usage = ledger.Read(1);
  EXPECT_EQ(usage.personal.confirmed_tokens, 0u);
  EXPECT_EQ(usage.site.confirmed_tokens, 0u);
  EXPECT_TRUE(usage.personal.missing_usage);
  EXPECT_TRUE(usage.site.missing_usage);

  ledger.Settle(1, 102, "partial", {3, 2, std::nullopt, true, false});
  ledger.Settle(2, 103, "reported-zero", Reported(0));
  ledger.Settle(2, 104, "complete-dimensions", {4, 2, std::nullopt});
  usage = ledger.Read(1);
  EXPECT_EQ(usage.personal.confirmed_tokens, 5u);
  EXPECT_TRUE(usage.personal.missing_usage);
  const auto other = ledger.Read(2);
  EXPECT_EQ(other.personal.confirmed_tokens, 6u);
  EXPECT_FALSE(other.personal.missing_usage);
  EXPECT_EQ(other.site.confirmed_tokens, 11u);
  EXPECT_TRUE(other.site.missing_usage);
}

TEST_F(QuotaLedgerIntegration, RecoveryReflectsTheFirstExpiryThatDropsEachScopeBelowItsLimit)
{
  const quota::Ledger ledger(*redis_, namespace_, 10, 15);
  ledger.Settle(1, 101, "first", {6, std::nullopt, std::nullopt});
  ledger.Settle(1, 102, "second", Reported(4));
  ledger.Settle(2, 103, "third", Reported(5));
  ledger.Settle(2, 104, "fourth", Reported(7));
  const auto personal_recovery = MoveSettlementNearExpiry(1, "101:first", 30s);
  const auto site_recovery = MoveSettlementNearExpiry(1, "102:second", 60s);
  MoveSettlementNearExpiry(2, "103:third", 90s);
  MoveSettlementNearExpiry(2, "104:fourth", 120s);

  auto usage = ledger.Read(1);
  EXPECT_EQ(usage.personal.confirmed_tokens, 10u);
  EXPECT_EQ(usage.personal.recover_at, personal_recovery);
  EXPECT_EQ(usage.site.confirmed_tokens, 22u);
  EXPECT_EQ(usage.site.recover_at, site_recovery);
  EXPECT_TRUE(usage.personal.missing_usage);
  EXPECT_TRUE(usage.site.missing_usage);

  const auto admission = ledger.Read(1, false);
  EXPECT_EQ(admission.personal.confirmed_tokens, 10u);
  EXPECT_EQ(admission.site.confirmed_tokens, 22u);
  EXPECT_FALSE(admission.personal.recover_at);
  EXPECT_FALSE(admission.site.recover_at);

  MoveSettlementNearExpiry(1, "101:first", -1ms);
  usage = ledger.Read(1);
  EXPECT_EQ(usage.personal.confirmed_tokens, 4u);
  EXPECT_FALSE(usage.personal.recover_at);
  EXPECT_FALSE(usage.personal.missing_usage);
  EXPECT_EQ(usage.site.confirmed_tokens, 16u);
  EXPECT_EQ(usage.site.recover_at, site_recovery);
  EXPECT_FALSE(usage.site.missing_usage);

  MoveSettlementNearExpiry(1, "102:second", -1ms);
  usage = ledger.Read(1);
  EXPECT_EQ(usage.personal.confirmed_tokens, 0u);
  EXPECT_EQ(usage.site.confirmed_tokens, 12u);
  EXPECT_FALSE(usage.site.recover_at);
  EXPECT_EQ(ledger.Read(2).personal.confirmed_tokens, 12u);
}

TEST_F(QuotaLedgerIntegration, FailsClosedDuringPartialSettlementAndRetriesWithoutDoubleCharging)
{
  const quota::Ledger ledger(*redis_, namespace_, 18, 18);
  const auto site_records = namespace_ + ":site:records";
  RedisCommand({"SET", site_records, "intentionally incompatible type"});
  const auto before_settlement = NowMs();
  ledger.Settle(1, 101, "first", Reported(18));
  const auto after_first = NowMs();
  ledger.Settle(1, 102, "queued", Reported(4));
  try
  {
    ledger.Read(1);
    ADD_FAILURE() << "Pending settlement left quota admission available";
  }
  catch (const db::Error &error)
  {
    EXPECT_EQ(error.code, db::ErrorCode::Unavailable) << error.message;
  }

  RedisCommand({"DEL", site_records});
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  std::optional<quota::UsageSnapshot> recovered;
  while (std::chrono::steady_clock::now() < deadline)
  {
    try
    {
      recovered = ledger.Read(1);
      break;
    }
    catch (const db::Error &error)
    {
      ASSERT_EQ(error.code, db::ErrorCode::Unavailable) << error.message;
    }
    std::this_thread::sleep_for(20ms);
  }
  ASSERT_TRUE(recovered) << "Pending settlements were not retried after Redis recovered";
  EXPECT_EQ(recovered->personal.confirmed_tokens, 22u);
  EXPECT_EQ(recovered->site.confirmed_tokens, 22u);
  ASSERT_TRUE(recovered->site.recover_at);
  const auto settled_at = *recovered->site.recover_at - 86'400'000;
  EXPECT_GE(settled_at, before_settlement);
  EXPECT_LE(settled_at, after_first);
}

TEST_F(QuotaLedgerIntegration, BoundsRecoveryAndPruningWorkWithoutReportingStaleTotals)
{
  const quota::Ledger ledger(*redis_, namespace_, 1, 1);
  for (std::uint64_t message = 1; message <= 2049; ++message)
    ledger.Settle(1, message, "active", Reported(1));
  const auto before = ledger.Read(1);
  EXPECT_EQ(before.personal.confirmed_tokens, 2049u);
  EXPECT_EQ(before.site.confirmed_tokens, 2049u);
  EXPECT_FALSE(before.personal.recover_at);
  EXPECT_FALSE(before.site.recover_at);

  const auto expire = R"lua(
local clock = redis.call('TIME')
local expired = clock[1] * 1000 + math.floor(clock[2] / 1000) - 86400001
for _, key in ipairs(KEYS) do
  for _, entry in ipairs(redis.call('ZRANGE', key, 0, -1)) do
    redis.call('ZADD', key, 'XX', expired, entry)
  end
end
return 1
)lua";
  RedisCommand({"EVAL", expire, "2", namespace_ + ":personal:1:times", namespace_ + ":site:times"});
  for (int check = 0; check < 2; ++check)
  {
    try
    {
      ledger.Read(1);
      ADD_FAILURE() << "Read returned a total while expired usage remained after a bounded prune";
    }
    catch (const db::Error &error)
    {
      EXPECT_EQ(error.code, db::ErrorCode::Unavailable) << error.message;
    }
  }
  const auto after = ledger.Read(1);
  EXPECT_EQ(after.personal.confirmed_tokens, 0u);
  EXPECT_EQ(after.site.confirmed_tokens, 0u);
  EXPECT_FALSE(after.personal.recover_at);
  EXPECT_FALSE(after.site.recover_at);
}
} // namespace
