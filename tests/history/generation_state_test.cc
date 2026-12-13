#include "history/src/GenerationState.hpp"

#include <gtest/gtest.h>

namespace
{
using namespace history;
using namespace history::detail;

class GenerationStateTest : public testing::Test
{
protected:
  void SetUp() override
  {
    owner.conversation.active_message_id = 3;
    owner.generation_deadline = Time(200);
    current.role = Role::Assistant;
    current.state = MessageState::Generating;
    current.generation_id = generation.generation_id;
    current.sequence = 2;
    current.content = "answer";
    current.reasoning = "thought";
  }

  bool Apply(const Progress &progress, const Completion *completion = nullptr) const
  {
    return ShouldApplyProgress(owner, current, generation, progress, completion, now);
  }

  void Reject(const Progress &progress, const Completion *completion, ErrorCode code,
              const char *message) const
  {
    const auto result = Guard<bool>([&] { return Apply(progress, completion); });
    const auto *error = std::get_if<Error>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_EQ(error->code, code);
    EXPECT_EQ(error->message, message);
  }

  ConversationState owner;
  Message current;
  const GenerationRef generation{1, 2, 3, "revision"};
  const TimePoint now = Time(100);
};

TEST_F(GenerationStateTest, LeaseBelongsToTheActiveReplyUntilItsDeadline)
{
  owner.conversation.current_message_id = 4;
  EXPECT_TRUE(HasGenerationLease(owner, 3, now));
  EXPECT_FALSE(HasGenerationLease(owner, 4, now));
  EXPECT_FALSE(HasGenerationLease(owner, 3, Time(200)));
}

TEST_F(GenerationStateTest, RequiresTheCurrentRevisionAndAnUnexpiredLeaseForProgress)
{
  const Progress next{3, "answer extended", "thought extended"};
  EXPECT_TRUE(Apply(next));
  current.generation_id = "newer";
  Reject(next, nullptr, ErrorCode::Conflict, "回复已继续生成，请停止旧的生成任务。");
  current.generation_id = generation.generation_id;
  current.role = Role::User;
  Reject(next, nullptr, ErrorCode::InvalidRequest, "只能保存助手回复。");
  current.role = Role::Assistant;

  const std::pair<std::optional<MessageId>, std::optional<TimePoint>> invalid[] = {
      {std::nullopt, Time(200)}, {4, Time(200)}, {3, std::nullopt}, {3, Time(99)}, {3, Time(100)},
  };
  for (const auto &[active, deadline] : invalid)
  {
    owner.conversation.active_message_id = active;
    owner.generation_deadline = deadline;
    Reject(next, nullptr, ErrorCode::Conflict, "生成已过期，请刷新后重试。");
  }
  owner.generation_deadline = Time(101);
  EXPECT_TRUE(Apply(next));
}

TEST_F(GenerationStateTest, IgnoresOldSnapshotsAndPreservesBothPrefixesOnNewWrites)
{
  EXPECT_FALSE(Apply({1, "older", "older"}));
  EXPECT_FALSE(Apply({2, "answer", "thought"}));
  EXPECT_TRUE(Apply({3, "answer", "thought"}));
  EXPECT_TRUE(Apply({3, "answer extended", "thought extended"}));
  Reject({3, "another", "thought extended"}, nullptr, ErrorCode::Conflict, "已保存的回复不能覆盖。");
  Reject({3, "answer extended", "another"}, nullptr, ErrorCode::Conflict, "已保存的回复不能覆盖。");

  const Completion complete{3, MessageState::Completed, "answer extended", "thought", "stop", ""};
  EXPECT_TRUE(Apply({3, "answer extended", "thought"}, &complete));
  const Completion stale{2, MessageState::Completed, "answer", "thought", "stop", ""};
  Reject({2, "answer", "thought"}, &stale, ErrorCode::Conflict, "回复已结束，不能覆盖。");
}

TEST_F(GenerationStateTest, AcceptsOnlyAnIdenticalTerminalReplayAfterLeaseRelease)
{
  current.state = MessageState::Completed;
  current.finish_reason = "stop";
  current.error = "stored error";
  current.reasoning_prefix_unsupported = true;
  owner.conversation.active_message_id.reset();
  owner.generation_deadline.reset();
  const Progress replay{9, "answer", "thought"};
  const Completion saved{9, MessageState::Completed, "answer", "thought", "stop", "stored error", true};
  EXPECT_FALSE(Apply(replay, &saved));
  Reject(replay, nullptr, ErrorCode::Conflict, "回复已结束，请停止旧的生成任务。");

  auto different = saved;
  different.state = MessageState::Failed;
  Reject(replay, &different, ErrorCode::Conflict, "回复已结束，不能覆盖。");
  Reject({9, "another", "thought"}, &saved, ErrorCode::Conflict, "回复已保存，请刷新确认。");
  Reject({9, "answer", "another"}, &saved, ErrorCode::Conflict, "回复已保存，请刷新确认。");
  different = saved;
  different.finish_reason = "length";
  Reject(replay, &different, ErrorCode::Conflict, "回复已保存，请刷新确认。");
  different = saved;
  different.error.clear();
  Reject(replay, &different, ErrorCode::Conflict, "回复已保存，请刷新确认。");
  different = saved;
  different.reasoning_prefix_unsupported = false;
  Reject(replay, &different, ErrorCode::Conflict, "回复已保存，请刷新确认。");
}

TEST_F(GenerationStateTest, RestoresOnlyTheExpectedActiveGenerationAndSequence)
{
  const auto can_restore = [&] { return IsRestorableGeneration(owner, current, generation, 2); };
  EXPECT_TRUE(can_restore());
  EXPECT_FALSE(IsRestorableGeneration(owner, current, generation, 0));
  owner.conversation.active_message_id.reset();
  EXPECT_FALSE(can_restore());
  owner.conversation.active_message_id = 4;
  EXPECT_FALSE(can_restore());
  owner.conversation.active_message_id = 3;
  current.generation_id = "later";
  EXPECT_FALSE(can_restore());
  current.generation_id = generation.generation_id;
  current.state = MessageState::Interrupted;
  EXPECT_FALSE(can_restore());
}

TEST_F(GenerationStateTest, ContinuesOnlyTheIdleCurrentReplyWithAnAcceptedPrefix)
{
  owner.conversation.current_message_id = 3;
  owner.conversation.active_message_id.reset();
  current.state = MessageState::Interrupted;
  current.parent_id = 4;
  int calls = 0;
  bool accepted = true;
  const auto validate = [&] {
    return Guard<bool>([&] {
      ValidateContinuation(owner, current, generation.message_id, generation.generation_id,
          [&](const Message &reply) {
            ++calls;
            EXPECT_EQ(&reply, &current);
            return accepted;
          });
      return true;
    });
  };
  EXPECT_TRUE(std::get<bool>(validate()));
  EXPECT_EQ(calls, 1);
  owner.conversation.active_message_id = 3;
  EXPECT_EQ(std::get<Error>(validate()).code, ErrorCode::ReplyChanged);
  owner.conversation.active_message_id.reset();
  owner.conversation.current_message_id = 5;
  EXPECT_EQ(std::get<Error>(validate()).code, ErrorCode::ReplyChanged);
  owner.conversation.current_message_id = 3;
  current.generation_id = "later";
  EXPECT_EQ(std::get<Error>(validate()).code, ErrorCode::ReplyChanged);
  current.generation_id = generation.generation_id;
  current.state = MessageState::Generating;
  EXPECT_EQ(std::get<Error>(validate()).code, ErrorCode::CannotContinue);
  current.state = MessageState::Interrupted;
  current.parent_id.reset();
  EXPECT_EQ(std::get<Error>(validate()).code, ErrorCode::CannotContinue);
  EXPECT_EQ(calls, 1);
  current.parent_id = 4;
  accepted = false;
  EXPECT_EQ(std::get<Error>(validate()).code, ErrorCode::CannotContinue);
  EXPECT_EQ(calls, 2);
}

TEST(GenerationReplay, RestoresAnOlderCompletedPrefixByByteOffset)
{
  Message answer;
  answer.generation_id = "later";
  answer.state = MessageState::Generating;
  answer.content = "你好，完成了";
  answer.reasoning = "分析...接着想";
  const Row request{"hash", "2", "3", "6", "9", "length"};
  RestoreReplaySnapshot(answer, "earlier", request);
  EXPECT_EQ(answer.content, "你好");
  EXPECT_EQ(answer.reasoning, "分析...");
  EXPECT_EQ(answer.finish_reason, "length");
  EXPECT_EQ(answer.state, MessageState::Completed);
}

TEST(GenerationReplay, DistinguishesCurrentLegacyAndPreviouslyInterruptedSnapshots)
{
  Message answer;
  answer.generation_id = "current";
  answer.state = MessageState::Generating;
  answer.content = "expanded";
  const Row request{"hash", "2", "3", std::nullopt, std::nullopt, std::nullopt};
  RestoreReplaySnapshot(answer, "current", request);
  EXPECT_EQ(answer.state, MessageState::Generating);
  RestoreReplaySnapshot(answer, "earlier", request);
  EXPECT_EQ(answer.state, MessageState::Interrupted);
  EXPECT_EQ(answer.content, "expanded");
  answer.generation_id.clear();
  answer.state = MessageState::Completed;
  RestoreReplaySnapshot(answer, "earlier", request);
  EXPECT_EQ(answer.state, MessageState::Completed);
}
} // namespace
