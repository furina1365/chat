#pragma once

#include "attachments/Types.hpp"
#include "notify/Types.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace history
{
  using UserId = std::uint64_t;
  using ConversationId = std::uint64_t;
  using MessageId = std::uint64_t;
  using TimePoint = std::chrono::system_clock::time_point;

  inline bool IsRequestId(std::string_view id)
  {
    return !id.empty() && id.size() <= 80 && id.find_first_not_of(
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == id.npos;
  }

  struct GenerationRef
  {
    UserId user_id;
    ConversationId conversation_id;
    MessageId message_id;
    std::string generation_id;
  };

  enum class ErrorCode
  {
    InvalidRequest,
    NotFound,
    Conflict,
    ReplyChanged,
    CannotContinue,
    AdmissionRejected,
    Unavailable,
    Timeout,
    OutcomeUnknown,
    Internal
  };

  struct Error
  {
    ErrorCode code;
    std::string message;
    notify::SourceLocation location{};
    notify::ErrorOrigin origin = notify::ErrorOrigin::None;
    std::string db_code{};
    std::string sql_state{};
  };

  template <typename T>
  using Result = std::variant<T, Error>;
  using Status = Result<std::monostate>;

  enum class Role
  {
    User,
    Assistant
  };
  enum class MessageState
  {
    Generating,
    Completed,
    Interrupted,
    Failed
  };

  struct Conversation
  {
    ConversationId id = 0;
    UserId user_id = 0;
    std::string title;
    std::optional<MessageId> current_message_id;
    TimePoint created_at{};
    TimePoint updated_at{};
    std::optional<MessageId> active_message_id = std::nullopt;
  };

  struct ReplyVersions
  {
    std::uint64_t index = 1;
    std::uint64_t total = 1;
    std::optional<MessageId> previous_id;
    std::optional<MessageId> next_id;
  };

  struct GenerationModel
  {
    std::string provider;
    std::string model;
    std::string reasoning_effort;
  };

  enum class ReasoningMode { Full, Lazy };

  struct Message
  {
    MessageId id = 0;
    ConversationId conversation_id = 0;
    std::optional<MessageId> parent_id;
    Role role = Role::User;
    MessageState state = MessageState::Completed;
    std::string content;
    std::string reasoning;
    std::string finish_reason;
    std::string error;
    TimePoint created_at{};
    TimePoint updated_at{};
    std::optional<ReplyVersions> versions = std::nullopt;
    std::string generation_id;
    GenerationModel generation_model;
    bool reasoning_prefix_unsupported = false;
    std::uint64_t sequence = 0;
    std::vector<attachments::Attached> attachments{};

    // 非零表示已定稿的思考内容未随本次快照返回。
    std::size_t deferred_reasoning_bytes = 0;

    bool CanContinue() const;
  };

  struct ModelMessage
  {
    MessageId id;
    Role role;
    std::string content;
    bool has_attachments;
  };

  struct ConversationView
  {
    Conversation conversation;
    std::vector<Message> messages;
    std::size_t retained = 0;
    std::string sync_token{};
  };

  struct ConversationCursor
  {
    TimePoint updated_at{};
    ConversationId id = 0;
  };

  struct ConversationPage
  {
    std::vector<Conversation> items;
    std::optional<ConversationCursor> next;
  };

  struct MessagePage
  {
    std::vector<Message> items;
    std::optional<MessageId> next_before;
  };

  struct ContinuationBase
  {
    std::string revision;
    std::uint64_t conversation_updated_at;
    std::int64_t queued_at;
    bool already_admitted;
  };

  struct NewTurnBase
  {
    std::optional<MessageId> current_message_id;
    std::uint64_t conversation_updated_at;
    std::int64_t queued_at;
    bool created_question;
  };

  struct Turn
  {
    Message user_message;
    Message assistant_message;
    bool created = false; // 相同 request_id 重试时为 false，不能重复启动模型调用。
    std::optional<ContinuationBase> continuation = std::nullopt;
    std::optional<NewTurnBase> new_turn = std::nullopt;
  };

  struct Progress
  {
    std::uint64_t sequence = 0;
    std::string content; // 累计快照。
    std::string reasoning;
  };

  struct Completion
  {
    std::uint64_t sequence = 0;
    MessageState state = MessageState::Completed;
    std::string content;
    std::string reasoning;
    std::string finish_reason;
    std::string error;
    bool reasoning_prefix_unsupported = false;
  };
} // namespace history
