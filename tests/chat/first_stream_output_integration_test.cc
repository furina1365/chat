#include "chat_test_client.hpp"

#include <gtest/gtest.h>

namespace
{
using namespace chat::test;

constexpr auto fragment = "first fragment";

Json Question(const std::string &conversation, const std::string &name)
{
  return {{"conversation_id", conversation}, {"request_id", crypto::Random(16)}, {"provider", "local-test"},
          {"model", "long-timeout"}, {"stream", true}, {"content", name}};
}

Json Regenerate(const std::string &conversation, const Json &question)
{
  auto body = Question(conversation, {});
  body.erase("content");
  body["regenerate_message_id"] = question.at("id");
  return body;
}

class FirstOutput : public testing::TestWithParam<const char *>
{
protected:
  ChatClient chat = ChatClient::FromEnvironment();
};

TEST_P(FirstOutput, PersistsBeforeSendingDeltaAndRetainsTextAfterDisconnect)
{
  const std::string scenario = GetParam();
  const bool reasoning = scenario == "first-reasoning";
  const std::string field = reasoning ? "reasoning" : "content";
  const std::string event = reasoning ? "reasoning_delta" : "delta";
  const std::string prefix = scenario == "first-after-whitespace" ? " \n\t" : "";
  const auto conversation = chat.Conversation(scenario);
  {
    auto wire = chat.Stream(Question(conversation, scenario));
    const auto [type, meta] = wire.Read();
    ASSERT_EQ(type, "meta");
    if (!prefix.empty())
    {
      EXPECT_EQ(wire.Read(), (Event{event, {{"text", prefix}}}));
    }
    EXPECT_EQ(wire.Read(), (Event{event, {{"text", fragment}}}));
    const auto in_progress = chat.Latest(conversation);
    EXPECT_EQ(in_progress.at("id"), meta.at("assistant_message_id"));
    EXPECT_EQ(in_progress.at(field), prefix + fragment);
  }
  const auto finished = chat.Settled(conversation).at("messages").back();
  EXPECT_EQ(finished.at("state"), "interrupted");
  EXPECT_EQ(finished.at(field), prefix + fragment);
}

INSTANTIATE_TEST_SUITE_P(FirstFragment, FirstOutput,
                         testing::Values("first-reasoning", "first-content", "first-after-whitespace"));

class FirstOutputLength : public testing::TestWithParam<bool> {};
TEST_P(FirstOutputLength, CommitsTheTruncationBeforeEmittingTheTerminalEvent)
{
  auto chat = ChatClient::FromEnvironment();
  const bool reasoning = GetParam();
  const std::string scenario = reasoning ? "length-reasoning" : "length-content";
  const auto conversation = chat.Conversation(scenario);
  auto wire = chat.Stream(Question(conversation, scenario));
  EXPECT_EQ(wire.Read().first, "meta");
  EXPECT_EQ(wire.Read(), (Event{reasoning ? "reasoning_delta" : "delta", {{"text", fragment}}}));

  const auto [terminal, payload] = wire.Read();
  const auto saved = chat.History(conversation);
  EXPECT_TRUE(saved.at("conversation").at("active_message_id").is_null());
  const auto &answer = saved.at("messages").back();
  if (reasoning)
  {
    EXPECT_EQ(terminal, "error");
    EXPECT_NE(payload.at("error").get<std::string>().find("长度上限"), std::string::npos);
    EXPECT_EQ(answer.at("state"), "failed");
    EXPECT_EQ(answer.at("reasoning"), fragment);
    EXPECT_EQ(answer.at("error"), payload.at("error"));
    EXPECT_EQ(answer.at("content"), "");
  }
  else
  {
    EXPECT_EQ(terminal, "done");
    EXPECT_EQ(payload.at("finish_reason"), "length");
    EXPECT_EQ(payload.at("truncated"), true);
    EXPECT_EQ(answer.at("state"), "completed");
    EXPECT_EQ(answer.at("content"), fragment);
  }
  EXPECT_EQ(answer.at("finish_reason"), "length");
  EXPECT_EQ(answer.at("truncated"), true);
  EXPECT_FALSE(wire.Next());
}

INSTANTIATE_TEST_SUITE_P(Length, FirstOutputLength, testing::Bool());

class FirstOutputUnexpectedEnd : public testing::TestWithParam<const char *> {};
TEST_P(FirstOutputUnexpectedEnd, PreservesFragmentAndAnnouncedReasonOnUnexpectedEnd)
{
  auto chat = ChatClient::FromEnvironment();
  const std::string scenario = GetParam();
  const auto conversation = chat.Conversation(scenario);
  auto wire = chat.Stream(Question(conversation, scenario));
  EXPECT_EQ(wire.Read().first, "meta");
  EXPECT_EQ(wire.Read(), (Event{"delta", {{"text", fragment}}}));
  const auto [terminal, payload] = wire.Read();
  EXPECT_EQ(terminal, "error");
  EXPECT_EQ(payload.at("error"), "模型流意外中断，请重试。");
  const auto answer = chat.Latest(conversation);
  EXPECT_EQ(answer.at("state"), "failed");
  EXPECT_EQ(answer.at("content"), fragment);
  EXPECT_EQ(answer.at("error"), payload.at("error"));
  EXPECT_EQ(answer.at("finish_reason"), "length");
}

INSTANTIATE_TEST_SUITE_P(Interruption, FirstOutputUnexpectedEnd, testing::Values("unexpected-end", "short-body"));

TEST(FirstOutputRecovery, RetainsQuestionAndFailureWhenNoFragmentsArrive)
{
  auto chat = ChatClient::FromEnvironment();
  const std::string scenario = "zero-output";
  const auto conversation = chat.Conversation(scenario);
  const auto events = chat.Complete(Question(conversation, scenario));
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"meta", "error"}));
  const auto messages = chat.History(conversation).at("messages");
  ASSERT_EQ(messages.size(), 2u);
  const auto &question = messages.at(0);
  const auto &failed = messages.at(1);
  const auto listed = chat.Get("/api/conversations").at("items");
  EXPECT_TRUE(std::any_of(listed.begin(), listed.end(), [&](const auto &item) {
    return item.at("id") == conversation;
  }));
  EXPECT_EQ(question.at("content"), scenario);
  EXPECT_EQ(question.at("id"), events.front().second.at("user_message_id"));
  EXPECT_EQ(failed.at("state"), "failed");
  EXPECT_EQ(failed.at("error"), events.back().second.at("error"));
  EXPECT_EQ(failed.at("content"), "");
  EXPECT_EQ(failed.at("reasoning"), "");

  const auto regenerated = chat.Complete(Regenerate(conversation, question));
  EXPECT_EQ(EventNames(regenerated), (std::vector<std::string>{"meta", "delta", "done"}));
  const auto after = chat.History(conversation).at("messages");
  ASSERT_EQ(after.size(), 2u);
  EXPECT_EQ(after.at(0).at("id"), question.at("id"));
  EXPECT_EQ(after.at(1).at("content"), "saved answer");
}

