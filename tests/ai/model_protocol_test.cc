#include "ai/src/ModelResponseState.hpp"
#include "ai/src/SseParser.hpp"
#include "ai/src/protocols/ChatCompletionsClient.hpp"
#include "ai/src/protocols/MessagesClient.hpp"
#include "ai/src/protocols/ResponsesClient.hpp"

#include <gtest/gtest.h>

namespace ai
{
class ModelProtocolTestPeer
{
public:
  static std::string_view Endpoint(const ModelClient &client)
  {
    return client.Endpoint();
  }

  static std::vector<std::string> AuthHeaders(const ModelClient &client, const std::string &key)
  {
    return client.AuthHeaders(key);
  }

  static nlohmann::json Request(const ModelClient &client, const ChatRequest &request, bool stream)
  {
    return client.RequestBody(request, stream);
  }

  static void Body(const ModelClient &client, const char *body, ModelResponseState &state)
  {
    auto value = nlohmann::json::parse(body);
    client.ReadUsage(value, state);
    client.ParseBody(value, state);
  }

  static bool Event(const ModelClient &client, const char *data, ModelResponseState &state,
                    const char *event = "message")
  {
    return client.ParseEvent({event, data}, state);
  }
};
} // namespace ai

namespace
{
using namespace ai;
using Json = nlohmann::json;
using Protocol = ModelProtocolTestPeer;

ModelConfig Config(Api api, const char *provider = "local")
{
  ModelConfig config{};
  config.api = api;
  config.provider = provider;
  config.model = api == Api::OpenAICompletions ? "deepseek-v4-flash" : "fixture-model";
  return config;
}

TEST(ModelProtocol, SerializesNativeImageBlocksForEachProtocol)
{
  const ChatRequest request{{{Role::User, "图中文字", {{"image/png", "YWJj"}}}},
                            std::nullopt, std::nullopt};
  const ChatCompletionsClient completions(Config(Api::OpenAICompletions), "");
  EXPECT_EQ(Protocol::Request(completions, request, true)["messages"][0]["content"], Json::parse(R"([
    {"type":"text","text":"图中文字"},
    {"type":"image_url","image_url":{"url":"data:image/png;base64,YWJj"}}
  ])"));
  const ResponsesClient responses(Config(Api::OpenAIResponses), "");
  EXPECT_EQ(Protocol::Request(responses, request, true)["input"][0]["content"], Json::parse(R"([
    {"type":"input_text","text":"图中文字"},
    {"type":"input_image","image_url":"data:image/png;base64,YWJj"}
  ])"));
  const MessagesClient messages(Config(Api::AnthropicMessages), "");
  EXPECT_EQ(Protocol::Request(messages, request, true)["messages"][0]["content"], Json::parse(R"([
    {"type":"text","text":"图中文字"},
    {"type":"image","source":{"type":"base64","media_type":"image/png","data":"YWJj"}}
  ])"));
}

TEST(ChatCompletionsProtocol, WritesOnlySupportedSettingsAndEncodesPrefixes)
{
  auto config = Config(Api::OpenAICompletions, "deepseek");
  config.max_output_tokens = 27;
  config.temperature = 0.5;
  config.top_p = 0.75;
  const ChatCompletionsClient deepseek(config, "");
  EXPECT_EQ(Protocol::Endpoint(deepseek), "/chat/completions");
  EXPECT_EQ(Protocol::AuthHeaders(deepseek, "fixture-key"), (std::vector<std::string>{"Authorization: Bearer fixture-key"}));
  ChatRequest prompt{{{Role::User, "question"}}, ReasoningEffort::Max, AssistantPrefix{"", "saved reasoning"}};
  const auto stream = Protocol::Request(deepseek, prompt, true);
  EXPECT_EQ(stream.at("stream_options"), Json({{"include_usage", true}}));
  EXPECT_EQ(stream.at("reasoning_effort"), "max");
  EXPECT_EQ(stream.at("thinking"), Json({{"type", "enabled"}}));
  EXPECT_EQ(stream.at("max_tokens"), 27);
  EXPECT_EQ(stream.at("temperature"), 0.5);
  EXPECT_EQ(stream.at("top_p"), 0.75);
  EXPECT_EQ(stream.at("messages").back(),
            Json({{"role", "assistant"}, {"content", ""}, {"prefix", true}, {"reasoning_content", "saved reasoning"}}));
  prompt.prefix->content = "saved body";
  const ChatCompletionsClient generic(Config(Api::OpenAICompletions), "");
  const auto body = Protocol::Request(generic, prompt, false);
  EXPECT_EQ(body, Json::parse(R"({"model":"deepseek-v4-flash","stream":false,"messages":[
    {"role":"user","content":"question"},{"role":"assistant","content":"saved body","prefix":true}]})"));
}

