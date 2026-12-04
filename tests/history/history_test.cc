#include "history/Types.hpp"

#include <gtest/gtest.h>

namespace
{
using history::Message;
using history::MessageState;
using history::Role;

TEST(HistoryRequestId, AcceptsOnlyOneToEightyAsciiIdentifierCharacters)
{
  EXPECT_TRUE(history::IsRequestId("a"));
  EXPECT_TRUE(history::IsRequestId("AZaz09_-"));
  EXPECT_TRUE(history::IsRequestId(std::string(80, 'a')));
  EXPECT_FALSE(history::IsRequestId(""));
  EXPECT_FALSE(history::IsRequestId(std::string(81, 'a')));
  for (const char *id : {"a b", "a/b", "a.b", "a\n", u8"请求"})
    EXPECT_FALSE(history::IsRequestId(id)) << id;
}

TEST(HistoryMessage, OnlyInterruptedFailedOrTruncatedAssistantRepliesCanContinue)
{
  Message reply;
  reply.role = Role::Assistant;
  reply.generation_id = "revision";
  reply.content = "Saved prefix";
  const auto can_continue = [&](MessageState state, const char *finish_reason) {
    reply.state = state;
    reply.finish_reason = finish_reason;
    return reply.CanContinue();
  };

  EXPECT_TRUE(can_continue(MessageState::Interrupted, ""));
  EXPECT_TRUE(can_continue(MessageState::Failed, ""));
  EXPECT_TRUE(can_continue(MessageState::Completed, "length"));
  EXPECT_FALSE(can_continue(MessageState::Completed, "stop"));
  EXPECT_FALSE(can_continue(MessageState::Generating, "length"));
}

TEST(HistoryMessage, ContinuationRequiresRevisionAndAMeaningfulSupportedPrefixWithinLimit)
{
  Message reply;
  reply.role = Role::Assistant;
  reply.state = MessageState::Interrupted;
  reply.content = u8" \n\u3000";
  reply.reasoning = "Saved thought";
  EXPECT_FALSE(reply.CanContinue());

  reply.generation_id = "revision";
  EXPECT_TRUE(reply.CanContinue());
  reply.reasoning_prefix_unsupported = true;
  EXPECT_FALSE(reply.CanContinue());
  reply.reasoning_prefix_unsupported = false;

  reply.role = Role::User;
  EXPECT_FALSE(reply.CanContinue());
  reply.role = Role::Assistant;
  reply.reasoning = u8"\u00a0 \t";
  EXPECT_FALSE(reply.CanContinue());

  reply.content.assign(4 * 1024 * 1024 - 2, 'a');
  reply.reasoning = "b";
  EXPECT_TRUE(reply.CanContinue());
  reply.reasoning = "bc";
  EXPECT_FALSE(reply.CanContinue());
}
} // namespace
