#include "../support/loopback_http.hpp"
#include "support/allocation_fault.hpp"
#include "ai/src/protocols/ChatCompletionsClient.hpp"
#include "ai/src/protocols/MessagesClient.hpp"
#include "ai/src/protocols/ResponsesClient.hpp"

#include <gtest/gtest.h>

#include <future>
#include <optional>
#include <sstream>

namespace
{
using namespace ai;
using chat::test::HttpReply;
using chat::test::LoopbackHttp;
using Json = nlohmann::json;
using namespace std::chrono_literals;

ModelConfig Config(const LoopbackHttp &upstream, Api api, std::string provider = "local",
                   std::string model = "test")
{
  ModelConfig config;
  config.provider = std::move(provider);
  config.api = api;
  config.base_url = upstream.Url("/v1");
  config.model = std::move(model);
  config.timeout = 1500ms;
  config.connect_timeout = 500ms;
  return config;
}

ChatRequest Prompt()
{
  return {{{Role::System, "system text"}, {Role::User, "hello"},
           {Role::Assistant, "prior answer"}, {Role::User, "again"}}, {}, {}};
}

std::string Sse(std::initializer_list<std::string_view> events)
{
  std::string body;
  for (auto event : events)
  {
    for (;;)
    {
      const auto end = event.find('\n');
      body += "data: ";
      body += event.substr(0, end);
      body += '\n';
      if (end == event.npos)
        break;
      event.remove_prefix(end + 1);
    }
    body += '\n';
  }
  return body;
}

TextSink SaveTo(std::string &text)
{
  return [&text](const std::string &chunk) {
    text += chunk;
    return true;
  };
}

void ExpectError(const Result<ChatResponse> &result, ErrorCode code, int http_status = 0)
{
  const auto *error = std::get_if<Error>(&result);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->code, code);
  EXPECT_EQ(error->http_status.value_or(0), http_status);
  EXPECT_TRUE(error->upstream_called);
  EXPECT_EQ(error->message.find("private-upstream-detail"), std::string::npos);
}

TEST(UpstreamProtocolTest, ReusesOneConnectionAcrossWorkersWithFreshRequestBodies)
{
  const std::string body = R"({"choices":[{"message":{"content":"ok"},"finish_reason":"stop"}]})";
  LoopbackHttp upstream(LoopbackHttp::RawResponse{2}, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
      "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
  const ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
  ASSERT_TRUE(std::holds_alternative<ChatResponse>(client.Generate(Prompt(), nullptr)));
  auto second = std::async(std::launch::async, [&] {
    auto request = Prompt();
    request.messages.back().content = "second";
    return client.Generate(request, nullptr);
  });
  ASSERT_TRUE(std::holds_alternative<ChatResponse>(second.get()));
  const auto sent = Json::parse(upstream.Request().body);
  EXPECT_EQ(sent.at("messages").back().at("content"), "second");
}

TEST(UpstreamProtocolTest, DoesNotResubmitAfterUpstreamReadsPostAndDisconnects)
{
  const auto body = Sse({R"({"choices":[{"delta":{"content":"ok"},"finish_reason":"stop"}]})", "[DONE]"});
  LoopbackHttp upstream(LoopbackHttp::RawResponse{2, true}, "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
      "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
  const ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
  std::string text;
  ASSERT_TRUE(std::holds_alternative<ChatResponse>(client.Stream(Prompt(), SaveTo(text), nullptr)));
  auto request = Prompt();
  request.messages.back().content = "once";
  // A replay on a new connection would time out: the fixture only serves one socket.
  ExpectError(client.Stream(request, SaveTo(text), nullptr), ErrorCode::Transport);
  const auto sent = Json::parse(upstream.Request().body);
  EXPECT_EQ(sent.at("messages").back().at("content"), "once");
  EXPECT_EQ(text, "ok");
}

TEST(UpstreamProtocolTest, ReusesConnectionAfterCompleteChunkedStreams)
{
  const auto body = Sse({R"({"choices":[{"delta":{"content":"ok"},"finish_reason":"stop"}]})", "[DONE]"});
  std::ostringstream wire;
  wire << "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n"
       << std::hex << body.size() << "\r\n" << body << "\r\n0\r\n\r\n";
  LoopbackHttp upstream(LoopbackHttp::RawResponse{2}, wire.str());
  const ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
  for (int i = 0; i < 2; ++i)
  {
    std::string text;
    ASSERT_TRUE(std::holds_alternative<ChatResponse>(client.Stream(Prompt(), SaveTo(text), nullptr)));
    EXPECT_EQ(text, "ok");
  }
}

TEST(UpstreamProtocolTest, TerminalEventDoesNotWaitForMissingHttpTerminator)
{
  const auto body = Sse({R"({"choices":[{"delta":{"content":"ok"},"finish_reason":"stop"}]})", "[DONE]"});
  // Keep the socket open waiting for another request without sending the final chunk.
  std::ostringstream wire;
  wire << "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n\r\n"
       << std::hex << body.size() << "\r\n" << body << "\r\n";
  LoopbackHttp upstream(LoopbackHttp::RawResponse{2}, wire.str());
  auto config = Config(upstream, Api::OpenAICompletions);
  config.stream_idle_timeout = 300ms;
  const ChatCompletionsClient client(config, "test-key");
  std::string text;
  ASSERT_TRUE(std::holds_alternative<ChatResponse>(client.Stream(Prompt(), SaveTo(text), nullptr)));
  EXPECT_EQ(text, "ok");
}

TEST(UpstreamProtocolTest, ChatCompletionsSendsHistoryAndSeparatesThinkingFromReply)
{
  LoopbackHttp upstream({R"({"choices":[{"index":0,"finish_reason":"length","message":{
    "content":"answer","reasoning_content":"because"}}],
    "usage":{"prompt_tokens":2,"completion_tokens":3,"total_tokens":5}})"});
  auto config = Config(upstream, Api::OpenAICompletions, "deepseek", "deepseek-v4-flash");
  config.max_output_tokens = 12;
  config.temperature = 0.5;
  config.top_p = 1;
  ChatCompletionsClient client(config, "test-key");

  const auto result = client.Generate(Prompt(), nullptr);
  const auto captured = upstream.Request();
  EXPECT_EQ(captured.headers.find("POST /v1/chat/completions HTTP/1.1\r\n"), 0u);
  EXPECT_NE(captured.headers.find("\r\nAuthorization: Bearer test-key\r\n"), std::string::npos);
  const auto sent = Json::parse(captured.body);
  EXPECT_EQ(sent, Json::parse(R"({"model":"deepseek-v4-flash","stream":false,
    "messages":[
      {"role":"system","content":"system text"},{"role":"user","content":"hello"},
      {"role":"assistant","content":"prior answer"},{"role":"user","content":"again"}],
    "max_tokens":12,"temperature":0.5,"top_p":1,"thinking":{"type":"enabled"},"reasoning_effort":"high"})"));

  const auto *reply = std::get_if<ChatResponse>(&result);
  ASSERT_NE(reply, nullptr);
  EXPECT_EQ(reply->reply, "answer");
  EXPECT_EQ(reply->reasoning, "because");
  EXPECT_EQ(reply->finish_reason, FinishReason::Length);
  EXPECT_EQ(reply->usage.ConfirmedTokens(), 5u);
  EXPECT_FALSE(reply->usage.Missing());
}

