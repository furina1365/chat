#include "ai/src/protocols/ChatCompletionsClient.hpp"
#include "ai/src/protocols/MessagesClient.hpp"
#include "ai/src/protocols/ResponsesClient.hpp"
#include "ai/src/ModelResponseState.hpp"
#include "common/AssistantText.hpp"
#include "support/curl_allocation_fault.hpp"
#include "support/curl_call_fault.hpp"

#include <gtest/gtest.h>

#include <stdexcept>

namespace
{
using namespace ai;

ModelConfig LocalConfig(Api api, const std::string &provider = "local", const std::string &model = "test")
{
  ModelConfig config;
  config.provider = provider;
  config.api = api;
  config.base_url = "http://127.0.0.1:1/v1";
  config.model = model;
  return config;
}

ChatRequest Prompt()
{
  return {{{Role::User, "hello"}}, {}, {}};
}

void ExpectRejected(const Result<ChatResponse> &result, ErrorCode code)
{
  const auto *error = std::get_if<Error>(&result);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->code, code);
  EXPECT_FALSE(error->upstream_called);
  EXPECT_FALSE(error->http_status);
  EXPECT_FALSE(error->message.empty());
}

TEST(ModelClientTest, RestrictsReasoningEffortAndContinuationToSupportedModels)
{
  for (const auto *model : {"deepseek-flash", "deepseek-v4-flash", "deepseek-v4-flash-vision-exp", "deepseek-v4-pro"})
  {
    SCOPED_TRACE(model);
    ChatCompletionsClient known(LocalConfig(Api::OpenAICompletions, "deepseek", model), "test-key");
    EXPECT_TRUE(known.SupportsReasoningEffort());
    EXPECT_TRUE(known.SupportsPrefixCompletion(false));
    EXPECT_EQ(known.SupportsPrefixCompletion(true), std::string_view(model) != "deepseek-v4-pro");
  }
  ChatCompletionsClient unknown(LocalConfig(Api::OpenAICompletions, "deepseek", "unlisted"), "test-key");
  EXPECT_FALSE(unknown.SupportsReasoningEffort());
  EXPECT_FALSE(unknown.SupportsPrefixCompletion(false));
  EXPECT_FALSE(unknown.SupportsPrefixCompletion(true));

  ChatCompletionsClient other_provider(LocalConfig(Api::OpenAICompletions, "other", "deepseek-v4-flash"), "test-key");
  EXPECT_FALSE(other_provider.SupportsReasoningEffort());
  ResponsesClient other_api(LocalConfig(Api::OpenAIResponses, "deepseek", "deepseek-v4-flash"), "test-key");
  EXPECT_FALSE(other_api.SupportsReasoningEffort());

  auto request = Prompt();
  request.reasoning_effort = ReasoningEffort::High;
  ExpectRejected(other_api.Generate(request, nullptr), ErrorCode::UnsupportedFeature);
  request.reasoning_effort.reset();
  request.prefix = AssistantPrefix{"body", "saved reasoning"};
  ExpectRejected(unknown.Generate(request, nullptr), ErrorCode::UnsupportedFeature);
  request.prefix = AssistantPrefix{"  ", "saved reasoning"};
  ChatCompletionsClient pro(LocalConfig(Api::OpenAICompletions, "deepseek", "deepseek-v4-pro"), "test-key");
  ExpectRejected(pro.Generate(request, nullptr), ErrorCode::UnsupportedFeature);
}

TEST(ModelClientTest, RejectsPreCancelledRequestsAndInvalidInputsBeforeContactingUpstream)
{
  ChatCompletionsClient client(LocalConfig(Api::OpenAICompletions, "deepseek", "deepseek-v4-flash"), "test-key");
  const auto okay = Prompt();
  const auto cancelled = std::make_shared<std::atomic<bool>>(true);
  ExpectRejected(client.Generate(okay, cancelled), ErrorCode::Cancelled);
  const auto active = std::make_shared<std::atomic<bool>>(false);
  ExpectRejected(client.Generate(okay, {active, cancelled}), ErrorCode::Cancelled);
  ExpectRejected(client.Generate(okay, {cancelled, active}), ErrorCode::Cancelled);
  ExpectRejected(client.Stream(okay, {}, nullptr), ErrorCode::InvalidRequest);
  ExpectRejected(client.Generate({}, nullptr), ErrorCode::InvalidRequest);

  auto request = okay;
  request.messages.assign(201, {Role::User, "message"});
  ExpectRejected(client.Generate(request, nullptr), ErrorCode::InvalidRequest);
  request = okay;
  request.messages.front().content.clear();
  ExpectRejected(client.Generate(request, nullptr), ErrorCode::InvalidRequest);
  request = okay;
  request.messages.front().role = static_cast<Role>(999);
  ExpectRejected(client.Generate(request, nullptr), ErrorCode::InvalidRequest);

  request = okay;
  request.prefix = AssistantPrefix{"x", std::string(chat::kMaxAssistantTextBytes - 1, 'r')};
  ExpectRejected(client.Generate(request, nullptr), ErrorCode::ResourceLimit);
}

