#include "ai/src/ModelResponseState.hpp"
#include "ai/src/TokenUsage.hpp"

#include <gtest/gtest.h>

#include <stdexcept>
#include <vector>

namespace
{
using namespace ai;

TEST(ModelResponseStateTest, DeliversTextAndReasoningSeparatelyWithinSharedLimit)
{
  std::vector<std::string> body;
  std::vector<std::string> reasoning;
  const TextSink text_sink = [&](const std::string &chunk) {
    body.push_back(chunk);
    return true;
  };
  const TextSink reasoning_sink = [&](const std::string &chunk) {
    reasoning.push_back(chunk);
    return true;
  };
  ModelResponseState state(6, &text_sink, &reasoning_sink);

  EXPECT_TRUE(state.Append("ab"));
  EXPECT_TRUE(state.Append(""));
  EXPECT_TRUE(state.Append("推", true));
  EXPECT_TRUE(state.Append("c"));
  EXPECT_FALSE(state.Append("x", true));

  EXPECT_EQ(body, (std::vector<std::string>{"ab", "c"}));
  EXPECT_EQ(reasoning, (std::vector<std::string>{"推"}));
  EXPECT_EQ(state.response.reply, "abc");
  EXPECT_EQ(state.response.reasoning, "推");
  ASSERT_TRUE(state.failure);
  EXPECT_EQ(state.failure->code, ErrorCode::ResourceLimit);
}

TEST(ModelResponseStateTest, PreservesTheDeliveredChunkWhenTheConsumerCancels)
{
  const TextSink stop = [](const std::string &) { return false; };
  ModelResponseState state(16, nullptr, &stop);

  EXPECT_TRUE(state.Append("yes"));
  EXPECT_FALSE(state.Append("why", true));

  EXPECT_EQ(state.response.reply, "yes");
  EXPECT_EQ(state.response.reasoning, "why");
  ASSERT_TRUE(state.failure);
  EXPECT_EQ(state.failure->code, ErrorCode::Cancelled);
}

TEST(ModelResponseStateTest, MapsRolesAndProtocolFinishReasons)
{
  EXPECT_STREQ(RoleName(Role::System), "system");
  EXPECT_STREQ(RoleName(Role::Developer), "developer");
  EXPECT_STREQ(RoleName(Role::User), "user");
  EXPECT_STREQ(RoleName(Role::Assistant), "assistant");
  EXPECT_THROW(RoleName(static_cast<Role>(999)), std::invalid_argument);

  for (const auto *value : {"stop", "end_turn", "stop_sequence", "completed"})
    EXPECT_EQ(Reason(value), FinishReason::Stop) << value;
  for (const auto *value : {"length", "max_tokens", "max_output_tokens"})
    EXPECT_EQ(Reason(value), FinishReason::Length) << value;
  for (const auto *value : {"refusal", "content_filter"})
    EXPECT_EQ(Reason(value), FinishReason::Refusal) << value;
  EXPECT_EQ(Reason(""), FinishReason::Other);
  EXPECT_EQ(Reason("future_reason"), FinishReason::Other);
}

TEST(ModelResponseStateTest, CreatesErrorWithMessageAndLocation)
{
  const auto error = Failure(ErrorCode::Upstream, "model unavailable", {"client.cc", 12, "Generate"});

  EXPECT_EQ(error.code, ErrorCode::Upstream);
  EXPECT_EQ(error.message, "model unavailable");
  EXPECT_STREQ(error.location.file, "client.cc");
  EXPECT_EQ(error.location.line, 12);
  EXPECT_STREQ(error.location.function, "Generate");
  EXPECT_FALSE(error.http_status);
  EXPECT_FALSE(error.upstream_called);
}

TEST(TokenUsageTest, MergesCumulativeFieldsAndPrefersExplicitTotals)
{
  TokenUsage usage;
  EXPECT_TRUE(usage.Missing());
  EXPECT_EQ(usage.ConfirmedTokens(), 0u);

  TokenUsage partial;
  partial.input_tokens = 18;
  partial.input_complete = false;
  usage.Merge(partial);
  EXPECT_EQ(usage.ConfirmedTokens(), 18u);
  EXPECT_TRUE(usage.Missing());

  TokenUsage output;
  output.output_tokens = 5;
  usage.Merge(output);
  EXPECT_EQ(usage.ConfirmedTokens(), 23u);
  EXPECT_TRUE(usage.Missing());

  TokenUsage input;
  input.input_tokens = 20;
  usage.Merge(input);
  EXPECT_FALSE(usage.Missing());
  EXPECT_EQ(usage.ConfirmedTokens(), 25u);

  output.output_tokens = 8;
  output.output_complete = false;
  usage.Merge(output);
  EXPECT_TRUE(usage.Missing());
  EXPECT_EQ(usage.ConfirmedTokens(), 28u);

  TokenUsage finished;
  finished.total_tokens = 29;
  usage.Merge(finished);
  EXPECT_FALSE(usage.Missing());
  EXPECT_EQ(usage.ConfirmedTokens(), 29u);
}

TEST(TokenUsageTest, AcceptsOnlyInRangeIntegerCounts)
{
  const auto usage = nlohmann::json::parse(R"({
    "zero": 0, "negative": -1, "boundary": 9007199254740991,
    "too_large": 9007199254740992, "fraction": 1.5,
    "numeric_string": "5", "boolean": true, "null": null
  })");
  EXPECT_EQ(ReadTokenCount(usage, "zero"), 0u);
  EXPECT_EQ(ReadTokenCount(usage, "boundary"), 9007199254740991ULL);
  EXPECT_EQ(ReadTokenCount(nlohmann::json{{"signed", std::int64_t(7)}}, "signed"), 7u);
  for (const auto *key : {"negative", "too_large", "fraction", "numeric_string", "boolean", "null", "missing"})
    EXPECT_FALSE(ReadTokenCount(usage, key)) << key;
  EXPECT_FALSE(ReadTokenCount(nlohmann::json::array({1}), "zero"));
}
} // namespace