TEST(UpstreamProtocolTest, ChatCompletionsContinuesSavedThinkingAndAppliesCumulativeStreamUsage)
{
  LoopbackHttp upstream({Sse({
      R"({"choices":[{"index":1,"delta":{"content":"ignored"}}]})",
      R"({"choices":[{"index":0,"delta":{"reasoning_content":"推理","content":"新"}}],
          "usage":{"prompt_tokens_details":{"cached_tokens":2},"prompt_cache_hit_tokens":3,
                   "prompt_cache_miss_tokens":6,"completion_tokens_details":{"reasoning_tokens":3}}})",
      R"({"choices":[{"index":0,"delta":{"refusal":"拒绝"},"finish_reason":null}]})",
      R"({"choices":[{"index":0,"delta":{"content":null,"reasoning_content":null},"finish_reason":"stop"}]})",
      R"({"choices":[],"usage":{"prompt_tokens":10,"completion_tokens":4,"total_tokens":14}})",
      "[DONE]",
  }), 200, "text/event-stream"});
  ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions, "deepseek", "deepseek-v4-flash"), "test-key");
  auto request = Prompt();
  request.prefix = AssistantPrefix{"  ", "saved reasoning"};
  request.reasoning_effort = ReasoningEffort::Max;
  std::string body, reasoning;

  const auto result = client.Stream(request, SaveTo(body), nullptr, SaveTo(reasoning));
  const auto captured = upstream.Request();
  EXPECT_EQ(captured.headers.find("POST /beta/chat/completions HTTP/1.1\r\n"), 0u);
  EXPECT_NE(captured.headers.find("\r\nAccept: text/event-stream\r\n"), std::string::npos);
  const auto sent = Json::parse(captured.body);
  EXPECT_EQ(sent.at("messages").back(), Json::parse(R"({"role":"assistant","prefix":true,
    "content":"","reasoning_content":"saved reasoning"})"));
  EXPECT_EQ(sent.at("reasoning_effort"), "max");
  EXPECT_EQ(sent.at("stream_options").at("include_usage"), true);

  const auto *reply = std::get_if<ChatResponse>(&result);
  ASSERT_NE(reply, nullptr);
  EXPECT_EQ(reply->reply, "新拒绝");
  EXPECT_EQ(reply->reasoning, "推理");
  EXPECT_EQ(body, reply->reply);
  EXPECT_EQ(reasoning, reply->reasoning);
  EXPECT_EQ(reply->finish_reason, FinishReason::Refusal);
  EXPECT_EQ(reply->usage.ConfirmedTokens(), 14u);
  EXPECT_FALSE(reply->usage.Missing());
}

