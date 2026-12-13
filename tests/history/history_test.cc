#include "history/src/Support.hpp"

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

TEST(HistoryStorage, ReadsNullableIdsTimestampsAndGenerationFields)
{
  using namespace history::detail;
  const auto idle = ReadConversationState({"17", "42", "title", std::nullopt, "1000", "2000", std::nullopt, std::nullopt});
  EXPECT_FALSE(idle.generation_deadline);
  const auto &empty = idle.conversation;
  EXPECT_EQ(empty.id, 17U);
  EXPECT_EQ(empty.user_id, 42U);
  EXPECT_EQ(empty.title, "title");
  EXPECT_FALSE(empty.current_message_id);
  EXPECT_FALSE(empty.active_message_id);
  EXPECT_EQ(empty.created_at.time_since_epoch(), std::chrono::milliseconds(1000));
  EXPECT_EQ(empty.updated_at.time_since_epoch(), std::chrono::milliseconds(2000));
  const auto generating = ReadConversationState({"17", "42", "title", "21", "1000", "2000", "3000", "22"});
  EXPECT_EQ(generating.generation_deadline, Time(3000));
  const auto &active = generating.conversation;
  EXPECT_EQ(active.current_message_id, 21U);
  EXPECT_EQ(active.active_message_id, 22U);
  EXPECT_EQ(std::get<std::uint64_t>(Id(22)), 22U);
  EXPECT_TRUE(std::holds_alternative<std::nullptr_t>(Id(std::nullopt)));

  const Row user{"21", "17", std::nullopt, "user", "completed", "question", "", "", "",
                 "1000", "2000", std::nullopt, std::nullopt, std::nullopt, std::nullopt, "0", "0"};
  const auto question = ReadMessage(user);
  EXPECT_EQ(question.id, 21U);
  EXPECT_EQ(question.conversation_id, 17U);
  EXPECT_EQ(question.role, Role::User);
  EXPECT_EQ(question.content, "question");
  EXPECT_FALSE(question.parent_id);
  EXPECT_TRUE(question.generation_id.empty());
  EXPECT_TRUE(question.generation_model.model.empty());
  EXPECT_FALSE(question.reasoning_prefix_unsupported);
  auto stored = Row{"22", "17", "21", "assistant", "generating", "reply", "thought", "length", "error",
                    "1000", "2000", "generation", "provider", "model", "max", "1", "3"};
  const auto assistant = ReadMessage(stored);
  EXPECT_EQ(assistant.role, Role::Assistant);
  EXPECT_EQ(assistant.parent_id, 21U);
  EXPECT_EQ(assistant.reasoning, "thought");
  EXPECT_EQ(assistant.error, "error");
  EXPECT_EQ(assistant.sequence, 3U);
  EXPECT_EQ(assistant.generation_id, "generation");
  EXPECT_EQ(assistant.generation_model.provider, "provider");
  EXPECT_EQ(assistant.generation_model.model, "model");
  EXPECT_EQ(assistant.generation_model.reasoning_effort, "max");
  EXPECT_TRUE(assistant.reasoning_prefix_unsupported);
  EXPECT_EQ(assistant.state, MessageState::Generating);
  for (const auto &[name, state] : {std::pair{"completed", MessageState::Completed},
                                  std::pair{"interrupted", MessageState::Interrupted},
                                  std::pair{"failed", MessageState::Failed}})
  {
    stored[4] = name;
    EXPECT_EQ(ReadMessage(stored).state, state);
    EXPECT_STREQ(FinishedState(state), name);
  }
}

