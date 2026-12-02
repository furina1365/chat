#include "ModelResponseState.hpp"

#include <stdexcept>
#include <utility>

namespace ai
{
  Error Failure(ErrorCode code, std::string text, notify::SourceLocation location)
  {
    Error error{code, std::move(text), {}, {}};
    error.location = location;
    return error;
  }
  const char *RoleName(Role role)
  {
    switch (role)
    {
    case Role::System:
      return "system";
    case Role::Developer:
      return "developer";
    case Role::User:
      return "user";
    case Role::Assistant:
      return "assistant";
    }
    throw std::invalid_argument("无效的消息角色");
  }
  FinishReason Reason(const std::string &value)
  {
    if (value == "stop" || value == "end_turn" || value == "stop_sequence" || value == "completed")
      return FinishReason::Stop;
    if (value == "length" || value == "max_tokens" || value == "max_output_tokens")
      return FinishReason::Length;
    if (value == "refusal" || value == "content_filter")
      return FinishReason::Refusal;
    return FinishReason::Other;
  }

  bool ModelResponseState::Append(const std::string &text, bool reasoning)
  {
    if (text.size() > remaining_text_bytes)
    {
      failure = Failure(ErrorCode::ResourceLimit, "模型回复正文与思考合计超过大小限制。", CHAT_NOTIFY_LOC);
      return false;
    }
    (reasoning ? response.reasoning : response.reply) += text;
    remaining_text_bytes -= text.size();
    const auto *callback = reasoning ? reasoning_sink : sink;
    if (!text.empty() && callback && !(*callback)(text))
    {
      failure = Failure(ErrorCode::Cancelled, "生成已停止。", CHAT_NOTIFY_LOC);
      return false;
    }
    return true;
  }

} // namespace ai