TEST(UpstreamProtocolTest, ResponsesExposesOnlyPublicTextAndReasoningSummaries)
{
  LoopbackHttp upstream({R"({"status":"completed","output":[
    {"type":"reasoning","encrypted_content":"private","summary":[{"type":"summary_text","text":"why"},{"type":"other"}]},
    {"type":"message","content":[{"type":"thinking","thinking":" now"},{"type":"output_text","text":"answer"},
                                {"type":"text","text":"!"},{"type":"refusal","refusal":" no"},{"type":"OTHER"}]}],
    "usage":{"input_tokens_details":{"cached_tokens":4},
             "output_tokens_details":{"reasoning_tokens":3,"safety_tokens":2}}})"});
  auto config = Config(upstream, Api::OpenAIResponses);
  config.max_output_tokens = 7;
  config.temperature = 0;
  config.top_p = 0.25;
  ResponsesClient client(config, "test-key");

  const auto result = client.Generate(Prompt(), nullptr);
  const auto captured = upstream.Request();
  EXPECT_EQ(captured.headers.find("POST /v1/responses HTTP/1.1\r\n"), 0u);
  const auto sent = Json::parse(captured.body);
  EXPECT_EQ(sent.at("input").size(), 4u);
  EXPECT_EQ(sent.at("max_output_tokens"), 7);
  EXPECT_EQ(sent.at("temperature"), 0);
  EXPECT_EQ(sent.at("top_p"), 0.25);

  const auto *reply = std::get_if<ChatResponse>(&result);
  ASSERT_NE(reply, nullptr);
  EXPECT_EQ(reply->reply, "answer! no");
  EXPECT_EQ(reply->reasoning, "why now");
  EXPECT_EQ(reply->finish_reason, FinishReason::Refusal);
  EXPECT_EQ(reply->usage.ConfirmedTokens(), 9u);
  EXPECT_TRUE(reply->usage.Missing());
}

TEST(UpstreamProtocolTest, ResponsesFinishesIncompleteStreamWithLengthReason)
{
  const auto payload = "event: response.reasoning_summary_text.delta\ndata: {\"delta\":\"thought\"}\n\n" + Sse({
      R"({"type":"response.output_item.added","item":{"type":"message"}})",
      R"({"type":"response.output_item.added","item":{"type":"reasoning","encrypted_content":"private"}})",
      R"({"type":"response.output_text.delta","delta":"word"})",
      R"({"type":"response.incomplete","response":{"status":"incomplete",
          "incomplete_details":{"reason":"max_output_tokens"},"usage":{"input_tokens":3,"output_tokens":4}}})",
  });
  LoopbackHttp upstream({payload, 200, "text/event-stream"});
  ResponsesClient client(Config(upstream, Api::OpenAIResponses), "test-key");
  std::string body, reasoning;

  const auto result = client.Stream(Prompt(), SaveTo(body), nullptr, SaveTo(reasoning));

  const auto *reply = std::get_if<ChatResponse>(&result);
  ASSERT_NE(reply, nullptr);
  EXPECT_EQ(body, "word");
  EXPECT_EQ(reasoning, "thought");
  EXPECT_EQ(reply->reply, body);
  EXPECT_EQ(reply->reasoning, reasoning);
  EXPECT_EQ(reply->finish_reason, FinishReason::Length);
  EXPECT_EQ(reply->usage.ConfirmedTokens(), 7u);
  EXPECT_FALSE(reply->usage.Missing());
}

TEST(UpstreamProtocolTest, MessagesUsesProtocolHeadersAndSeparatesSystemMessageAndSignature)
{
  LoopbackHttp upstream({R"({"content":[{"type":"thinking","thinking":"why","signature":"private"},
    {"type":"text","text":"answer"},{"type":"signature","signature":"secret"}],"stop_reason":"end_turn",
    "usage":{"input_tokens":2,"cache_read_input_tokens":6,"cache_creation_input_tokens":7,"output_tokens":1}})"});
  auto config = Config(upstream, Api::AnthropicMessages);
  config.max_output_tokens = 31;
  config.temperature = 0;
  MessagesClient client(config, "test-key");
  auto request = Prompt();
  request.messages.insert(request.messages.begin() + 1, {Role::System, "second system line"});

  const auto result = client.Generate(request, nullptr);
  const auto captured = upstream.Request();
  EXPECT_EQ(captured.headers.find("POST /v1/messages HTTP/1.1\r\n"), 0u);
  EXPECT_NE(captured.headers.find("\r\nx-api-key: test-key\r\n"), std::string::npos);
  EXPECT_NE(captured.headers.find("\r\nanthropic-version: 2023-06-01\r\n"), std::string::npos);
  EXPECT_EQ(captured.headers.find("\r\nAuthorization:"), std::string::npos);
  const auto sent = Json::parse(captured.body);
  EXPECT_EQ(sent.at("system"), "system text\n\nsecond system line");
  EXPECT_EQ(sent.at("messages"), Json::parse(R"([
    {"role":"user","content":"hello"},{"role":"assistant","content":"prior answer"},{"role":"user","content":"again"}])"));
  EXPECT_EQ(sent.at("max_tokens"), 31);
  EXPECT_EQ(sent.at("temperature"), 0);
  EXPECT_FALSE(sent.contains("top_p"));

  const auto *reply = std::get_if<ChatResponse>(&result);
  ASSERT_NE(reply, nullptr);
  EXPECT_EQ(reply->reply, "answer");
  EXPECT_EQ(reply->reasoning, "why");
  EXPECT_EQ(reply->finish_reason, FinishReason::Stop);
  EXPECT_EQ(reply->usage.ConfirmedTokens(), 16u);
  EXPECT_FALSE(reply->usage.Missing());
}

