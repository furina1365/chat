#include "rolling_quota.hpp"

#include "db/Redis.hpp"

#include <future>

namespace
{
using namespace chat::test;
using namespace std::chrono_literals;

constexpr auto kPersonalLimit = 1'000'000;
constexpr auto kSiteLimit = 2'000'000;
constexpr auto kCappedSiteLimit = 18;

class SiteRollingQuotaTest : public RollingQuotaTest
{
protected:
  SiteRollingQuotaTest() : secondary_(QuotaPort("CHAT_TEST_SECOND_PORT")) {}

  void SetUp() override
  {
    ASSERT_NO_FATAL_FAILURE(RollingQuotaTest::SetUp());
    secondary_.Register();
  }

  void ExpectUsage(const QuotaAccount &account, std::uint64_t personal, std::uint64_t site,
                   bool personal_missing = false, bool site_missing = false, std::uint64_t site_limit = kSiteLimit)
  {
    const QuotaJson expected{
        {"personal", QuotaView(personal, kPersonalLimit, personal_missing)},
        {"site", QuotaView(site, site_limit, site_missing)}};
    EXPECT_EQ(account.Usage(), expected);
  }

  static void ExpectSiteRejection(const QuotaJson &error, const QuotaJson &recover_at)
  {
    EXPECT_EQ(error.at("code"), "site_token_quota_exceeded");
    EXPECT_EQ(error.at("recover_at"), recover_at);
  }

  std::string SiteKey(const char *suffix)
  {
    OpenRedisFixture();
    return quota_namespace_ + ":site:" + suffix;
  }

  std::string PersonalTimes(const QuotaAccount &account)
  {
    OpenRedisFixture();
    return quota_namespace_ + ":personal:" + account.Me().at("id").get<std::string>() + ":times";
  }

  db::RedisReply RedisCommand(const std::vector<std::string> &arguments)
  {
    OpenRedisFixture();
    auto acquired = redis_->Acquire();
    if (const auto *error = std::get_if<db::Error>(&acquired))
      throw std::runtime_error("Redis fixture connection failed: " + error->message);
    auto result = std::get<db::Redis::Connection>(acquired).Command(arguments);
    if (const auto *error = std::get_if<db::Error>(&result))
      throw std::runtime_error("Redis fixture command failed: " + error->message);
    return std::get<db::RedisReply>(std::move(result));
  }

  QuotaAccount secondary_;

private:
  void OpenRedisFixture()
  {
    if (redis_)
      return;
    std::ifstream input(RequiredEnv("CHAT_TEST_QUOTA_REDIS"));
    if (!input)
      throw std::runtime_error("could not open the rolling-quota Redis configuration");
    const auto values = QuotaJson::parse(input);
    quota_namespace_ = values.at("namespace").get<std::string>();
    if (quota_namespace_.rfind("chat-regression:", 0) != 0)
      throw std::runtime_error("rolling-quota mutations require an isolated namespace");

    db::RedisConfig config;
    config.port = values.at("port").get<std::uint16_t>();
    config.username = values.at("username").get<std::string>();
    config.password = values.at("password").get<std::string>();
    config.pool_size = 1;
    redis_ = std::make_unique<db::Redis>(config);
  }