TEST(ChatCompletionsProtocol, UsesReasoningAndCacheFallbacksUntilCompleteUsageArrives)
{
  const ChatCompletionsClient client(Config(Api::OpenAICompletions), "");
  ModelResponseState state(1024, nullptr, nullptr);
  EXPECT_TRUE(Protocol::Event(client, R"({"usage":null})", state));
  EXPECT_TRUE(Protocol::Event(client, R"({"usage":{"prompt_tokens_details":{"cached_tokens":4},
    "prompt_cache_hit_tokens":3,"prompt_cache_miss_tokens":2,"completion_tokens_details":{"reasoning_tokens":1}}})", state));
  EXPECT_EQ(state.response.usage.input_tokens, 6U);
  EXPECT_EQ(state.response.usage.output_tokens, 1U);
  EXPECT_TRUE(state.response.usage.Missing());
  EXPECT_TRUE(Protocol::Event(client, R"({"usage":{"prompt_tokens_details":{"cached_tokens":-1},
    "completion_tokens_details":{"reasoning_tokens":null}}})", state));
  EXPECT_EQ(state.response.usage.ConfirmedTokens(), 7U);
  EXPECT_TRUE(state.response.usage.Missing());
  EXPECT_TRUE(Protocol::Event(client, R"({"usage":{"prompt_tokens":7,"completion_tokens":3}})", state));
  EXPECT_TRUE(Protocol::Event(client, R"({"usage":{"prompt_cache_hit_tokens":99,
    "completion_tokens_details":{"reasoning_tokens":99}}})", state));
  EXPECT_EQ(state.response.usage.ConfirmedTokens(), 10U);
  EXPECT_FALSE(state.response.usage.Missing());
}

TEST(ChatCompletionsProtocol, PreservesRefusalAndRequiresTheFinishReasonBeforeDone)
{
  const ChatCompletionsClient client(Config(Api::OpenAICompletions), "");
  ModelResponseState state(1024, nullptr, nullptr);
  EXPECT_TRUE(Protocol::Event(client, R"({"choices":[{"index":1,"delta":{"content":"ignored"}},
    {"delta":{"reasoning_content":"why","refusal":"declined"}}]})", state));
  EXPECT_TRUE(Protocol::Event(client, R"({"choices":[{"finish_reason":"stop"}]})", state));
  EXPECT_FALSE(Protocol::Event(client, "[DONE]", state));
  EXPECT_TRUE(state.terminal);
  EXPECT_FALSE(state.failure);
  EXPECT_EQ(state.response.reply, "declined");
  EXPECT_EQ(state.response.reasoning, "why");
  EXPECT_EQ(state.response.finish_reason, FinishReason::Refusal);

  ModelResponseState early(1024, nullptr, nullptr);
  EXPECT_FALSE(Protocol::Event(client, "[DONE]", early));
  ASSERT_TRUE(early.failure);
  EXPECT_EQ(early.failure->code, ErrorCode::InvalidResponse);
  EXPECT_THROW(Protocol::Event(client, "[]", early), std::invalid_argument);
  EXPECT_THROW(Protocol::Event(client, R"({"choices":[{"delta":{"tool_calls":[]}}]})", early), std::domain_error);
  EXPECT_THROW(Protocol::Event(client, R"({"choices":[{"delta":{"function_call":{}}}]})", early), std::domain_error);
  EXPECT_THROW(Protocol::Event(client, R"({"choices":[{"finish_reason":"function_call"}]})", early), std::domain_error);
  EXPECT_THROW(Protocol::Body(client, R"({"choices":[{"finish_reason":"function_call"}]})", early), std::domain_error);
}

