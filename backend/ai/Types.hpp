#pragma once

#include "notify/Types.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace ai
{
// 沿用 Pi 的 API 类型命名，对应 config.json 的 models 数组中的 api 字段。
enum class Api
{
  OpenAICompletions, // openai-completions
  OpenAIResponses,   // openai-responses
  AnthropicMessages // anthropic-messages
};

struct ModelConfig
{
  std::string provider;
  Api api;
  std::string base_url;    // API 根路径，例如 https://example.com/v1。
  std::string model;

  // 仅从 config.json 的 models 数组加载；缺省或 null 表示使用上游默认值。
  std::optional<std::uint64_t> max_output_tokens;
  std::optional<double> temperature;
  std::optional<double> top_p;

  // timeout 是调用总时长；客户端开始调用时据此计算 deadline。
  std::chrono::milliseconds timeout{60000};
  std::chrono::milliseconds connect_timeout{10000};
  std::optional<std::chrono::milliseconds> stream_idle_timeout;

  // 普通响应体、流式响应体和单条 SSE 事件缓冲的字节上限。
  std::size_t max_response_bytes = 4 * 1024 * 1024;
  std::size_t max_stream_bytes = 64 * 1024 * 1024;
  std::size_t max_sse_event_bytes = 256 * 1024;
  bool supports_image_input = false;
};

struct ModelInfo
{
  std::string provider;
  std::string model;
  bool supports_reasoning_effort;
  bool supports_image_input = false;
};

enum class Role { System, Developer, User, Assistant };
enum class ReasoningEffort { High, Max };

struct Image
{
  std::string mime_type;
  std::string base64;

  std::string DataUrl() const { return "data:" + mime_type + ";base64," + base64; }
};

struct Message
{
  Role role;
  std::string content;
  std::vector<Image> images{};
};

struct AssistantPrefix
{
  std::string content;
  std::string reasoning;
};

struct ChatRequest
{
  std::vector<Message> messages;
  std::optional<ReasoningEffort> reasoning_effort;
  std::optional<AssistantPrefix> prefix;
};

enum class FinishReason { Stop, Length, Refusal, Other };

struct TokenUsage
{
  std::optional<std::uint64_t> input_tokens;
  std::optional<std::uint64_t> output_tokens;
  std::optional<std::uint64_t> total_tokens;
  bool input_complete = true;
  bool output_complete = true;

  // Each event reports cumulative counts for the dimensions it supplies.
  void Merge(const TokenUsage &snapshot)
  {
    if (snapshot.input_tokens)
    {
      input_tokens = snapshot.input_tokens;
      input_complete = snapshot.input_complete;
    }
    if (snapshot.output_tokens)
    {
      output_tokens = snapshot.output_tokens;
      output_complete = snapshot.output_complete;
    }
    if (snapshot.total_tokens) total_tokens = snapshot.total_tokens;
  }

  std::uint64_t ConfirmedTokens() const
  { return total_tokens.value_or(input_tokens.value_or(0) + output_tokens.value_or(0)); }
  bool Missing() const
  { return !total_tokens && (!input_tokens || !output_tokens || !input_complete || !output_complete); }
};

struct ChatResponse
{
  std::string reply;
  FinishReason finish_reason = FinishReason::Other;
  std::string reasoning; // 上游明确提供的思考文字或摘要，与正文分开。
  TokenUsage usage{};
};

// 在调用线程内依次交付新增文字；返回 false 请求取消。
// 文字引用仅在回调期间有效。
using TextSink = std::function<bool(const std::string &)>;

enum class ErrorCode
{
  InvalidRequest, UnsupportedFeature, UnsupportedReasoningPrefix, ContextLengthExceeded, Authentication, RateLimited,
  Timeout, ConnectTimeout, StreamIdleTimeout, Cancelled, Transport, Upstream,
  InvalidResponse, ResourceLimit, Internal
};

struct Error
{
  ErrorCode code;
  std::string message; // 脱敏说明，不直接暴露密钥或上游原始错误体。
  std::optional<int> http_status;
  std::string request_id;
  std::optional<FinishReason> finish_reason = std::nullopt;
  TokenUsage usage{};
  bool upstream_called = false;
  notify::SourceLocation location{};
};

template <typename T>
using Result = std::variant<T, Error>;

// 调用方可独立取消任务或断开输出。网络等待期间也检查两个标记，不依赖输出回调。
class CancelToken
{
  using Flag = std::shared_ptr<const std::atomic<bool>>;

public:
  CancelToken(std::nullptr_t = nullptr) noexcept {}
  CancelToken(const std::shared_ptr<std::atomic<bool>> &task) noexcept : task_(task) {}
  CancelToken(Flag task, Flag client = {}) noexcept : task_(std::move(task)), client_(std::move(client)) {}

  bool Requested() const noexcept
  {
    return (task_ && task_->load()) || (client_ && client_->load());
  }

private:
  Flag task_, client_;
};
} // namespace ai
