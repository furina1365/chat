#pragma once

#include "Support.hpp"

namespace history::detail
{
inline bool HasGenerationLease(const ConversationState &owner, MessageId message, TimePoint now)
{
  return owner.conversation.active_message_id == message && owner.generation_deadline > now;
}

inline bool IsRestorableGeneration(const ConversationState &owner, const Message &current,
                                   const GenerationRef &generation, std::uint64_t sequence)
{
  return owner.conversation.active_message_id == generation.message_id &&
         current.generation_id == generation.generation_id &&
         current.state == MessageState::Generating && current.sequence == sequence;
}

inline void ValidateContinuation(const ConversationState &owner, const Message &answer, MessageId message,
                                 const std::string &revision,
                                 const std::function<bool(const Message &)> &supports_prefix)
{
  if (owner.conversation.active_message_id || owner.conversation.current_message_id != message ||
      answer.generation_id != revision)
    throw Error{ErrorCode::ReplyChanged, "当前回复已变化，请刷新历史后继续生成。"};
  if (!answer.CanContinue() || !answer.parent_id || !supports_prefix(answer))
    throw Error{ErrorCode::CannotContinue, "此回复无法继续生成。"};
}

// A successful replay is a no-op. A new write must extend both saved prefixes.
inline bool ShouldApplyProgress(const ConversationState &owner, const Message &current,
                               const GenerationRef &generation, const Progress &progress,
                               const Completion *completion, TimePoint now)
{
  if (current.generation_id != generation.generation_id)
    throw Error{ErrorCode::Conflict, "回复已继续生成，请停止旧的生成任务。"};
  if (current.role != Role::Assistant)
    throw Error{ErrorCode::InvalidRequest, "只能保存助手回复。"};
  if (current.state == MessageState::Generating && !HasGenerationLease(owner, generation.message_id, now))
    throw Error{ErrorCode::Conflict, "生成已过期，请刷新后重试。"};
  if (current.state != MessageState::Generating || current.sequence >= progress.sequence)
  {
    if (!completion && current.state != MessageState::Generating)
      throw Error{ErrorCode::Conflict, "回复已结束，请停止旧的生成任务。"};
    if (completion && current.state != completion->state)
      throw Error{ErrorCode::Conflict, "回复已结束，不能覆盖。"};
    if (completion && (current.content != progress.content || current.reasoning != progress.reasoning ||
        current.finish_reason != completion->finish_reason || current.error != completion->error ||
        current.reasoning_prefix_unsupported != completion->reasoning_prefix_unsupported))
      throw Error{ErrorCode::Conflict, "回复已保存，请刷新确认。"};
    return false;
  }
  if (progress.content.compare(0, current.content.size(), current.content) != 0 ||
      progress.reasoning.compare(0, current.reasoning.size(), current.reasoning) != 0)
    throw Error{ErrorCode::Conflict, "已保存的回复不能覆盖。"};
  return true;
}

inline void RestoreReplaySnapshot(Message &answer, const std::string &request_id, const Row &request)
{
  if (answer.generation_id.empty() || answer.generation_id == request_id)
    return;
  // Reconstruct the earlier result from append-only text and saved byte offsets.
  if (request[3])
  {
    answer.content.erase(db::Number(request, 3));
    answer.reasoning.erase(db::Number(request, 4));
    answer.finish_reason = db::Text(request, 5);
    answer.state = MessageState::Completed;
  }
  else
    answer.state = MessageState::Interrupted;
}
} // namespace history::detail