  std::string quota_namespace_;
  std::unique_ptr<db::Redis> redis_;
};

TEST_F(SiteRollingQuotaTest, SharedUsage)
{
  ExpectUsage(primary_, 0, 0);
  ExpectUsage(secondary_, 0, 0);

  const auto request = primary_.Question("nonstream");
  const auto reply = primary_.Generate(request);
  ExpectUsage(primary_, 18, 18);
  ExpectUsage(secondary_, 0, 18);

  EXPECT_EQ(primary_.Generate(request), reply);
  EXPECT_EQ(CallCount("nonstream"), 1u);
  ExpectUsage(primary_, 18, 18);

  const auto events = EventNames(secondary_.Stream(secondary_.Question("missing", true)));
  ASSERT_FALSE(events.empty());
  EXPECT_EQ(events.back(), "done");
  ExpectUsage(primary_, 18, 18, false, true);
  ExpectUsage(secondary_, 0, 18, true, true);

  auto other = secondary_.Question("other-user");
  other["request_id"] = request.at("request_id");
  secondary_.Generate(other);
  ExpectUsage(primary_, 18, 36, false, true);
  ExpectUsage(secondary_, 18, 36, true, true);
}

TEST_F(SiteRollingQuotaTest, SiteLimit)
{
  QuotaAccount queued_user(primary_port_);
  queued_user.Register();
  const auto waiting = queued_user.Question("worker-queued", true);
  const auto first = primary_.Question("worker-first", true);
  const auto second = primary_.Question("worker-second", true);
  auto first_stream = std::async(std::launch::async, [&] { return primary_.Stream(first); });
  auto second_stream = std::async(std::launch::async, [&] { return primary_.Stream(second); });
  ASSERT_TRUE(Await([&] { return Arrived("worker-first") && Arrived("worker-second"); }, 3s));

  auto waiting_stream = std::async(std::launch::async, [&] { return queued_user.Stream(waiting); });
  ASSERT_TRUE(Await([&] { return queued_user.HasActiveReply(waiting); }, 3s));

  const auto charged = secondary_.Question("capped");
  const auto reply = secondary_.Generate(charged);
  const auto snapshot = queued_user.Usage();
  const auto &recover_at = snapshot.at("site").at("recover_at");
  ASSERT_TRUE(recover_at.is_number_integer());
  const auto now = QuotaNow();
  EXPECT_EQ(snapshot.at("personal").at("confirmed_tokens"), 0);
  EXPECT_EQ(snapshot.at("site"), QuotaView(18, kCappedSiteLimit, false, recover_at));
  EXPECT_GT(recover_at.get<std::int64_t>(), now + kQuotaWindow - 5000);
  EXPECT_LE(recover_at.get<std::int64_t>(), now + kQuotaWindow);

  ExpectSiteRejection(queued_user.Generate(queued_user.Question("blocked-new"), 429), recover_at);
  ExpectSiteRejection(secondary_.Generate(secondary_.Regenerate(charged, reply), 429), recover_at);
  ExpectSiteRejection(secondary_.Generate(secondary_.Continue(charged, reply), 429), recover_at);
  EXPECT_EQ(secondary_.Generate(charged), reply);

  Release("worker-first");
  const auto first_events = EventNames(first_stream.get());
  ASSERT_FALSE(first_events.empty());
  EXPECT_EQ(first_events.back(), "done");

  const auto waiting_events = waiting_stream.get();
  ASSERT_FALSE(waiting_events.empty());
  EXPECT_EQ(waiting_events.back().first, "error");
  const auto latest = queued_user.Usage();
  ExpectSiteRejection(waiting_events.back().second, latest.at("site").at("recover_at"));
  EXPECT_EQ(latest.at("site").at("confirmed_tokens"), 36);

  Release("worker-second");
  const auto second_events = EventNames(second_stream.get());
  ASSERT_FALSE(second_events.empty());
  EXPECT_EQ(second_events.back(), "done");

  const auto history = queued_user.History(waiting);
  EXPECT_TRUE(history.at("conversation").at("active_message_id").is_null());
  EXPECT_EQ(history.at("messages").back().at("state"), "failed");
  const auto settled = queued_user.Usage();
  EXPECT_EQ(settled.at("personal").at("confirmed_tokens"), 0);
  EXPECT_EQ(settled.at("site").at("confirmed_tokens"), 54);
  EXPECT_GE(settled.at("site").at("recover_at"), recover_at);
  EXPECT_EQ(Calls(), (std::map<std::string, std::size_t>{{"worker-first", 1}, {"worker-second", 1}, {"capped", 1}}));
}

TEST_F(SiteRollingQuotaTest, RejectedContinuation)
{
  const auto original = secondary_.Question("capped");
  const auto reply = secondary_.Generate(original);
  const auto before = secondary_.History(original);
  auto waiting = secondary_.Continue(original, reply, true);
  const auto first = secondary_.Question("worker-first", true);
  const auto second = secondary_.Question("worker-second", true);
  auto first_stream = std::async(std::launch::async, [&] { return secondary_.Stream(first); });
  auto second_stream = std::async(std::launch::async, [&] { return secondary_.Stream(second); });
  ASSERT_TRUE(Await([&] { return Arrived("worker-first") && Arrived("worker-second"); }, 3s));

  auto waiting_stream = std::async(std::launch::async, [&] { return secondary_.Stream(waiting); });
  ASSERT_TRUE(Await([&] { return secondary_.HasActiveReply(waiting); }, 3s));

  Release("worker-first");
  const auto first_events = EventNames(first_stream.get());
  ASSERT_FALSE(first_events.empty());
  EXPECT_EQ(first_events.back(), "done");
  const auto waiting_events = waiting_stream.get();
  ASSERT_FALSE(waiting_events.empty());
  EXPECT_EQ(waiting_events.back().first, "error");
  EXPECT_EQ(waiting_events.back().second.at("code"), "site_token_quota_exceeded");
  EXPECT_EQ(secondary_.History(original), before);

  Release("worker-second");
  const auto second_events = EventNames(second_stream.get());
  ASSERT_FALSE(second_events.empty());
  EXPECT_EQ(second_events.back(), "done");
  EXPECT_EQ(CallCount("continued-capped"), 0u);

  EXPECT_EQ(RedisCommand({"DEL", SiteKey("times"), SiteKey("records")}).integer, 2);
  waiting["stream"] = false;
  const auto continued = secondary_.Generate(waiting);
  EXPECT_EQ(continued.at("assistant_message_id"), reply.at("assistant_message_id"));
  EXPECT_EQ(continued.at("reply"), "answeranswer");
  EXPECT_EQ(CallCount("continued-capped"), 1u);
}

TEST_F(SiteRollingQuotaTest, SettlementRetry)
{
  const auto first = primary_.Question("worker-first", true);
  auto stream = std::async(std::launch::async, [&] { return primary_.Stream(first); });
  ASSERT_TRUE(Await([&] { return Arrived("worker-first"); }, 3s));

  const auto records = SiteKey("records");
  EXPECT_EQ(RedisCommand({"SET", records, "test settlement error"}).text, "OK");
  const auto before_settle = QuotaNow();
  Release("worker-first");
  const auto events = EventNames(stream.get());
  ASSERT_FALSE(events.empty());
  EXPECT_EQ(events.back(), "done");

  const auto error = primary_.Generate(primary_.Question("blocked-during-retry"), 503);
  EXPECT_EQ(error.at("code"), "token_usage_unavailable");
  EXPECT_EQ(CallCount("blocked-during-retry"), 0u);
  std::this_thread::sleep_for(1200ms);
  const auto before_recovery = QuotaNow();
  EXPECT_EQ(RedisCommand({"DEL", records}).integer, 1);
  ASSERT_TRUE(Await([&] { return RedisCommand({"HGET", records, "tokens"}).text == "18"; }, 5s));

  const auto snapshot = primary_.Usage();
  EXPECT_EQ(snapshot.at("personal").at("confirmed_tokens"), 18);
  EXPECT_EQ(snapshot.at("site").at("confirmed_tokens"), 18);
  const auto &recover_at = snapshot.at("site").at("recover_at");
  ASSERT_TRUE(recover_at.is_number_integer());
  EXPECT_GE(recover_at.get<std::int64_t>() - kQuotaWindow, before_settle);
  EXPECT_LT(recover_at.get<std::int64_t>() - kQuotaWindow, before_recovery);
  ExpectSiteRejection(secondary_.Generate(secondary_.Question("blocked-after-retry"), 429), recover_at);
}

TEST_F(SiteRollingQuotaTest, BoundedRecovery)
{
  // Populate the isolated site window with a mixture of live and expired charges.
  const auto script = R"lua(
local clock = redis.call('TIME')
local now = clock[1] * 1000 + math.floor(clock[2] / 1000)
for i = 1, 2900 do
  local score = i <= 700 and now - 86401000 or now
  local id = 'test:' .. i
  redis.call('ZADD', KEYS[1], score, id)
  redis.call('HSET', KEYS[2], id, '1:0')
end
redis.call('HSET', KEYS[2], 'tokens', 2900)
return 1
)lua";
  EXPECT_EQ(RedisCommand({"EVAL", script, "2", SiteKey("times"), SiteKey("records")}).integer, 1);
  EXPECT_EQ(primary_.Usage().at("site"), QuotaView(2200, kCappedSiteLimit));