TEST(UpstreamProtocolTest, MessagesStreamsTextThinkingAndCumulativeUsage)
{
  LoopbackHttp upstream({Sse({
      R"({"type":"message_start","message":{"usage":{"input_tokens":5,"output_tokens":1,
          "cache_creation":{"ephemeral_5m_input_tokens":2,"ephemeral_1h_input_tokens":4}}}})",
      R"({"type":"content_block_start","content_block":{"type":"thinking","thinking":"why"}})",
      R"({"type":"content_block_delta","delta":{"type":"thinking_delta","thinking":" now"}})",
      R"({"type":"content_block_delta","delta":{"type":"signature_delta","signature":"ignore"}})",
      R"({"type":"content_block_start","content_block":{"type":"text","text":"an"}})",
      R"({"type":"content_block_delta","delta":{"type":"text_delta","text":"swer"}})",
      R"({"type":"message_delta","delta":{"stop_reason":null},"usage":{"output_tokens":2}})",
      R"({"type":"message_delta","delta":{"stop_reason":"max_tokens"},"usage":{"cache_read_input_tokens":1,
          "cache_creation_input_tokens":6,"output_tokens":4}})",
      R"({"type":"message_stop"})",
  }), 200, "text/event-stream"});
  auto config = Config(upstream, Api::AnthropicMessages);
  config.top_p = 0.5;
  MessagesClient client(config, "test-key");
  std::string body, reasoning;

  const auto result = client.Stream({{{Role::User, "question"}}, {}, {}}, SaveTo(body), nullptr, SaveTo(reasoning));
  const auto sent = Json::parse(upstream.Request().body);
  EXPECT_FALSE(sent.contains("system"));
  EXPECT_EQ(sent.at("max_tokens"), 4096);
  EXPECT_EQ(sent.at("top_p"), 0.5);

  const auto *reply = std::get_if<ChatResponse>(&result);
  ASSERT_NE(reply, nullptr);
  EXPECT_EQ(body, "answer");
  EXPECT_EQ(reasoning, "why now");
  EXPECT_EQ(reply->reply, body);
  EXPECT_EQ(reply->reasoning, reasoning);
  EXPECT_EQ(reply->finish_reason, FinishReason::Length);
  EXPECT_EQ(reply->usage.ConfirmedTokens(), 16u);
  EXPECT_FALSE(reply->usage.Missing());
}

TEST(UpstreamProtocolTest, MapsHttpErrorsWithoutLeakingTheUpstreamErrorBody)
{
  const struct {
    int status;
    const char *body;
    ErrorCode error;
    bool continuation = false;
  } cases[] = {
      {401, R"({"error":{"message":"private-upstream-detail"}})", ErrorCode::Authentication},
      {403, "private-upstream-detail", ErrorCode::Authentication},
      {429, "private-upstream-detail", ErrorCode::RateLimited},
      {503, "private-upstream-detail", ErrorCode::Upstream},
      {413, R"({"error":{"code":"context_length_exceeded"}})", ErrorCode::ResourceLimit},
      {400, R"({"error":{"code":"context_length_exceeded","message":"private-upstream-detail"}})", ErrorCode::ContextLengthExceeded},
      {422, R"({"error":{"message":"CONTEXT WINDOW too small: private-upstream-detail"}})", ErrorCode::ContextLengthExceeded},
      {400, R"({"error":{"message":"private-upstream-detail"}})", ErrorCode::Upstream},
      {422, R"({"error":{"code":"unsupported_reasoning_prefix"}})", ErrorCode::UnsupportedReasoningPrefix, true},
      {400, R"({"error":{"message":"reasoning_content is NOT SUPPORTED"}})", ErrorCode::UnsupportedReasoningPrefix, true},
  };
  for (const auto &sample : cases)
  {
    SCOPED_TRACE(sample.body);
    LoopbackHttp upstream({sample.body, sample.status});
    ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions, "deepseek", "deepseek-v4-flash"), "test-key");
    auto request = Prompt();
    if (sample.continuation)
      request.prefix = AssistantPrefix{"", "saved reasoning"};
    ExpectError(client.Generate(request, nullptr), sample.error, sample.status);
  }
}

TEST(UpstreamProtocolTest, DoesNotDisableReasoningContinuationAfterAnIncompleteErrorResponse)
{
  const std::string body = R"({"error":{"code":"unsupported_reasoning_prefix","message":"private-upstream-detail"}})";
  LoopbackHttp upstream(LoopbackHttp::RawResponse{},
      "HTTP/1.1 422 Unprocessable Entity\r\nContent-Type: application/json\r\nContent-Length: " +
      std::to_string(body.size() + 10) + "\r\nConnection: close\r\n\r\n" + body);
  ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions, "deepseek", "deepseek-v4-flash"), "test-key");
  auto request = Prompt();
  request.prefix = AssistantPrefix{"", "saved reasoning"};

  ExpectError(client.Generate(request, nullptr), ErrorCode::Upstream, 422);
  EXPECT_EQ(upstream.Request().headers.find("POST /beta/chat/completions HTTP/1.1\r\n"), 0u);
}

