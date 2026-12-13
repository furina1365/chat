#pragma once

#include "history/History.hpp"
#include "common/AssistantText.hpp"
#include "db/src/Support.hpp"

namespace history::detail
{
using Row = std::vector<std::optional<std::string>>;

inline TimePoint Time(std::uint64_t value) { return TimePoint(std::chrono::milliseconds(value)); }
inline std::optional<std::uint64_t> OptionalId(const Row &row, std::size_t i)
{ return row.at(i) ? std::optional<std::uint64_t>(db::Number(row, i)) : std::nullopt; }
inline db::SqlValue Id(std::optional<std::uint64_t> id)
{ return id ? db::SqlValue(*id) : db::SqlValue(nullptr); }
inline std::uint64_t Millis(TimePoint time)
{ return std::chrono::duration_cast<std::chrono::milliseconds>(time.time_since_epoch()).count(); }

struct ConversationState
{
  Conversation conversation;
  std::optional<TimePoint> generation_deadline;
};

inline const std::string conversation_columns =
    "id,user_id,title,current_message_id,created_at,updated_at,generation_deadline,active_message_id";

inline ConversationState ReadConversationState(const Row &row)
{
  ConversationState state;
  state.conversation = {db::Number(row, 0), db::Number(row, 1), db::Text(row, 2), OptionalId(row, 3),
                        Time(db::Number(row, 4)), Time(db::Number(row, 5)), OptionalId(row, 7)};
  if (row.at(6)) state.generation_deadline = Time(db::Number(row, 6));
  return state;
}

inline Message ReadMessage(const Row &row)
{
  auto state = db::Text(row, 4);
  return {db::Number(row, 0), db::Number(row, 1), OptionalId(row, 2),
          db::Text(row, 3) == "user" ? Role::User : Role::Assistant,
          state == "completed" ? MessageState::Completed : state == "interrupted" ? MessageState::Interrupted : state == "failed" ? MessageState::Failed : MessageState::Generating,
          db::Text(row, 5), db::Text(row, 6), db::Text(row, 7), db::Text(row, 8), Time(db::Number(row, 9)), Time(db::Number(row, 10)), {},
          row[11].value_or(""), {row[12].value_or(""), row[13].value_or(""), row[14].value_or("")},
          db::Number(row, 15) != 0, db::Number(row, 16)};
}
inline const char *FinishedState(MessageState state)
{ return state == MessageState::Completed ? "completed" : state == MessageState::Interrupted ? "interrupted" : "failed"; }
template<class T, class F> Result<T> Guard(F action)
{
  try { return action(); }
  catch (const Error &error) { return error; }
  catch (const db::Error &error)
  {
    auto code = error.code == db::ErrorCode::Conflict ? ErrorCode::Conflict :
                error.code == db::ErrorCode::OutcomeUnknown ? ErrorCode::OutcomeUnknown :
                error.code == db::ErrorCode::Timeout ? ErrorCode::Timeout : ErrorCode::Unavailable;
    Error translated{
        code,
        code == ErrorCode::OutcomeUnknown ? "保存结果尚未确认，请刷新历史确认。" : "历史服务暂不可用，请稍后重试。"};
    if (code != ErrorCode::Conflict)
    {
      translated.location = error.location;
      translated.origin = error.origin;
      translated.db_code = db::FormatDbCode(error);
      translated.sql_state = error.sql_state;
    }
    return translated;
  }
  catch (...) { return Error{ErrorCode::Internal, "处理聊天历史失败。", CHAT_NOTIFY_LOC, notify::ErrorOrigin::Internal}; }
}
inline void ValidatePageLimit(std::size_t value, std::size_t maximum)
{ if (!value || value > maximum) throw Error{ErrorCode::InvalidRequest, "分页数量超出范围。"}; }
inline void ValidateRequestId(const std::string &request_id)
{
  if (!IsRequestId(request_id))
    throw Error{ErrorCode::InvalidRequest, "请求标识无效。"};
}
inline void CheckAdmission(const AllowNewTurn &allow_new, const GenerationModel &model, const std::string &digest,
                    bool already_admitted)
{
  if (allow_new && !allow_new(model, digest, already_admitted))
    throw Error{ErrorCode::AdmissionRejected, "生成请求未获准入。"};
}
inline void ValidateTitle(const std::string &title)
{ if (title.empty() || title.size() > 256) throw Error{ErrorCode::InvalidRequest, "对话标题须为 1–256 字节。"}; }
inline void ValidateNewMessage(const std::string &content, bool has_attachments = false)
{
  if (content.size() > 80000 || (!has_attachments && content.find_first_not_of(" \r\n\t") == content.npos))
    throw Error{ErrorCode::InvalidRequest, "消息内容为空或过长。"};
}
inline void ValidateProgress(const Progress &progress)
{
  if (progress.content.size() + progress.reasoning.size() > chat::kMaxAssistantTextBytes)
    throw Error{ErrorCode::InvalidRequest, "回复内容过大。"};
}
} // namespace history::detail