  const auto error = primary_.Generate(primary_.Question("blocked-without-estimate"), 429);
  EXPECT_EQ(error.at("code"), "site_token_quota_exceeded");
  EXPECT_FALSE(error.contains("recover_at"));
  EXPECT_TRUE(Calls().empty());
}

TEST_F(SiteRollingQuotaTest, RollingExpiry)
{
  const auto events = EventNames(primary_.Stream(primary_.Question("missing", true)));
  ASSERT_FALSE(events.empty());
  EXPECT_EQ(events.back(), "done");
  primary_.Generate(primary_.Question("body-error"), 502);
  secondary_.Generate(secondary_.Question("other-user"));

  // Age only HTTP-created records, using Redis's clock and the production 24-hour window.
  const auto script = R"lua(
local clock = redis.call('TIME')
local now = clock[1] * 1000 + math.floor(clock[2] / 1000)
for i = 1, 2 do
  local score = now - 86400000 + tonumber(ARGV[i])
  for _, member in ipairs(redis.call('ZRANGE', KEYS[i], 0, -1)) do
    redis.call('ZADD', KEYS[i], 'XX', score, member)
    redis.call('ZADD', KEYS[3], 'XX', score, member)
  end
end
return now + tonumber(ARGV[2])
)lua";
  const auto recovery = RedisCommand({"EVAL", script, "3", PersonalTimes(primary_), PersonalTimes(secondary_),
                                       SiteKey("times"), "1500", "4500"});
  ASSERT_EQ(recovery.type, db::RedisReply::Type::Integer);
  auto snapshot = primary_.Usage();
  EXPECT_EQ(snapshot.at("personal"), QuotaView(9, kPersonalLimit, true));
  EXPECT_EQ(snapshot.at("site"), QuotaView(27, kCappedSiteLimit, true, recovery.integer));
  const auto rejected = primary_.Question("allowed-after-expiry");

  ASSERT_TRUE(Await([&] {
    snapshot = primary_.Usage();
    return snapshot.at("site").at("confirmed_tokens") == 18;
  }, 4s));
  EXPECT_EQ(snapshot.at("personal"), QuotaView(0, kPersonalLimit));
  EXPECT_FALSE(snapshot.at("site").at("missing_usage").get<bool>());
  EXPECT_EQ(secondary_.Usage().at("personal").at("confirmed_tokens"), 18);
  ExpectSiteRejection(primary_.Generate(rejected, 429), recovery.integer);

  ASSERT_TRUE(Await([&] { return secondary_.Usage().at("site").at("confirmed_tokens") == 0; }, 5s));
  ExpectUsage(secondary_, 0, 0, false, false, kCappedSiteLimit);
  ExpectUsage(primary_, 0, 0, false, false, kCappedSiteLimit);
  primary_.Generate(rejected);
  EXPECT_EQ(CallCount("allowed-after-expiry"), 1u);
}
} // namespace
