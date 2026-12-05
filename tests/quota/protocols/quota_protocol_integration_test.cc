#include "../../support/http_client.hpp"

#include <gtest/gtest.h>

#include <fstream>
#include <map>
#include <sstream>

namespace
{
using chat::test::Session;
using Json = nlohmann::json;
using Event = std::pair<std::string, Json>;

class ProtocolQuotaTest : public testing::Test
{
protected:
  void SetUp() override
  {
    const auto *trace_file = std::getenv("CHAT_TEST_QUOTA_CALLS");
    const auto *run = std::getenv("CHAT_TEST_QUOTA_RUN");
    ASSERT_NE(trace_file, nullptr);
    ASSERT_NE(run, nullptr);
    trace_ = trace_file;
    const auto username = std::string(run) + "_" + std::to_string(++next_user_);
    const auto response = chat_.Post("/api/auth/register",
                                     {{"username", username}, {"password", "isolated quota test password"}});
    ASSERT_EQ(response.status, 201) << response.body;
    chat_.SaveCookie(response);
  }

  Json Question(std::string_view text, bool stream = false)
  {
    const auto conversation = chat_.Post("/api/conversations", {{"title", text}});
    EXPECT_EQ(conversation.status, 201) << conversation.body;
    return {{"conversation_id", conversation.Json().at("conversation").at("id")},
            {"request_id", NewRequestId()}, {"provider", "deepseek"}, {"model", "deepseek-flash"},
            {"stream", stream}, {"content", text}};
  }

  std::string NewRequestId() { return "quota_" + std::to_string(++next_request_); }

  Json Generate(const Json &request, long status = 200)
  {
    const auto response = chat_.Post("/api/chat", request);
    EXPECT_EQ(response.status, status) << response.body;
    return response.Json();
  }

  std::vector<Event> Stream(const Json &request)
  {
    const auto response = chat_.Post("/api/chat", request);
    EXPECT_EQ(response.status, 200) << response.body;
    EXPECT_EQ(response.Header("Content-Type").find("text/event-stream"), 0u);
    std::istringstream wire(response.body);
    std::vector<Event> events;
    std::string event, line;
    while (std::getline(wire, line))
    {
      if (line.rfind("event: ", 0) == 0)
        event = line.substr(7);
      else if (line.rfind("data: ", 0) == 0)
        events.emplace_back(event, Json::parse(line.substr(6)));
    }
    return events;
  }

  Json Usage()
  {
    const auto response = chat_.Get("/api/token-usage");
    EXPECT_EQ(response.status, 200) << response.body;
    return response.Json().at("personal");
  }

  void Snapshot(std::uint64_t tokens, bool missing = false,
                std::uint64_t limit = 1'000'000, const Json &recover_at = nullptr)
  {
    const Json expected{{"confirmed_tokens", tokens}, {"limit", limit},
                        {"missing_usage", missing}, {"recover_at", recover_at}};
    EXPECT_EQ(Usage(), expected);
  }

  std::map<std::string, std::size_t> Calls() const
  {
    std::ifstream input(trace_);
    if (!input)
      throw std::runtime_error("could not open quota upstream capture");
    std::map<std::string, std::size_t> calls;
    std::string line;
    while (std::getline(input, line))
      ++calls[Json::parse(line).get<std::string>()];
    return calls;
  }

  std::size_t CallCount(const std::string &question) const
  {
    const auto calls = Calls();
    const auto entry = calls.find(question);
    return entry != calls.end() ? entry->second : 0u;
  }