TEST(HistoryValidation, AppliesTitlePageAndMessageByteLimits)
{
  using history::Error;
  using namespace history::detail;
  EXPECT_NO_THROW(ValidateTitle(std::string(256, 'x')));
  EXPECT_THROW(ValidateTitle(""), Error);
  EXPECT_THROW(ValidateTitle(std::string(257, 'x')), Error);
  EXPECT_NO_THROW(ValidatePageLimit(1, 100));
  EXPECT_NO_THROW(ValidatePageLimit(100, 100));
  EXPECT_THROW(ValidatePageLimit(0, 100), Error);
  EXPECT_THROW(ValidatePageLimit(101, 100), Error);
  EXPECT_NO_THROW(ValidateRequestId("generation-1"));
  EXPECT_THROW(ValidateRequestId("generation 1"), Error);
  EXPECT_NO_THROW(ValidateNewMessage(std::string(80000, 'x')));
  EXPECT_THROW(ValidateNewMessage(std::string(80001, 'x')), Error);
  EXPECT_THROW(ValidateNewMessage(""), Error);
  EXPECT_THROW(ValidateNewMessage(" \r\n\t "), Error);

  history::Progress progress{1, std::string(2, 'x'), std::string(chat::kMaxAssistantTextBytes - 2, 'r')};
  EXPECT_NO_THROW(ValidateProgress(progress));
  progress.content += 'x';
  EXPECT_THROW(ValidateProgress(progress), Error);
}

TEST(HistoryAdmission, ForwardsTheModelAndReplayStateAndTranslatesRejection)
{
  using history::Error;
  using history::ErrorCode;
  using namespace history::detail;
  const history::GenerationModel model{"provider", "model", "max"};
  EXPECT_NO_THROW(CheckAdmission({}, model, "digest", false));
  const auto accepted = Guard<bool>([&] {
    CheckAdmission([](const auto &selected, const auto &digest, bool already_admitted) {
      return selected.provider == "provider" && selected.model == "model" &&
             selected.reasoning_effort == "max" && digest == "digest" && already_admitted;
    }, model, "digest", true);
    return true;
  });
  EXPECT_TRUE(std::get<bool>(accepted));
  const auto rejected = Guard<bool>([&] {
    CheckAdmission([](const auto &, const auto &, bool) { return false; }, model, "digest", false);
    return true;
  });
  EXPECT_EQ(std::get<Error>(rejected).code, ErrorCode::AdmissionRejected);
}

TEST(HistoryResults, PreservesDependencyMetadataUnlessTheFailureIsAConflict)
{
  using history::Error;
  using history::ErrorCode;
  using history::detail::Guard;
  const auto location = CHAT_NOTIFY_LOC;
  const struct
  {
    db::ErrorCode input;
    ErrorCode output;
    const char *db_code;
    const char *message;
  } errors[] = {
      {db::ErrorCode::Conflict, ErrorCode::Conflict, "", "历史服务暂不可用，请稍后重试。"},
      {db::ErrorCode::Timeout, ErrorCode::Timeout, "timeout(2013)", "历史服务暂不可用，请稍后重试。"},
      {db::ErrorCode::OutcomeUnknown, ErrorCode::OutcomeUnknown,
       "outcome_unknown(2013)", "保存结果尚未确认，请刷新历史确认。"},
      {db::ErrorCode::Unavailable, ErrorCode::Unavailable, "unavailable(2013)", "历史服务暂不可用，请稍后重试。"},
  };
  for (const auto &outcome : errors)
  {
    const auto result = Guard<int>([&]() -> int {
      throw db::Error{outcome.input, "driver detail", 2013, "HY000", location, notify::ErrorOrigin::MySql};
    });
    const auto &error = std::get<Error>(result);
    EXPECT_EQ(error.code, outcome.output);
    EXPECT_EQ(error.message, outcome.message);
    EXPECT_EQ(error.db_code, outcome.db_code);
    if (outcome.output == ErrorCode::Conflict)
    {
      EXPECT_TRUE(error.location.Empty());
    }
    else
    {
      EXPECT_EQ(error.location.line, location.line);
      EXPECT_EQ(error.origin, notify::ErrorOrigin::MySql);
      EXPECT_EQ(error.sql_state, "HY000");
    }
  }
  const auto unknown = Guard<int>([]() -> int { throw std::runtime_error("internal detail"); });
  EXPECT_EQ(std::get<Error>(unknown).code, ErrorCode::Internal);
  EXPECT_EQ(std::get<Error>(unknown).origin, notify::ErrorOrigin::Internal);
}
} // namespace