class FirstOutputRegenerate : public testing::TestWithParam<bool> {};
TEST_P(FirstOutputRegenerate, KeepsTheOriginalSelectedWhenRegenerationFailsOrDisconnects)
{
  auto chat = ChatClient::FromEnvironment();
  const bool fails = GetParam();
  const std::string scenario = fails ? "regenerate-failed" : "regenerate-stopped";
  const auto conversation = chat.Conversation(scenario);
  const auto initial = chat.Complete(Question(conversation, scenario));
  EXPECT_EQ(EventNames(initial), (std::vector<std::string>{"meta", "delta", "done"}));
  const auto messages = chat.History(conversation).at("messages");
  ASSERT_EQ(messages.size(), 2u);
  const auto &question = messages.at(0);
  const auto &original = messages.at(1);

  Json alternate_id;
  {
    auto wire = chat.Stream(Regenerate(conversation, question));
    const auto [event, meta] = wire.Read();
    ASSERT_EQ(event, "meta");
    EXPECT_EQ(meta.at("user_message_id"), question.at("id"));
    alternate_id = meta.at("assistant_message_id");
    EXPECT_EQ(wire.Read(), (Event{"delta", {{"text", "alternate fragment"}}}));
    if (fails)
    {
      EXPECT_EQ(wire.Read().first, "error");
    }
  }

  const auto settled = chat.Settled(conversation);
  EXPECT_EQ(settled.at("conversation").at("current_message_id"), original.at("id"));
  EXPECT_EQ(settled.at("messages").back().at("content"), "saved answer");
  const auto alternatives = chat.Get("/api/conversation/messages?conversation_id=" + conversation).at("items");
  const auto alternate = std::find_if(alternatives.begin(), alternatives.end(), [&](const auto &item) {
    return item.at("id") == alternate_id;
  });
  ASSERT_NE(alternate, alternatives.end());
  EXPECT_EQ(alternate->at("state"), fails ? "failed" : "interrupted");
  EXPECT_EQ(alternate->at("content"), "alternate fragment");
}

INSTANTIATE_TEST_SUITE_P(Alternate, FirstOutputRegenerate, testing::Bool());
} // namespace