TEST(ChatCompletionsProtocol, UsesEitherStandaloneCacheCounter)
{
  const ChatCompletionsClient client(Config(Api::OpenAICompletions), "");
  for (const auto *usage : {
      R"({"usage":{"prompt_cache_hit_tokens":5}})",
      R"({"usage":{"prompt_cache_miss_tokens":5}})"})
  {
    SCOPED_TRACE(usage);
    ModelResponseState state(1024, nullptr, nullptr);
    EXPECT_TRUE(Protocol::Event(client, usage, state));
    EXPECT_EQ(state.response.usage.input_tokens, 5U);
    EXPECT_FALSE(state.response.usage.input_complete);
    EXPECT_EQ(state.response.usage.ConfirmedTokens(), 5U);
  }
}

TEST(ChatCompletionsProtocol, FailsUpstreamErrorsAndForwardsCancellationFromEitherSink)
{
  const ChatCompletionsClient client(Config(Api::OpenAICompletions), "");
  for (const auto &[body, kind] : {std::pair{"{}", "response.failed"}, std::pair{"{}", "error"},
                                 std::pair{R"({"error":{}})", "message"}})
  {
    SCOPED_TRACE(kind);
    ModelResponseState upstream(1024, nullptr, nullptr);
    EXPECT_FALSE(Protocol::Event(client, body, upstream, kind));
    ASSERT_TRUE(upstream.failure);
    EXPECT_EQ(upstream.failure->code, ErrorCode::Upstream);
  }
  const TextSink cancel = [](const auto &) { return false; };
  for (const auto *delta : {
      R"({"choices":[{"delta":{"content":"body"}}]})",
      R"({"choices":[{"delta":{"reasoning_content":"thought"}}]})",
      R"({"choices":[{"delta":{"refusal":"declined"}}]})"})
  {
    SCOPED_TRACE(delta);
    ModelResponseState state(1024, &cancel, &cancel);
    EXPECT_FALSE(Protocol::Event(client, delta, state));
    ASSERT_TRUE(state.failure);
    EXPECT_EQ(state.failure->code, ErrorCode::Cancelled);
  }
  ModelResponseState refusal(1024, nullptr, nullptr);
  Protocol::Body(client, R"({"choices":[{"finish_reason":"stop","message":{"content":"discarded","refusal":"declined"}}]})",
                 refusal);
  EXPECT_EQ(refusal.response.reply, "declined");
  EXPECT_EQ(refusal.response.finish_reason, FinishReason::Refusal);
  ModelResponseState complete(1024, nullptr, nullptr);
  EXPECT_TRUE(Protocol::Event(client, R"({"choices":[{"finish_reason":"length"}]})", complete));
  EXPECT_EQ(complete.response.finish_reason, FinishReason::Length);
  Protocol::Body(client, R"({"choices":[{"finish_reason":"stop","message":{"content":"answer",
    "reasoning_content":"thought"}}]})", complete);
  EXPECT_EQ(complete.response.reply, "answer");
  EXPECT_EQ(complete.response.reasoning, "thought");
  EXPECT_EQ(complete.response.finish_reason, FinishReason::Stop);
}

TEST(ChatCompletionsProtocol, KeepsUsageAndIgnoresUnusableOptionalMessageFields)
{
  const ChatCompletionsClient client(Config(Api::OpenAICompletions), "");
  ModelResponseState stream(1024, nullptr, nullptr);
  EXPECT_TRUE(Protocol::Event(client, R"({"choices":{},"usage":{"total_tokens":7}})", stream));
  EXPECT_TRUE(stream.response.reply.empty());
  EXPECT_EQ(stream.response.usage.ConfirmedTokens(), 7u);
  EXPECT_TRUE(Protocol::Event(client, R"({"choices":[{"delta":{"content":"kept","refusal":null},"finish_reason":"stop"}]})",
                              stream));
  EXPECT_EQ(stream.response.reply, "kept");
  EXPECT_EQ(stream.response.finish_reason, FinishReason::Stop);
  EXPECT_THROW(Protocol::Event(client, R"({"choices":[{"finish_reason":"tool_calls"}]})", stream), std::domain_error);

  ModelResponseState json(1024, nullptr, nullptr);
  Protocol::Body(client, R"({"choices":[{"finish_reason":"stop","message":{"content":null,
    "reasoning_content":null,"refusal":null}}]})", json);
  EXPECT_TRUE(json.response.reply.empty());
  EXPECT_TRUE(json.response.reasoning.empty());
  EXPECT_EQ(json.response.finish_reason, FinishReason::Stop);
}