TEST(UpstreamProtocolTest, PreservesUsageAndReportsTransportFailureWhenThePeerTruncatesAnSseReply)
{
  const auto body = Sse({
      R"({"choices":[],"usage":{"prompt_tokens":5,"completion_tokens":2,"total_tokens":7}})",
      R"({"choices":[{"delta":{"content":"verified prefix"}}]})",
  });
  LoopbackHttp upstream(LoopbackHttp::RawResponse{},
      "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: " +
      std::to_string(body.size() + 10) + "\r\nConnection: close\r\n\r\n" + body);
  const ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
  std::string delivered;
  const auto result = client.Stream(Prompt(), SaveTo(delivered), nullptr);

  ExpectError(result, ErrorCode::Transport);
  const auto *error = std::get_if<Error>(&result);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->usage.ConfirmedTokens(), 7u);
  EXPECT_EQ(delivered, "verified prefix");
}

TEST(UpstreamProtocolTest, CancellationAfterSendingTheRequestPreventsResponseDelivery)
{
  const auto cancel = std::make_shared<std::atomic<bool>>(false);
  const auto body = Sse({R"({"choices":[{"delta":{"content":"late reply"},"finish_reason":"stop"}]})",
                         "[DONE]"});
  LoopbackHttp upstream({body, 200, "text/event-stream"}, [&] { cancel->store(true); });
  const ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
  std::string delivered;
  const auto result = client.Stream(Prompt(), SaveTo(delivered), cancel);
  ExpectError(result, ErrorCode::Cancelled);
  EXPECT_TRUE(delivered.empty());
  EXPECT_EQ(upstream.Request().headers.find("POST /v1/chat/completions HTTP/1.1\r\n"), 0u);
}

TEST(UpstreamProtocolTest, ObservesClientCancellationIndependentlyOfTheModelLease)
{
  const auto lease = std::make_shared<std::atomic<bool>>(false);
  const auto disconnected = std::make_shared<std::atomic<bool>>(false);
  LoopbackHttp upstream({R"({"choices":[{"message":{"content":"too late"},"finish_reason":"stop"}]})"},
                        [&] { disconnected->store(true); });
  const ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
  ExpectError(client.Generate(Prompt(), {lease, disconnected}), ErrorCode::Cancelled);
  EXPECT_FALSE(lease->load());
}

TEST(UpstreamProtocolTest, CancelsBetweenChunksWithoutDeliveringMoreTextOrUsage)
{
  const auto chunk = [](std::string_view payload) {
    std::ostringstream wire;
    wire << std::hex << payload.size() << "\r\n" << payload << "\r\n";
    return wire.str();
  };
  const auto first = Sse({
      R"({"choices":[],"usage":{"prompt_tokens":5,"completion_tokens":2,"total_tokens":7}})",
      R"({"choices":[{"delta":{"content":"first chunk"}}]})",
  });
  const auto next = Sse({
      R"({"choices":[{"delta":{"content":"later chunk"},"finish_reason":"stop"}],
          "usage":{"prompt_tokens":5,"completion_tokens":9,"total_tokens":14}})",
      "[DONE]",
  });
  LoopbackHttp upstream(LoopbackHttp::RawResponse{},
      "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nTransfer-Encoding: chunked\r\n"
      "Connection: close\r\n\r\n" + chunk(first) + chunk(next) + "0\r\n\r\n");
  const ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
  const auto cancel = std::make_shared<std::atomic<bool>>(false);
  std::vector<std::string> delivered;
  const auto result = client.Stream(Prompt(), [&](const std::string &text) {
    delivered.push_back(text);
    cancel->store(true);
    return true;
  }, cancel);
  ExpectError(result, ErrorCode::Cancelled);
  const auto *error = std::get_if<Error>(&result);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(delivered, (std::vector<std::string>{"first chunk"}));
  EXPECT_EQ(error->usage.ConfirmedTokens(), 7u);
  EXPECT_FALSE(error->usage.Missing());
  EXPECT_FALSE(error->finish_reason);
}