  static std::vector<std::string> EventNames(const std::vector<Event> &events)
  {
    std::vector<std::string> names;
    for (const auto &[name, data] : events)
      names.push_back(name);
    return names;
  }

private:
  Session chat_;
  std::string trace_;
  static inline int next_user_ = 0;
  int next_request_ = 0;
};

class MessagesQuotaTest : public ProtocolQuotaTest {};
class MessagesQuotaLimitTest : public ProtocolQuotaTest {};
class ResponsesQuotaTest : public ProtocolQuotaTest {};
class ResponsesQuotaLimitTest : public ProtocolQuotaTest {};

TEST_F(MessagesQuotaLimitTest, CumulativeLimitAllowsReplayAndBlocksNewChat)
{
  const auto request = Question("cumulative", true);
  EXPECT_EQ(EventNames(Stream(request)), (std::vector<std::string>{"meta", "delta", "done"}));

  const auto recover_at = Usage().at("recover_at");
  ASSERT_TRUE(recover_at.is_number_integer());
  Snapshot(55, false, 55, recover_at);

  const auto replay = Stream(request);
  ASSERT_FALSE(replay.empty());
  EXPECT_EQ(replay.back().first, "done");
  Snapshot(55, false, 55, recover_at);

  const auto error = Generate(Question("blocked"), 429);
  EXPECT_EQ(error.at("code"), "personal_token_quota_exceeded");
  EXPECT_EQ(error.at("recover_at"), recover_at);
  EXPECT_EQ(Calls(), (std::map<std::string, std::size_t>{{"cumulative", 1}}));
}

TEST_F(MessagesQuotaTest, SettlesCompleteZeroAndPartialNonstreamSnapshots)
{
  Generate(Question("complete-body"));
  Snapshot(25);
  Generate(Question("zero-body"));
  Snapshot(25);
  Generate(Question("partial-body"));
  Snapshot(31, true);
}

TEST_F(MessagesQuotaTest, ChargesConfirmedUsageForNonstreamProtocolErrors)
{
  const auto error = Generate(Question("error-body"), 502);
  EXPECT_EQ(error.at("code"), "generation_failed");
  EXPECT_NE(error.at("error").get<std::string>().find("服务返回错误"), std::string::npos);
  Snapshot(13);
}

TEST_F(MessagesQuotaTest, PreservesPartialChargeFromCacheCreationDetails)
{
  Generate(Question("cache-creation-details"));
  Snapshot(24, true);
}

TEST_F(MessagesQuotaTest, MarksUsageMissingWhenFinalStreamOutputCountIsAbsent)
{
  EXPECT_EQ(EventNames(Stream(Question("no-final-output", true))),
            (std::vector<std::string>{"meta", "delta", "done"}));
  Snapshot(26, true);
}

TEST_F(MessagesQuotaTest, ChargesLatestUsageForInterruptedStreams)
{
  EXPECT_EQ(EventNames(Stream(Question("interrupted", true))),
            (std::vector<std::string>{"meta", "delta", "error"}));
  Snapshot(50, true);
}

TEST_F(MessagesQuotaTest, ChargesTerminalUsageCarriedByErrorEvent)
{
  EXPECT_EQ(EventNames(Stream(Question("error-stream", true))),
            (std::vector<std::string>{"meta", "delta", "error"}));
  Snapshot(54);
}

TEST_F(ResponsesQuotaTest, ReturnsTheSameReplyOnNonstreamReplayWithoutChargingTwice)
{
  const auto request = Question("nonstream");
  const auto reply = Generate(request);
  EXPECT_EQ(reply.at("reply"), "answer");
  EXPECT_EQ(reply.at("finish_reason"), "stop");
  Snapshot(18);

  EXPECT_EQ(Generate(request), reply);
  EXPECT_EQ(CallCount("nonstream"), 1u);
  Snapshot(18);
}

TEST_F(ResponsesQuotaLimitTest, ChargesBeforeCompletionAndReplaysWithoutCallingTheModel)
{
  const auto request = Question("stream", true);
  const auto initial = Stream(request);
  ASSERT_EQ(EventNames(initial), (std::vector<std::string>{"meta", "delta", "done"}));
  EXPECT_EQ(initial.back().second.at("finish_reason"), "stop");

  const auto recover_at = Usage().at("recover_at");
  ASSERT_TRUE(recover_at.is_number_integer());
  Snapshot(18, false, 18, recover_at);

  EXPECT_EQ(Stream(request), initial);
  EXPECT_EQ(CallCount("stream"), 1u);
  Snapshot(18, false, 18, recover_at);

  const auto error = Generate(Question("blocked"), 429);
  EXPECT_EQ(error.at("code"), "personal_token_quota_exceeded");
  EXPECT_EQ(error.at("recover_at"), recover_at);
  EXPECT_EQ(CallCount("blocked"), 0u);
}

TEST_F(ResponsesQuotaTest, ChargesIncompleteRepliesAndFreshRegenerationSeparately)
{
  auto request = Question("length", true);
  const auto received = Stream(request);
  ASSERT_EQ(EventNames(received), (std::vector<std::string>{"meta", "delta", "done"}));
  const auto &completion = received.back().second;
  EXPECT_EQ(completion.at("finish_reason"), "length");
  EXPECT_EQ(completion.at("truncated"), true);
  Snapshot(14);

  request.erase("content");
  request["request_id"] = NewRequestId();
  request["stream"] = false;
  request["regenerate_message_id"] = completion.at("user_message_id");
  const auto reply = Generate(request);
  EXPECT_NE(reply.at("assistant_message_id"), completion.at("assistant_message_id"));
  EXPECT_EQ(CallCount("length"), 2u);
  Snapshot(32);
}

TEST_F(ResponsesQuotaTest, IgnoresInvalidCountsInFailedStreamTerminalMetadata)
{
  const auto received = Stream(Question("upstream-failed", true));
  ASSERT_EQ(EventNames(received), (std::vector<std::string>{"meta", "delta", "error"}));
  EXPECT_EQ(received.back().second.at("code"), "generation_failed");
  Snapshot(8, true);
}

TEST_F(ResponsesQuotaTest, ChargesPartialUsageFromOnlyDetails)
{
  const auto received = Stream(Question("details-only", true));
  ASSERT_FALSE(received.empty());
  EXPECT_EQ(received.back().first, "done");
  Snapshot(13, true);
}

TEST_F(ResponsesQuotaTest, ChargesValidUsageBeforeRejectingMalformedBody)
{
  Generate(Question("bad-body"), 502);
  Snapshot(10);
}

TEST_F(ResponsesQuotaTest, MarksUsageMissingWhenNoCountsWereReported)
{
  const auto received = Stream(Question("not-reported", true));
  ASSERT_FALSE(received.empty());
  EXPECT_EQ(received.back().first, "done");
  Snapshot(0, true);
}

TEST_F(ResponsesQuotaTest, DistinguishesReportedZeroFromInterruptedBeforeUsage)
{
  const auto zero = Stream(Question("zero", true));
  ASSERT_FALSE(zero.empty());
  EXPECT_EQ(zero.back().first, "done");
  Snapshot(0);

  EXPECT_EQ(EventNames(Stream(Question("cutoff", true))),
            (std::vector<std::string>{"meta", "delta", "error"}));
  Snapshot(0, true);
}
} // namespace