TEST(MessagesProtocol, JoinsLeadingSystemPromptsAndRejectsUnsupportedRoles)
{
  const MessagesClient client(Config(Api::AnthropicMessages), "");
  EXPECT_EQ(Protocol::Endpoint(client), "/messages");
  EXPECT_EQ(Protocol::AuthHeaders(client, "fixture-key"),
            (std::vector<std::string>{"x-api-key: fixture-key", "anthropic-version: 2023-06-01"}));
  const ChatRequest prompt{{{Role::System, "one"}, {Role::System, "two"}, {Role::User, "question"}}, {}, {}};
  EXPECT_EQ(Protocol::Request(client, prompt, true),
            Json::parse(R"({"model":"fixture-model","stream":true,"system":"one\n\ntwo","max_tokens":4096,
              "messages":[{"role":"user","content":"question"}]})"));
  auto config = Config(Api::AnthropicMessages);
  config.max_output_tokens = 31;
  config.temperature = 0.25;
  config.top_p = 0.9;
  const MessagesClient tuned(config, "");
  const auto request = Protocol::Request(tuned, {{{Role::User, "question"}}, {}, {}}, false);
  EXPECT_EQ(request.at("max_tokens"), 31);
  EXPECT_EQ(request.at("temperature"), 0.25);
  EXPECT_EQ(request.at("top_p"), 0.9);
  EXPECT_FALSE(request.contains("system"));
  EXPECT_THROW(Protocol::Request(client, {{{Role::Developer, "unsupported"}}, {}, {}}, false), std::domain_error);
  EXPECT_THROW(Protocol::Request(client, {{{Role::User, "first"}, {Role::System, "late"}}, {}, {}}, false),
               std::domain_error);
}

TEST(MessagesProtocol, TracksPartialCacheUsageAndAppliesTheFinalStreamSnapshot)
{
  const MessagesClient client(Config(Api::AnthropicMessages), "");
  ModelResponseState state(1024, nullptr, nullptr);
  EXPECT_TRUE(Protocol::Event(client, "{}", state, "message_start"));
  EXPECT_EQ(state.response.usage.ConfirmedTokens(), 0U);
  EXPECT_TRUE(state.response.usage.Missing());
  EXPECT_TRUE(Protocol::Event(client, R"({"message":{"usage":{"cache_creation":{
    "ephemeral_1h_input_tokens":5}}}})", state, "message_start"));
  EXPECT_EQ(state.response.usage.ConfirmedTokens(), 5U);
  EXPECT_TRUE(state.response.usage.Missing());
  EXPECT_TRUE(Protocol::Event(client, R"({"message":{"usage":{"input_tokens":2,"cache_read_input_tokens":3,
    "cache_creation":{"ephemeral_5m_input_tokens":4,"ephemeral_1h_input_tokens":5},"output_tokens":1}}})",
    state, "message_start"));
  EXPECT_EQ(state.response.usage.ConfirmedTokens(), 15U);
  EXPECT_TRUE(state.response.usage.Missing());
  EXPECT_TRUE(Protocol::Event(client, R"({"delta":{},"usage":[]})", state, "message_delta"));
  EXPECT_EQ(state.response.usage.ConfirmedTokens(), 15U);
  EXPECT_TRUE(Protocol::Event(client, R"({"content_block":{"type":"redacted_thinking","data":"opaque"}})",
                             state, "content_block_start"));
  EXPECT_TRUE(Protocol::Event(client, R"({"type":"content_block_start","content_block":{"type":"thinking","thinking":"why"}})", state));
  EXPECT_TRUE(Protocol::Event(client, R"({"type":"content_block_start","content_block":{"type":"text","text":"a"}})", state));
  EXPECT_TRUE(Protocol::Event(client, R"({"type":"content_block_delta","delta":{"type":"text_delta","text":"b"}})", state));
  EXPECT_TRUE(Protocol::Event(client, R"({"type":"content_block_delta","delta":{"type":"thinking_delta","thinking":"?"}})", state));
  EXPECT_TRUE(Protocol::Event(client, R"({"type":"message_delta","delta":{"stop_reason":null},"usage":{"output_tokens":3}})", state));
  EXPECT_TRUE(state.response.usage.Missing());
  EXPECT_TRUE(Protocol::Event(client, R"({"type":"message_delta","delta":{"stop_reason":"max_tokens"},
    "usage":{"cache_creation_input_tokens":9,"output_tokens":4}})", state));
  EXPECT_FALSE(Protocol::Event(client, R"({"type":"message_stop"})", state));
  EXPECT_TRUE(state.terminal);
  EXPECT_FALSE(state.failure);
  EXPECT_EQ(state.response.finish_reason, FinishReason::Length);
  EXPECT_EQ(state.response.reply, "ab");
  EXPECT_EQ(state.response.reasoning, "why?");
  EXPECT_EQ(state.response.usage.ConfirmedTokens(), 18U);
  EXPECT_FALSE(state.response.usage.Missing());
}

