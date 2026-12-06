#include "rolling_quota.hpp"

#include <future>

namespace
{
using namespace chat::test;
using namespace std::chrono_literals;

using PersonalRollingQuotaTest = RollingQuotaTest;

TEST_F(PersonalRollingQuotaTest, Nonstream)
{
  QuotaAccount anonymous(primary_port_);
  anonymous.Usage(401);
  EXPECT_EQ(primary_.Usage().at("personal"), QuotaView(0, 1'000'000));
  const auto request = primary_.Question("nonstream");
  const auto original = primary_.Generate(request);
  EXPECT_EQ(primary_.Usage().at("personal"), QuotaView(18, 1'000'000));
  EXPECT_EQ(primary_.Generate(request), original);
  EXPECT_EQ(primary_.Usage().at("personal"), QuotaView(18, 1'000'000));
  EXPECT_EQ(CallCount("nonstream"), 1u);
}

TEST_F(PersonalRollingQuotaTest, PersonalLimit)
{
  const auto request = primary_.Question("capped");
  const auto reply = primary_.Generate(request);
  const auto recovered = primary_.Usage().at("personal").at("recover_at");
  ASSERT_TRUE(recovered.is_number_integer());
  const auto now = QuotaNow();
  EXPECT_GT(recovered.get<std::int64_t>(), now + kQuotaWindow - 5000);
  EXPECT_LE(recovered.get<std::int64_t>(), now + kQuotaWindow);
  EXPECT_EQ(primary_.Usage().at("personal"), QuotaView(18, 18, false, recovered));
  EXPECT_EQ(primary_.Generate(request), reply);
  EXPECT_EQ(CallCount("capped"), 1u);

  const auto next = primary_.Question("blocked-new");
  for (const auto &action : {next, primary_.Regenerate(request, reply), primary_.Continue(request, reply)})
  {
    const auto error = primary_.Generate(action, 429);
    EXPECT_EQ(error.at("code"), "personal_token_quota_exceeded");
    EXPECT_EQ(error.at("recover_at"), recovered);
  }
  EXPECT_TRUE(primary_.History(next).at("messages").empty());
  const auto history = primary_.History(request);
  const auto &answer = history.at("messages").back();
  EXPECT_EQ(answer.at("state"), "completed");
  EXPECT_EQ(answer.at("continue_from"), request.at("request_id"));
  EXPECT_EQ(Calls(), (std::map<std::string, std::size_t>{{"capped", 1}}));
  EXPECT_EQ(primary_.Usage().at("personal"), QuotaView(18, 18, false, recovered));

  QuotaAccount other_device(primary_port_);
  other_device.Login(primary_.Me().at("username").get<std::string>());
  EXPECT_EQ(other_device.Usage().at("personal"), QuotaView(18, 18, false, recovered));

  QuotaAccount other_user(primary_port_);
  other_user.Register();
  EXPECT_EQ(other_user.Usage().at("personal"), QuotaView(0, 18));
  other_user.Generate(other_user.Question("other-user"));
  EXPECT_EQ(CallCount("other-user"), 1u);
}

TEST_F(PersonalRollingQuotaTest, StreamUsage)
{
  const struct {
    const char *case_name;
    std::uint64_t total;
    bool missing;
  } cases[] = {{"detached", 18, false}, {"with-choices", 36, false}, {"missing", 36, true}};
  for (const auto &c : cases)
  {
    SCOPED_TRACE(c.case_name);
    EXPECT_EQ(EventNames(primary_.Stream(primary_.Question(c.case_name, true))),
              (std::vector<std::string>{"meta", "delta", "done"}));
    EXPECT_EQ(primary_.Usage().at("personal"), QuotaView(c.total, 1'000'000, c.missing));
  }
}

TEST_F(PersonalRollingQuotaTest, ErrorUsage)
{
  primary_.Generate(primary_.Question("body-error"), 502);
  EXPECT_EQ(primary_.Usage().at("personal"), QuotaView(9, 1'000'000, true));
  EXPECT_EQ(EventNames(primary_.Stream(primary_.Question("asynchronous-error", true))),
            (std::vector<std::string>{"meta", "delta", "error"}));
  EXPECT_EQ(primary_.Usage().at("personal"), QuotaView(17, 1'000'000, true));
}

TEST_F(PersonalRollingQuotaTest, DetailUsage)
{
  const auto events = primary_.Stream(primary_.Question("details-after-totals", true));
  ASSERT_FALSE(events.empty());
  EXPECT_EQ(events.back().first, "done");
  EXPECT_EQ(primary_.Usage().at("personal"), QuotaView(18, 1'000'000));
  primary_.Generate(primary_.Question("detail-only"));
  EXPECT_EQ(primary_.Usage().at("personal"), QuotaView(34, 1'000'000, true));
}

TEST_F(PersonalRollingQuotaTest, QueuedLimit)
{
  const auto first = primary_.Question("worker-first", true);
  const auto second = primary_.Question("worker-second", true);
  const auto waiting = primary_.Question("worker-queued", true);
  auto first_stream = std::async(std::launch::async, [&] { return primary_.Stream(first); });
  auto second_stream = std::async(std::launch::async, [&] { return primary_.Stream(second); });
  ASSERT_TRUE(Await([&] { return Arrived("worker-first") && Arrived("worker-second"); }, 3s));
  auto waiting_stream = std::async(std::launch::async, [&] { return primary_.Stream(waiting); });
  ASSERT_TRUE(Await([&] { return primary_.HasActiveReply(waiting); }, 3s));

  Release("worker-first");
  const auto first_events = first_stream.get();
  ASSERT_FALSE(first_events.empty());
  EXPECT_EQ(first_events.back().first, "done");
  const auto waiting_events = waiting_stream.get();
  ASSERT_FALSE(waiting_events.empty());
  EXPECT_EQ(waiting_events.back().first, "error");
  const auto &rejection = waiting_events.back().second;
  EXPECT_EQ(rejection.at("code"), "personal_token_quota_exceeded");
  EXPECT_EQ(CallCount("worker-queued"), 0u);
  EXPECT_EQ(primary_.Usage().at("personal"), QuotaView(18, 18, false, rejection.at("recover_at")));

  Release("worker-second");
  const auto second_events = second_stream.get();
  ASSERT_FALSE(second_events.empty());
  EXPECT_EQ(second_events.back().first, "done");
  const auto history = primary_.History(waiting);
  EXPECT_TRUE(history.at("conversation").at("active_message_id").is_null());
  EXPECT_EQ(history.at("messages").back().at("state"), "failed");
  const auto usage = primary_.Usage().at("personal");
  EXPECT_EQ(usage, QuotaView(36, 18, false, usage.at("recover_at")));
  EXPECT_GE(usage.at("recover_at"), rejection.at("recover_at"));
}
} // namespace