TEST(ModelClientTest, MessagesRejectsDeveloperAndNonLeadingSystemRoles)
{
  MessagesClient client(LocalConfig(Api::AnthropicMessages), "test-key");
  auto request = Prompt();
  request.messages.insert(request.messages.begin(), {Role::Developer, "developer message"});
  ExpectRejected(client.Generate(request, nullptr), ErrorCode::UnsupportedFeature);
  request = Prompt();
  request.messages.push_back({Role::System, "late system"});
  ExpectRejected(client.Generate(request, nullptr), ErrorCode::UnsupportedFeature);
}

TEST(ModelClientTest, RejectsMalformedBaseUrlsBeforeSendingAContinuation)
{
  auto config = LocalConfig(Api::OpenAICompletions, "deepseek", "deepseek-v4-flash");
  auto request = Prompt();
  request.prefix = AssistantPrefix{"saved body", ""};
  for (const auto *url : {"", "http://", "http://[broken"})
  {
    SCOPED_TRACE(url);
    config.base_url = url;
    ChatCompletionsClient client(config, "test-key");
    ExpectRejected(client.Generate(request, nullptr), ErrorCode::InvalidRequest);
  }
}

TEST(ModelClientTest, RejectsContinuationWhenCurlCannotAssembleTheFinalAddress)
{
  using chat::test::CurlCallFault;
  using chat::test::CurlUrlCall;
  const auto config = LocalConfig(Api::OpenAICompletions, "deepseek", "deepseek-v4-flash");
  const ChatCompletionsClient client(config, "test-key");
  auto request = Prompt();
  request.prefix = AssistantPrefix{"saved body", ""};

  const CurlCallFault::Call calls[] = {CurlUrlCall::Create, CURLUPART_PATH, CurlUrlCall::SetPath, CURLUPART_URL};
  for (const auto &call : calls)
  {
    CurlCallFault fault(call);
    const auto result = client.Generate(request, nullptr);
    ASSERT_NO_FATAL_FAILURE(ExpectRejected(result, ErrorCode::InvalidRequest));
    EXPECT_TRUE(fault.Triggered());
    EXPECT_EQ(std::get<Error>(result).message, "消息格式无效。");
  }
}

TEST(ModelClientTest, ReportsTransportFailureWhenCurlCannotRegisterOrRunTheTransfer)
{
  using chat::test::CurlMultiCall;
  const ChatCompletionsClient client(LocalConfig(Api::OpenAICompletions), "test-key");
  for (auto operation : {CurlMultiCall::AddHandle, CurlMultiCall::Perform, CurlMultiCall::Poll})
  {
    SCOPED_TRACE(static_cast<int>(operation));
    chat::test::CurlCallFault fault(operation);
    const auto result = client.Generate(Prompt(), nullptr);
    ASSERT_NO_FATAL_FAILURE(ExpectRejected(result, ErrorCode::Transport));
    EXPECT_TRUE(fault.Triggered());
    EXPECT_EQ(std::get<Error>(result).message, "无法连接模型服务或传输中断，请重试。");
  }
}

TEST(ModelClientTest, ReportsTransportFailureWhenCurlHasNoCompletionMessage)
{
  const ChatCompletionsClient client(LocalConfig(Api::OpenAICompletions), "test-key");
  chat::test::CurlCallFault fault(chat::test::CurlMultiCall::ReadCompletion);
  const auto result = client.Generate(Prompt(), nullptr);
  EXPECT_TRUE(fault.Triggered());
  ASSERT_NO_FATAL_FAILURE(ExpectRejected(result, ErrorCode::Transport));
}

class FailingRequestClient final : public ModelClient
{
public:
  using ModelClient::ReadUsage;
  FailingRequestClient() : ModelClient(LocalConfig(Api::OpenAICompletions), "test-key") {}

private:
  const char *Endpoint() const override { return "/chat/completions"; }
  nlohmann::json RequestBody(const ChatRequest &, bool) const override
  {
    throw std::runtime_error("private request construction detail");
  }
  void ParseBody(const nlohmann::json &, ModelResponseState &) const override {}
  bool ParseEvent(const SseEvent &, ModelResponseState &) const override { return false; }
};