TEST(MessagesProtocol, RejectsMalformedToolAndPrematureTerminalEvents)
{
  const MessagesClient client(Config(Api::AnthropicMessages), "");
  ModelResponseState early(1024, nullptr, nullptr);
  EXPECT_FALSE(Protocol::Event(client, "{}", early, "message_stop"));
  ASSERT_TRUE(early.failure);
  EXPECT_EQ(early.failure->code, ErrorCode::InvalidResponse);
  EXPECT_THROW(Protocol::Event(client, "[]", early), std::invalid_argument);
  EXPECT_THROW(Protocol::Event(client, R"({"content_block":{"type":"server_tool_use"}})", early, "content_block_start"),
               std::domain_error);
  EXPECT_THROW(Protocol::Event(client, R"({"content_block":{"type":"tool_use"}})", early, "content_block_start"),
               std::domain_error);
  EXPECT_THROW(Protocol::Event(client, R"({"delta":{"stop_reason":"tool_use"}})", early, "message_delta"),
               std::domain_error);
  EXPECT_THROW(Protocol::Body(client, R"({"content":{}})", early), std::invalid_argument);
  EXPECT_THROW(Protocol::Body(client, R"({"content":[{"type":"function_call"}]})", early), std::domain_error);
  ModelResponseState failed(1024, nullptr, nullptr);
  Protocol::Body(client, R"({"error":{},"usage":{"input_tokens":12,"output_tokens":3}})", failed);
  ASSERT_TRUE(failed.failure);
  EXPECT_EQ(failed.failure->code, ErrorCode::Upstream);
  EXPECT_EQ(failed.response.usage.ConfirmedTokens(), 15U);
  for (const char *kind : {"error", "response.failed"})
  {
    SCOPED_TRACE(kind);
    ModelResponseState failed_stream(1024, nullptr, nullptr);
    EXPECT_FALSE(Protocol::Event(client, R"({"usage":{"output_tokens":2}})", failed_stream, kind));
    ASSERT_TRUE(failed_stream.failure);
    EXPECT_EQ(failed_stream.failure->code, ErrorCode::Upstream);
    EXPECT_EQ(failed_stream.response.usage.output_tokens, 2U);
  }
}

TEST(MessagesProtocol, ParsesBodyPartsAndRejectsAToolStopReason)
{
  const MessagesClient client(Config(Api::AnthropicMessages), "");
  ModelResponseState state(1024, nullptr, nullptr);
  Protocol::Body(client, R"({"content":[{"type":"text","text":"a"},{"type":"output_text","text":"A"},
    {"type":"thinking","thinking":"thought"},
    {"type":"refusal","refusal":"b"}],"stop_reason":"refusal"})", state);
  EXPECT_FALSE(state.failure);
  EXPECT_EQ(state.response.reply, "aAb");
  EXPECT_EQ(state.response.reasoning, "thought");
  EXPECT_EQ(state.response.finish_reason, FinishReason::Refusal);
  EXPECT_THROW(Protocol::Body(client, R"({"content":[],"stop_reason":"tool_use"})", state), std::domain_error);
}