TEST(UpstreamProtocolTest, RejectsMalformedUnsupportedAndIncompleteEvents)
{
  const std::pair<const char *, ErrorCode> bad_chat_events[] = {
      {"[DONE]", ErrorCode::InvalidResponse},
      {"[]", ErrorCode::InvalidResponse},
      {"not JSON", ErrorCode::InvalidResponse},
      {R"({"choices":[{"delta":{"content":"partial"}}]})", ErrorCode::InvalidResponse},
      {R"({"choices":[{"finish_reason":"function_call"}]})", ErrorCode::UnsupportedFeature},
      {R"({"choices":[{"delta":{"tool_calls":[]}}]})", ErrorCode::UnsupportedFeature},
      {R"({"error":{"message":"private-upstream-detail"}})", ErrorCode::Upstream},
  };
  const TextSink accept = [](const std::string &) { return true; };
  for (const auto &[event, expected] : bad_chat_events)
  {
    SCOPED_TRACE(event);
    LoopbackHttp upstream({Sse({event}), 200, "text/event-stream"});
    ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
    ExpectError(client.Stream(Prompt(), accept, nullptr), expected);
  }

  const std::pair<const char *, ErrorCode> bad_responses_events[] = {
      {R"({"type":"response.failed","response":{"usage":{"input_tokens":2,"output_tokens":3}}})", ErrorCode::Upstream},
      {R"({"type":"response.incomplete","response":{"status":"incomplete","incomplete_details":null}})", ErrorCode::Upstream},
      {R"({"type":"response.completed","response":{}})", ErrorCode::InvalidResponse},
      {R"({"type":"response.output_item.added","item":{"type":"function_call"}})", ErrorCode::UnsupportedFeature},
  };
  for (const auto &[event, expected] : bad_responses_events)
  {
    SCOPED_TRACE(event);
    LoopbackHttp upstream({Sse({event}), 200, "text/event-stream"});
    ResponsesClient client(Config(upstream, Api::OpenAIResponses), "test-key");
    ExpectError(client.Stream(Prompt(), accept, nullptr), expected);
  }

  const std::pair<const char *, ErrorCode> bad_messages_events[] = {
      {R"({"type":"message_stop"})", ErrorCode::InvalidResponse},
      {R"({"type":"content_block_start","content_block":{"type":"server_tool_use"}})", ErrorCode::UnsupportedFeature},
      {R"({"type":"message_delta","delta":{"stop_reason":"tool_use"}})", ErrorCode::UnsupportedFeature},
      {R"({"type":"error","usage":{"input_tokens":2,"output_tokens":3}})", ErrorCode::Upstream},
  };
  for (const auto &[event, expected] : bad_messages_events)
  {
    SCOPED_TRACE(event);
    LoopbackHttp upstream({Sse({event}), 200, "text/event-stream"});
    MessagesClient client(Config(upstream, Api::AnthropicMessages), "test-key");
    ExpectError(client.Stream(Prompt(), accept, nullptr), expected);
  }
}

TEST(UpstreamProtocolTest, RejectsMalformedJsonAndUnsupportedRegularResponseShapes)
{
  const std::pair<const char *, ErrorCode> completions[] = {
      {"not JSON", ErrorCode::InvalidResponse},
      {R"({"choices":[]})", ErrorCode::InvalidResponse},
      {R"({"choices":[{"finish_reason":"stop","message":{"content":3}}]})", ErrorCode::InvalidResponse},
      {R"({"choices":[{"finish_reason":"tool_calls"}]})", ErrorCode::UnsupportedFeature},
      {R"({"choices":[{"finish_reason":"stop","message":{"content":" \t\u3000"}}]})", ErrorCode::InvalidResponse},
  };
  for (const auto &[body, expected] : completions)
  {
    SCOPED_TRACE(body);
    LoopbackHttp upstream({body});
    ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
    ExpectError(client.Generate(Prompt(), nullptr), expected);
  }

  const std::pair<const char *, ErrorCode> responses[] = {
      {R"({"output":{},"status":"completed"})", ErrorCode::InvalidRequest},
      {R"({"output":[{"type":"image"}],"status":"completed"})", ErrorCode::UnsupportedFeature},
      {R"({"output":[{"type":"message","content":[{"type":"function_call"}]}],"status":"completed"})",
       ErrorCode::UnsupportedFeature},
      {R"({"output":[],"status":"cancelled"})", ErrorCode::Upstream},
      {R"({"output":[],"status":"failed"})", ErrorCode::Upstream},
      {R"({"output":[],"status":"queued"})", ErrorCode::InvalidResponse},
  };
  for (const auto &[body, expected] : responses)
  {
    SCOPED_TRACE(body);
    LoopbackHttp upstream({body});
    ResponsesClient client(Config(upstream, Api::OpenAIResponses), "test-key");
    ExpectError(client.Generate(Prompt(), nullptr), expected);
  }

  const std::pair<const char *, ErrorCode> messages[] = {
      {R"({"error":{"message":"private-upstream-detail"}})", ErrorCode::Upstream},
      {R"({"content":{},"stop_reason":"end_turn"})", ErrorCode::InvalidRequest},
      {R"({"content":[{"type":"text","text":false}],"stop_reason":"end_turn"})", ErrorCode::InvalidResponse},
      {R"({"content":[{"type":"tool_use"}],"stop_reason":"end_turn"})", ErrorCode::UnsupportedFeature},
      {R"({"content":[],"stop_reason":"tool_use"})", ErrorCode::UnsupportedFeature},
  };
  for (const auto &[body, expected] : messages)
  {
    SCOPED_TRACE(body);
    LoopbackHttp upstream({body});
    MessagesClient client(Config(upstream, Api::AnthropicMessages), "test-key");
    ExpectError(client.Generate(Prompt(), nullptr), expected);
  }
}

