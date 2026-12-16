#include "Completion.hpp"
#include "common/AssistantText.hpp"

#include <string_view>

namespace generation::detail
{
namespace
{
const char *FinishName(ai::FinishReason reason)
{
  switch (reason)
  {
    case ai::FinishReason::Stop: return "stop";
    case ai::FinishReason::Length: return "length";
    case ai::FinishReason::Refusal: return "refusal";
    case ai::FinishReason::Other: return "other";
  }
  return "other";
}

const char *ModelErrorSummary(ai::ErrorCode code) noexcept
{
  switch (code)
  {
    case ai::ErrorCode::Timeout: return "Upstream model request timed out";
    case ai::ErrorCode::ConnectTimeout: return "Upstream model connection timed out";
    case ai::ErrorCode::StreamIdleTimeout: return "Upstream model stream idle timed out";
    case ai::ErrorCode::Authentication: return "Upstream model authentication failed";
    case ai::ErrorCode::RateLimited: return "Upstream model rate limited";
    case ai::ErrorCode::Transport: return "Upstream model transport failed";
    case ai::ErrorCode::Upstream: return "Upstream model returned an error";
    case ai::ErrorCode::InvalidResponse: return "Upstream model returned an invalid response";
    case ai::ErrorCode::ResourceLimit: return "Upstream model resource limit exceeded";
    case ai::ErrorCode::InvalidRequest: return "Upstream model request was invalid";
    case ai::ErrorCode::UnsupportedFeature: return "Upstream model feature is unsupported";
    case ai::ErrorCode::Internal: return "Internal error during upstream model call";
    case ai::ErrorCode::Cancelled:
    case ai::ErrorCode::ContextLengthExceeded:
    case ai::ErrorCode::UnsupportedReasoningPrefix:
      return nullptr;
  }
  return "Upstream model call failed";
}
} // namespace

void ApplyModelReply(history::Completion &completion, const ai::ChatResponse &reply,
                     bool stream, const std::atomic<bool> &client_cancel, const std::atomic<bool> &model_cancel)
{
  if (!stream)
  {
    completion.content += reply.reply;
    completion.reasoning += reply.reasoning;
  }
  completion.finish_reason = FinishName(reply.finish_reason);
  completion.state = (client_cancel.load() || model_cancel.load()) ? history::MessageState::Interrupted
                                                                  : history::MessageState::Completed;
  constexpr std::string_view refusal = "模型拒绝回答此问题。";
  if (!chat::HasMeaningfulText(completion.content) && reply.finish_reason == ai::FinishReason::Refusal &&
      completion.content.size() + completion.reasoning.size() <= chat::kMaxAssistantTextBytes - refusal.size())
    completion.content += refusal;
  if (completion.state == history::MessageState::Completed && !chat::HasMeaningfulText(completion.content) &&
      reply.finish_reason == ai::FinishReason::Length)
  {
    completion.state = history::MessageState::Failed;
    completion.error = "模型达到生成长度上限，未生成正文。";
  }
}

Failure ApplyModelError(history::Completion &completion, const history::Message &assistant,
                        const ai::Error &error, bool has_prefix, bool save_failed)
{
  if (error.finish_reason) completion.finish_reason = FinishName(*error.finish_reason);
  else if (has_prefix && completion.content == assistant.content && completion.reasoning == assistant.reasoning)
    completion.finish_reason = assistant.finish_reason;

  Failure result;
  switch (error.code)
  {
    case ai::ErrorCode::Timeout:
      result.kind = Failure::Kind::Timeout;
      result.reason = Failure::Reason::Timeout;
      break;
    case ai::ErrorCode::ConnectTimeout: result.reason = Failure::Reason::ConnectTimeout; break;
    case ai::ErrorCode::StreamIdleTimeout: result.reason = Failure::Reason::IdleTimeout; break;
    case ai::ErrorCode::ContextLengthExceeded: result.reason = Failure::Reason::ContextLength; break;
    case ai::ErrorCode::UnsupportedReasoningPrefix:
      result.reason = Failure::Reason::UnsupportedPrefix;
      completion.reasoning_prefix_unsupported = true;
      completion.finish_reason = assistant.finish_reason;
      break;
    default: break;
  }
  if (save_failed) result.kind = Failure::Kind::Persistence;
  completion.error = save_failed ? "保存回复失败，请刷新历史确认。" : error.message;
  if (completion.reasoning_prefix_unsupported && !assistant.error.empty())
    completion.error = assistant.error + " " + completion.error;
  completion.state = error.code == ai::ErrorCode::Cancelled ? history::MessageState::Interrupted
                                                            : history::MessageState::Failed;
  return result;
}

const char *InterruptionMessage(bool manual_stop, bool client_disconnected)
{
  if (manual_stop) return "生成已停止。";
  if (client_disconnected) return "客户端连接已断开，生成已中断。";
  return "生成已中断。";
}

void ApplyInterruption(history::Completion &completion, Failure &error,
                       bool manual_stop, bool client_disconnected, bool save_failed)
{
  if (manual_stop || (completion.state == history::MessageState::Interrupted && !save_failed))
  {
    completion.state = history::MessageState::Interrupted;
    completion.error = InterruptionMessage(manual_stop, client_disconnected);
    // 错误码跟随最终状态，停止前收到的上游错误不再对外报告。
    if (!completion.reasoning_prefix_unsupported) error.reason = Failure::Reason::Failed;
  }
}

std::optional<notify::Event> ModelErrorEvent(const history::GenerationModel &model, const ai::Error &error,
                                           notify::SourceLocation fallback_location) noexcept
{
  const auto *summary = ModelErrorSummary(error.code);
  if (!summary) return std::nullopt;
  const bool is_timeout = error.code == ai::ErrorCode::Timeout ||
                          error.code == ai::ErrorCode::ConnectTimeout ||
                          error.code == ai::ErrorCode::StreamIdleTimeout;
  notify::Event event;
  event.severity = notify::Severity::Warning;
  event.event_code = is_timeout ? "upstream_model_timeout" : "upstream_model_failed";
  event.component = "ai";
  event.location = error.location.Empty() ? fallback_location : error.location;
  event.summary = summary;
  event.provider = model.provider;
  event.model = model.model;
  event.upstream_status = error.http_status.value_or(0);
  return event;
}

notify::Event HistoryErrorEvent(const history::GenerationModel &model, const char *event_code,
                                const char *summary, const history::Error *error,
                                notify::SourceLocation fallback_location) noexcept
{
  notify::Event event;
  event.severity = notify::Severity::Critical;
  event.event_code = event_code;
  event.component = "chat";
  event.location = error && !error->location.Empty() ? error->location : fallback_location;
  event.summary = summary;
  event.provider = model.provider;
  event.model = model.model;
  if (error)
  {
    event.db_code = error->db_code;
    event.sql_state = error->sql_state;
  }
  return event;
}

notify::Event CompletionSaveErrorEvent(const history::GenerationModel &model, const history::Error &completion_error,
                                       const std::optional<history::Error> &progress_error,
                                       notify::SourceLocation progress_location,
                                       notify::SourceLocation completion_location) noexcept
{
  const auto *chosen = &completion_error;
  if (completion_error.location.Empty() && progress_error && !progress_error->location.Empty())
    chosen = &*progress_error;
  const auto fallback = progress_error && !progress_location.Empty() ? progress_location : completion_location;
  return HistoryErrorEvent(model, "reply_save_failed",
                           progress_error ? "Failed to save chat reply progress and completion"
                                          : "Failed to save final chat reply",
                           chosen, fallback);
}
} // namespace generation::detail