TEST(ResponsesProtocol, UsesInputMessagesAndConfiguredSampling)
{
  auto config = Config(Api::OpenAIResponses);
  const ChatRequest request{{{Role::Developer, "guide"}, {Role::User, "question"}}, {}, {}};
  const ResponsesClient defaults(config, "");
  EXPECT_EQ(Protocol::Endpoint(defaults), "/responses");
  auto expected = Json::parse(R"({"model":"fixture-model","stream":true,"input":[
    {"role":"developer","content":"guide"},{"role":"user","content":"question"}]})");
  EXPECT_EQ(Protocol::Request(defaults, request, true), expected);
  config.max_output_tokens = 55;
  config.temperature = 0.25;
  config.top_p = 0.8;
  const ResponsesClient tuned(config, "");
  expected.update(Json{{"stream", false}, {"max_output_tokens", 55}, {"temperature", 0.25}, {"top_p", 0.8}});
  EXPECT_EQ(Protocol::Request(tuned, request, false), expected);
}

TEST(ResponsesProtocol, ExtractsBodyTextSummaryAndIncompleteUsage)
{
  const ResponsesClient client(Config(Api::OpenAIResponses), "");
  ModelResponseState state(1024, nullptr, nullptr);
  Protocol::Body(client, R"({"status":"incomplete","incomplete_details":{"reason":"max_output_tokens"},
    "output":[{"type":"reasoning","summary":[{"type":"summary_text","text":"why"}]},
              {"type":"message","content":[{"type":"output_text","text":"a"},{"type":"text","text":"b"},
                {"type":"thinking","thinking":"?"}]}],
    "usage":{"input_tokens_details":{"cached_tokens":3},
             "output_tokens_details":{"reasoning_tokens":2,"safety_tokens":1}}})", state);
  EXPECT_FALSE(state.failure);
  EXPECT_EQ(state.response.reply, "ab");
  EXPECT_EQ(state.response.reasoning, "why?");
  EXPECT_EQ(state.response.finish_reason, FinishReason::Length);
  EXPECT_EQ(state.response.usage.ConfirmedTokens(), 6U);
  EXPECT_TRUE(state.response.usage.Missing());
}

TEST(ResponsesProtocol, PreservesStreamRefusalAndReadsUsageBeforeTerminalErrors)
{
  const ResponsesClient client(Config(Api::OpenAIResponses), "");
  ModelResponseState complete(1024, nullptr, nullptr);
  EXPECT_TRUE(Protocol::Event(client, R"({"type":"response.output_item.added","item":{"type":"message"}})", complete));
  EXPECT_TRUE(Protocol::Event(client, R"({"delta":"why"})", complete, "response.reasoning_summary_text.delta"));
  EXPECT_TRUE(Protocol::Event(client, R"({"delta":"declined"})", complete, "response.refusal.delta"));
  EXPECT_FALSE(Protocol::Event(client, R"({"response":{"status":"completed"}})", complete, "response.completed"));
  EXPECT_TRUE(complete.terminal);
  EXPECT_FALSE(complete.failure);
  EXPECT_EQ(complete.response.reply, "declined");
  EXPECT_EQ(complete.response.reasoning, "why");
  EXPECT_EQ(complete.response.finish_reason, FinishReason::Refusal);
  EXPECT_THROW(Protocol::Event(client, "[]", complete), std::invalid_argument);

  ModelResponseState failed(1024, nullptr, nullptr);
  EXPECT_FALSE(Protocol::Event(client, R"({"response":{"usage":{"total_tokens":27}}})", failed, "response.failed"));
  ASSERT_TRUE(failed.failure);
  EXPECT_EQ(failed.failure->code, ErrorCode::Upstream);
  EXPECT_EQ(failed.response.usage.ConfirmedTokens(), 27U);
  for (const auto *body : {"{}", R"({"response":[]})"})
  {
    SCOPED_TRACE(body);
    ModelResponseState incomplete(1024, nullptr, nullptr);
    EXPECT_FALSE(Protocol::Event(client, body, incomplete, "response.failed"));
    ASSERT_TRUE(incomplete.failure);
    EXPECT_EQ(incomplete.failure->code, ErrorCode::Upstream);
    EXPECT_TRUE(incomplete.response.usage.Missing());
    EXPECT_EQ(incomplete.response.usage.ConfirmedTokens(), 0u);
  }
}