TEST(UpstreamProtocolTest, AcceptsRefusalWithoutTextAndRetainsPartialUsageOnErrors)
{
  {
    LoopbackHttp upstream({R"({"choices":[{"finish_reason":"content_filter","message":{"content":null}}]})"});
    ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
    const auto result = client.Generate(Prompt(), nullptr);
    const auto *reply = std::get_if<ChatResponse>(&result);
    ASSERT_NE(reply, nullptr);
    EXPECT_TRUE(reply->reply.empty());
    EXPECT_EQ(reply->finish_reason, FinishReason::Refusal);
  }

  {
    LoopbackHttp upstream({R"({"choices":[{"finish_reason":"stop","message":{"content":"answer"}}],
        "usage":{"prompt_tokens_details":{"cached_tokens":2},"prompt_cache_hit_tokens":3,
                 "prompt_cache_miss_tokens":6,"completion_tokens_details":{"reasoning_tokens":3}}})"});
    ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
    const auto result = client.Generate(Prompt(), nullptr);
    const auto *reply = std::get_if<ChatResponse>(&result);
    ASSERT_NE(reply, nullptr);
    EXPECT_EQ(reply->usage.input_tokens, 9u);
    EXPECT_EQ(reply->usage.output_tokens, 3u);
    EXPECT_EQ(reply->usage.ConfirmedTokens(), 12u);
    EXPECT_TRUE(reply->usage.Missing());
  }

  LoopbackHttp upstream({Sse({
      R"({"type":"message_start","message":{"usage":{"input_tokens":5,"output_tokens":1,
          "cache_creation":{"ephemeral_5m_input_tokens":2,"ephemeral_1h_input_tokens":4}}}})",
      R"({"type":"error","error":{"message":"private-upstream-detail"}})",
  }), 200, "text/event-stream"});
  MessagesClient client(Config(upstream, Api::AnthropicMessages), "test-key");
  const auto result = client.Stream(Prompt(), [](const std::string &) { return true; }, nullptr);
  ExpectError(result, ErrorCode::Upstream);
  const auto *error = std::get_if<Error>(&result);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->usage.ConfirmedTokens(), 12u);
  EXPECT_TRUE(error->usage.Missing());
}

TEST(UpstreamProtocolTest, EnforcesTransportLimitsAndHandlesConsumerStop)
{
  const auto body = Sse({R"({"choices":[{"delta":{"content":"answer"},"finish_reason":"stop"}]})", "[DONE]"});
  const TextSink accept = [](const std::string &) { return true; };
  {
    LoopbackHttp upstream({body, 200, "text/event-stream"});
    auto config = Config(upstream, Api::OpenAICompletions);
    config.max_stream_bytes = body.size() - 1;
    ChatCompletionsClient client(config, "test-key");
    ExpectError(client.Stream(Prompt(), accept, nullptr), ErrorCode::ResourceLimit);
  }
  {
    LoopbackHttp upstream({body, 200, "text/event-stream"});
    auto config = Config(upstream, Api::OpenAICompletions);
    config.max_sse_event_bytes = 32;
    ChatCompletionsClient client(config, "test-key");
    ExpectError(client.Stream(Prompt(), accept, nullptr), ErrorCode::ResourceLimit);
  }
  {
    LoopbackHttp upstream({R"({"choices":[]})"});
    auto config = Config(upstream, Api::OpenAICompletions);
    config.max_response_bytes = 3;
    ChatCompletionsClient client(config, "test-key");
    ExpectError(client.Generate(Prompt(), nullptr), ErrorCode::ResourceLimit);
  }
  {
    LoopbackHttp upstream({body, 200, "text/event-stream"});
    ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
    ExpectError(client.Stream(Prompt(), [](const std::string &) { return false; }, nullptr), ErrorCode::Cancelled);
  }
  {
    LoopbackHttp upstream({R"({"choices":[]})"});
    ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
    ExpectError(client.Stream(Prompt(), accept, nullptr), ErrorCode::InvalidResponse);
  }
}

TEST(UpstreamProtocolTest, ReportsTheTotalDeadlineAfterConnectingToTheUpstream)
{
  for (const bool stream : {false, true})
  {
    SCOPED_TRACE(stream);
    std::promise<void> response_allowed;
    const auto gate = response_allowed.get_future();
    LoopbackHttp upstream({R"({"choices":[]})"}, [&] { gate.wait_for(4s); });
    auto config = Config(upstream, Api::OpenAICompletions);
    config.connect_timeout = 250ms;
    config.timeout = 1000ms;
    const ChatCompletionsClient client(config, "test-key");
    const auto result = stream
        ? client.Stream(Prompt(), [](const std::string &) { return true; }, nullptr)
        : client.Generate(Prompt(), nullptr);
    response_allowed.set_value();
    ExpectError(result, ErrorCode::Timeout);
    EXPECT_EQ(upstream.Request().headers.find("POST /v1/chat/completions HTTP/1.1\r\n"), 0u);
  }
}

TEST(UpstreamProtocolTest, AbortsSafelyWhenAnUpstreamHeaderCannotBeStored)
{
  const std::string header = "X-Test-Allocation: " + std::string(847, 'x') + "\r\n";
  LoopbackHttp upstream(LoopbackHttp::RawResponse{}, "HTTP/1.1 200 OK\r\n" + header +
                        "Content-Length: 0\r\nConnection: close\r\n\r\n");
  const ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
  const auto prompt = Prompt();
  const auto [result, triggered] = [&] {
    chat::test::AllocationFault fault(header.size() + 1);
    auto outcome = client.Generate(prompt, nullptr);
    return std::make_pair(std::move(outcome), fault.Triggered());
  }();
  EXPECT_TRUE(triggered);
  ExpectError(result, ErrorCode::Transport);
}