TEST(ModelClientTest, DefaultUsageHookPreservesExistingAccounting)
{
  const FailingRequestClient client;
  ModelResponseState state(1024, nullptr, nullptr);
  state.response.usage.total_tokens = 7;
  client.ReadUsage(nlohmann::json{{"usage", {{"total_tokens", 99}}}}, state);
  EXPECT_EQ(state.response.usage.ConfirmedTokens(), 7u);
}

TEST(ModelClientTest, UnexpectedProtocolSetupFailureIsAnInternalErrorBeforeCallingUpstream)
{
  const FailingRequestClient client;
  const auto result = client.Generate(Prompt(), nullptr);
  ExpectRejected(result, ErrorCode::Internal);
  const auto *error = std::get_if<Error>(&result);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->message.find("private request construction detail"), std::string::npos);
}

TEST(ModelClientDeathTest, ReturnsAnInternalErrorWhenCurlCannotCreateTheRequest)
{
  EXPECT_EXIT({
    using chat::test::CurlAllocationFault;
    if (!CurlAllocationFault::Install()) std::_Exit(2);
    const ChatCompletionsClient client(LocalConfig(Api::OpenAICompletions), "test-key");
    CurlAllocationFault::fail = true;
    const auto result = client.Generate(Prompt(), nullptr);
    CurlAllocationFault::fail = false;
    curl_global_cleanup();
    const auto *error = std::get_if<Error>(&result);
    const bool rejected = error && error->code == ErrorCode::Internal &&
        !error->upstream_called && error->message == "无法创建模型请求。";
    std::exit(rejected ? 0 : 1);
  }, ::testing::ExitedWithCode(0), "");
}

class HeaderAllocationFailure final : public ModelClient
{
public:
  HeaderAllocationFailure() : ModelClient(LocalConfig(Api::OpenAICompletions), "test-key") {}

private:
  const char *Endpoint() const override { return "/chat/completions"; }
  std::vector<std::string> AuthHeaders(const std::string &) const override
  {
    chat::test::CurlAllocationFault::fail = true;
    return {"Authorization: Bearer fixture"};
  }
  nlohmann::json RequestBody(const ChatRequest &, bool) const override { return nlohmann::json::object(); }
  void ParseBody(const nlohmann::json &, ModelResponseState &) const override {}
  bool ParseEvent(const SseEvent &, ModelResponseState &) const override { return false; }
};

TEST(ModelClientDeathTest, ReturnsAnInternalErrorWhenCurlCannotStoreAnAuthorizationHeader)
{
  EXPECT_EXIT({
    using chat::test::CurlAllocationFault;
    if (!CurlAllocationFault::Install()) std::_Exit(2);
    const HeaderAllocationFailure client;
    const auto result = client.Generate(Prompt(), nullptr);
    const bool injecting = CurlAllocationFault::fail.exchange(false);
    curl_global_cleanup();
    const auto *error = std::get_if<Error>(&result);
    const bool rejected = injecting && error && error->code == ErrorCode::Internal &&
        !error->upstream_called && error->message == "模型调用失败，请重试。";
    std::exit(rejected ? 0 : 1);
  }, ::testing::ExitedWithCode(0), "");
}

class TransferAllocationFailure final : public ModelClient
{
public:
  TransferAllocationFailure() : ModelClient(LocalConfig(Api::OpenAICompletions), "test-key") {}

private:
  const char *Endpoint() const override
  {
    // The easy handle and request headers have already been allocated.
    chat::test::CurlAllocationFault::fail_next_calloc = true;
    return "/chat/completions";
  }
  nlohmann::json RequestBody(const ChatRequest &, bool) const override { return nlohmann::json::object(); }
  void ParseBody(const nlohmann::json &, ModelResponseState &) const override {}
  bool ParseEvent(const SseEvent &, ModelResponseState &) const override { return false; }
};

TEST(ModelClientDeathTest, ReportsATransportFailureWhenCurlCannotAllocateTheTransfer)
{
  EXPECT_EXIT({
    using chat::test::CurlAllocationFault;
    if (!CurlAllocationFault::Install()) std::_Exit(2);
    const TransferAllocationFailure client;
    const auto result = client.Generate(Prompt(), nullptr);
    const bool injected_failure = !CurlAllocationFault::fail_next_calloc.exchange(false);
    curl_global_cleanup();
    const auto *error = std::get_if<Error>(&result);
    const bool rejected = injected_failure && error && error->code == ErrorCode::Transport &&
        !error->upstream_called && !error->http_status;
    std::exit(rejected ? 0 : 1);
  }, ::testing::ExitedWithCode(0), "");
}
} // namespace