TEST(ResponsesProtocol, UsesRecognizedOutputDetailsWithoutAParentCount)
{
  const ResponsesClient client(Config(Api::OpenAIResponses), "");
  const auto body = [](const Json &details) {
    return Json{
        {"status", "completed"}, {"output", Json::array()},
        {"usage", {{"output_tokens_details", details}}}}.dump();
  };
  for (const char *field : {"reasoning_tokens", "safety_tokens"})
  {
    SCOPED_TRACE(field);
    ModelResponseState state(1024, nullptr, nullptr);
    Protocol::Body(client, body(Json{{field, 3}}).c_str(), state);
    EXPECT_FALSE(state.failure);
    EXPECT_EQ(state.response.usage.output_tokens, 3U);
    EXPECT_FALSE(state.response.usage.output_complete);
  }
  ModelResponseState unknown(1024, nullptr, nullptr);
  Protocol::Body(client, body(Json{{"unrecognized_tokens", 20}}).c_str(), unknown);
  EXPECT_FALSE(unknown.failure);
  EXPECT_FALSE(unknown.response.usage.output_tokens.has_value());
}

TEST(ResponsesProtocol, MapsExplicitErrorEventsToAnUpstreamFailure)
{
  const ResponsesClient client(Config(Api::OpenAIResponses), "");
  for (const auto &[data, kind] : {std::pair{R"({"error":{}})", "message"}, std::pair{"{}", "error"}})
  {
    SCOPED_TRACE(kind);
    ModelResponseState state(1024, nullptr, nullptr);
    EXPECT_FALSE(Protocol::Event(client, data, state, kind));
    ASSERT_TRUE(state.failure);
    EXPECT_EQ(state.failure->code, ErrorCode::Upstream);
    EXPECT_FALSE(state.terminal);
  }
}

TEST(ResponsesProtocol, ReportsInvalidStatusesAndUnsupportedToolOutput)
{
  const ResponsesClient client(Config(Api::OpenAIResponses), "");
  for (const auto *body : {
      R"({"status":"failed","output":[]})",
      R"({"status":"cancelled","output":[]})",
      R"({"status":"incomplete","incomplete_details":null,"output":[]})"})
  {
    SCOPED_TRACE(body);
    ModelResponseState state(1024, nullptr, nullptr);
    Protocol::Body(client, body, state);
    ASSERT_TRUE(state.failure);
    EXPECT_EQ(state.failure->code, ErrorCode::Upstream);
  }
  ModelResponseState invalid(1024, nullptr, nullptr);
  Protocol::Body(client, R"({"output":[]})", invalid);
  ASSERT_TRUE(invalid.failure);
  EXPECT_EQ(invalid.failure->code, ErrorCode::InvalidResponse);
  EXPECT_THROW(Protocol::Body(client, R"({"output":{}})", invalid), std::invalid_argument);
  EXPECT_THROW(Protocol::Body(client, R"({"output":[{"type":"function_call"}]})", invalid), std::domain_error);
  EXPECT_THROW(Protocol::Body(client, R"({"output":[{"type":"message","content":[{"type":"function_call"}]}]})", invalid),
               std::domain_error);
  EXPECT_THROW(Protocol::Body(client, R"({"output":[{"type":"message","content":[{"type":"tool_use"}]}]})", invalid),
               std::domain_error);
  EXPECT_THROW(Protocol::Event(client, R"({"item":{"type":"function_call"}})", invalid, "response.output_item.added"),
               std::domain_error);

  ModelResponseState complete(1024, nullptr, nullptr);
  Protocol::Body(client, R"({"status":"completed","output":[]})", complete);
  EXPECT_FALSE(complete.failure);
  EXPECT_EQ(complete.response.finish_reason, FinishReason::Stop);
  Protocol::Body(client, R"({"status":"completed","output":[{"type":"message","content":[
    {"type":"refusal","refusal":"declined"}]}]})", complete);
  EXPECT_EQ(complete.response.reply, "declined");
  EXPECT_EQ(complete.response.finish_reason, FinishReason::Refusal);
}
} // namespace