TEST(UpstreamProtocolTest, AbortsSafelyWhenAnUpstreamBodyCannotBeStored)
{
  const std::string body(777, 'x');
  LoopbackHttp upstream({body});
  const ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
  const auto prompt = Prompt();
  const auto [result, triggered] = [&] {
    chat::test::AllocationFault fault(body.size() + 1);
    auto outcome = client.Generate(prompt, nullptr);
    return std::make_pair(std::move(outcome), fault.Triggered());
  }();
  EXPECT_TRUE(triggered);
  ExpectError(result, ErrorCode::Internal);
  ASSERT_NE(std::get_if<Error>(&result), nullptr);
  EXPECT_EQ(std::get<Error>(result).message, "接收模型响应失败。");
}

class FailingEventClient final : public ModelClient
{
public:
  explicit FailingEventClient(ModelConfig config) : ModelClient(std::move(config), "test-key") {}
  bool FaultTriggered() const { return fault_ && fault_->Triggered(); }

private:
  const char *Endpoint() const override { return "/chat/completions"; }
  Json RequestBody(const ChatRequest &, bool) const override { return {{"stream", true}}; }
  void ParseBody(const Json &, ModelResponseState &) const override {}
  bool ParseEvent(const SseEvent &, ModelResponseState &) const override
  {
    fault_.emplace(std::string_view("流式回调执行失败。").size() + 1);
    throw std::exception();
  }

  mutable std::optional<chat::test::AllocationFault> fault_;
};

TEST(UpstreamProtocolTest, ReportsAStreamErrorWhenTheEventErrorCannotBeAllocated)
{
  LoopbackHttp upstream({Sse({"{}"}), 200, "text/event-stream"});
  const FailingEventClient client(Config(upstream, Api::OpenAICompletions));
  const auto result = client.Stream(Prompt(), [](const std::string &) { return true; }, nullptr);
  ASSERT_TRUE(client.FaultTriggered());
  ExpectError(result, ErrorCode::Internal);
  ASSERT_NE(std::get_if<Error>(&result), nullptr);
  EXPECT_EQ(std::get<Error>(result).message, "处理模型事件失败。");
}

TEST(UpstreamProtocolTest, StopsAfterAConsumerThrowsAndPreservesReportedUsage)
{
  const auto body = Sse({
      R"({"choices":[],"usage":{"prompt_tokens":5,"completion_tokens":2,"total_tokens":7}})",
      R"({"choices":[{"delta":{"content":"first chunk"}}]})",
      R"({"choices":[{"delta":{"content":"must not be delivered"},"finish_reason":"stop"}],
          "usage":{"prompt_tokens":5,"completion_tokens":9,"total_tokens":14}})",
      "[DONE]",
  });
  LoopbackHttp upstream({body, 200, "text/event-stream"});
  ChatCompletionsClient client(Config(upstream, Api::OpenAICompletions), "test-key");
  std::vector<std::string> delivered;
  const auto result = client.Stream(Prompt(), [&](const std::string &chunk) -> bool {
    delivered.push_back(chunk);
    throw std::runtime_error("private callback detail");
  }, nullptr);

  ExpectError(result, ErrorCode::Internal);
  const auto *error = std::get_if<Error>(&result);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(delivered, (std::vector<std::string>{"first chunk"}));
  EXPECT_EQ(error->message.find("private callback detail"), std::string::npos);
  EXPECT_EQ(error->usage.ConfirmedTokens(), 7u);
  EXPECT_FALSE(error->usage.Missing());
}

TEST(UpstreamProtocolTest, PreservesGatewayPathsWhenBuildingContinuationEndpoints)
{
  struct Case { const char *base; const char *endpoint; };
  for (const auto &test : {Case{"", "/beta/chat/completions"},
                           Case{"/gateway/v1", "/gateway/beta/chat/completions"},
                           Case{"/gateway/beta", "/gateway/beta/chat/completions"}})
  {
    SCOPED_TRACE(test.base);
    LoopbackHttp upstream({R"({"choices":[{"message":{"content":"continuation"},"finish_reason":"stop"}]})"});
    auto config = Config(upstream, Api::OpenAICompletions, "deepseek", "deepseek-v4-flash");
    config.base_url = upstream.Url(test.base);
    ChatCompletionsClient client(config, "test-key");
    auto request = Prompt();
    request.prefix = AssistantPrefix{"saved", ""};
    const auto result = client.Generate(request, nullptr);
    const auto *reply = std::get_if<ChatResponse>(&result);
    ASSERT_NE(reply, nullptr);
    EXPECT_EQ(reply->reply, "continuation");
    EXPECT_EQ(upstream.Request().headers.find(std::string("POST ") + test.endpoint + " HTTP/1.1\r\n"), 0u);
  }
}
} // namespace
