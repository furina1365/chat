#include "chat_test_client.hpp"

#include <gtest/gtest.h>

namespace
{
using namespace chat::test;

std::string Repeat(std::string_view text, std::size_t count)
{
  std::string repeated;
  repeated.reserve(text.size() * count);
  for (std::size_t i = 0; i < count; ++i)
    repeated += text;
  return repeated;
}

Json Question(const std::string &conversation, const std::string &scenario, bool streaming)
{
  return {{"conversation_id", conversation}, {"request_id", crypto::Random(16)}, {"provider", "local-test"},
          {"model", "long-timeout"}, {"stream", streaming}, {"content", scenario}};
}

class StreamSizeLimits : public testing::Test
{
protected:
  void CheckStream(const std::string &scenario, const std::string &content, const std::string &reasoning,
                   const std::string &error = {}, const std::string &finish_reason = "stop") const
  {
    const auto conversation = chat.Conversation(scenario);
    const auto events = chat.Complete(Question(conversation, scenario, true));
    const auto expected_terminal = error.empty() ? "done" : "error";
    ASSERT_GE(events.size(), 2u);
    ASSERT_EQ(events.front().first, "meta");
    EXPECT_EQ(events.back().first, expected_terminal);
    std::string streamed_content;
    std::string streamed_reasoning;
    for (auto it = events.begin() + 1; it != events.end() - 1; ++it)
    {
      const auto &[kind, data] = *it;
      if (kind == "delta")
        streamed_content += data.at("text").get_ref<const std::string &>();
      else if (kind == "reasoning_delta")
        streamed_reasoning += data.at("text").get_ref<const std::string &>();
      else
        ADD_FAILURE() << "unexpected SSE event between meta and " << expected_terminal << ": " << kind;
    }
    EXPECT_TRUE(streamed_content == content) << "streamed " << streamed_content.size() << " bytes of content";
    EXPECT_TRUE(streamed_reasoning == reasoning) << "streamed " << streamed_reasoning.size() << " bytes of reasoning";
    const auto &terminal = events.back().second;
    if (error.empty())
    {
      EXPECT_EQ(terminal.at("finish_reason"), finish_reason);
      EXPECT_EQ(terminal.at("truncated"), false);
    }
    else
    {
      EXPECT_EQ(terminal, (Json{{"code", "generation_failed"}, {"error", error}}));
    }

    const auto saved = chat.History(conversation);
    EXPECT_TRUE(saved.at("conversation").at("active_message_id").is_null());
    const auto &messages = saved.at("messages");
    const auto &assistant_id = events.front().second.at("assistant_message_id");
    const auto reply = std::find_if(messages.begin(), messages.end(), [&](const auto &item) {
      return item.at("id") == assistant_id;
    });
    ASSERT_NE(reply, messages.end()) << assistant_id;
    EXPECT_EQ(reply->at("state"), error.empty() ? "completed" : "failed");
    EXPECT_EQ(reply->at("error"), error);
    if (error.empty())
    {
      EXPECT_EQ(reply->at("finish_reason"), finish_reason);
    }
    EXPECT_TRUE(reply->at("content") == content);
    EXPECT_TRUE(reply->at("reasoning") == reasoning);
  }

  ChatClient chat = ChatClient::FromEnvironment();
};

TEST_F(StreamSizeLimits, ManySmallEvents)
{
  CheckStream("many-small-events", std::string(1024, 'a'), "");
}

TEST_F(StreamSizeLimits, RawByteLimit)
{
  CheckStream("raw-limit", "accepted", "", "模型 SSE 流超过大小限制。");
}

TEST_F(StreamSizeLimits, EventByteLimit)
{
  CheckStream("event-limit", "accepted", "also accepted", "模型 SSE 事件超过大小限制。");
}

TEST_F(StreamSizeLimits, CombinedTextLimit)
{
  const auto reasoning_segment = Repeat("思", 21845) + ".";
  ASSERT_EQ(reasoning_segment.size(), 64u * 1024);
  CheckStream("text-limit", std::string(2 * 1024 * 1024, 'a'), Repeat(reasoning_segment, 32),
              "模型回复正文与思考合计超过大小限制。");
}

TEST_F(StreamSizeLimits, RefusalAtTextLimit)
{
  const auto reasoning_segment = Repeat("思", 21845) + ".";
  ASSERT_EQ(reasoning_segment.size(), 64u * 1024);
  CheckStream("refusal-at-text-limit", "", Repeat(reasoning_segment, 64), {}, "refusal");
}

TEST_F(StreamSizeLimits, JsonByteLimit)
{
  for (const auto &[scenario, status] : {std::pair{"json-within-limit", 200}, std::pair{"json-limit", 502}})
  {
    SCOPED_TRACE(scenario);
    const auto conversation = chat.Conversation(scenario);
    const auto result = chat.Post("/api/chat", Question(conversation, scenario, false), status);
    const auto saved = chat.History(conversation);
    EXPECT_TRUE(saved.at("conversation").at("active_message_id").is_null());
    const auto &reply = saved.at("messages").back();
    if (status == 200)
    {
      EXPECT_EQ(result.at("reply"), "reply");
      EXPECT_EQ(reply.at("content"), "reply");
      EXPECT_EQ(reply.at("state"), "completed");
    }
    else
    {
      constexpr auto error = "模型响应超过大小限制。";
      EXPECT_EQ(result, (Json{{"code", "generation_failed"}, {"error", error}}));
      EXPECT_EQ(reply.at("state"), "failed");
      EXPECT_EQ(reply.at("error"), error);
      EXPECT_EQ(reply.at("content"), "");
    }
  }
}
} // namespace
