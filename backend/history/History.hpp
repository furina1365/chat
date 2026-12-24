#pragma once

#include "Types.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace db
{
  class MySql;
}

namespace history
{
  struct ProgressDelta
  {
    std::uint64_t sequence;
    std::size_t content_offset;
    std::size_t reasoning_offset;
    std::string content;
    std::string reasoning;
  };

  using AllowNewTurn = std::function<bool(const GenerationModel &, const std::string &request_digest,
                                          bool already_admitted)>;
  // 所有读写都校验用户归属；不存在和不属于该用户的记录统一返回 NotFound。
  // MySQL 须比本对象活得更久；同步接口可并发调用，在业务 worker 执行。
  // 不跨模型生成持有数据库事务。
  class History
  {
  public:
    explicit History(db::MySql &mysql,
                     std::chrono::milliseconds lease = std::chrono::milliseconds(300000));
    ~History();
    History(const History &) = delete;
    History &operator=(const History &) = delete;
    std::chrono::milliseconds lease() const;

    Result<Conversation> Create(UserId user_id, const std::string &title);
    Result<Conversation> Get(UserId user_id, ConversationId conversation_id);
    // 同步时保留上次快照的前 retained 条消息，messages 包含其后的完整后缀。
    Result<ConversationView> GetView(UserId user_id, ConversationId conversation_id,
                                     std::string_view sync_token = {},
                                     ReasoningMode mode = ReasoningMode::Full);
    Result<std::string> Reasoning(UserId user_id, ConversationId conversation_id, MessageId assistant_message_id);
    // 切换到指定回复，恢复该分支已有的最新续聊；生成期间返回 Conflict。
    Result<ConversationView> SelectReply(UserId user_id, ConversationId conversation_id,
                                          MessageId assistant_message_id,
                                          ReasoningMode mode = ReasoningMode::Full);
    Result<ConversationPage> List(UserId user_id, std::size_t limit = 50,
                                  const std::optional<ConversationCursor> &before = std::nullopt,
                                  const std::string &title_query = {});
    Status Rename(UserId user_id, ConversationId conversation_id, const std::string &title);
    Status Remove(UserId user_id, ConversationId conversation_id);
    // 分页接口的 limit 必须为正，并受服务端上限约束。
    Result<MessagePage> ListMessages(UserId user_id, ConversationId conversation_id,
                                     std::size_t limit = 200,
                                     std::optional<MessageId> before = std::nullopt);
    // 沿 parent_id 读取指定消息的上下文链，按发送顺序返回完整历史。
    Result<std::vector<Message>> Context(UserId user_id, ConversationId conversation_id,
                                         MessageId last_message_id, std::size_t limit = 200);
    // 模型输入只需要正文和附件标记。续写前缀由当前 Turn 单独提供。
    Result<std::vector<ModelMessage>> ModelContext(UserId user_id, ConversationId conversation_id,
                                                   MessageId last_message_id);

    // 一个短事务保存用户消息和生成中的助手占位；request_id 用于幂等重试。
    // 同一 request_id 携带不同内容返回 Conflict。allow_new 仅在新请求将保存时执行。
    Result<Turn> BeginTurn(UserId user_id, ConversationId conversation_id,
                           const std::string &request_id, const std::string &content,
                           const GenerationModel &model, const AllowNewTurn &allow_new = {},
                           const std::vector<attachments::Selection> &files = {}, bool supports_images = false);
    // 为原问题创建新的助手回答，生成完成前保留原回答。
    Result<Turn> Regenerate(UserId user_id, ConversationId conversation_id,
                            MessageId user_message_id, const std::string &request_id,
                            const GenerationModel &model, const AllowNewTurn &allow_new = {}, bool supports_images = false);
    // Reopen the current reply at the revision observed by the caller.
    Result<Turn> Continue(UserId user_id, ConversationId conversation_id,
                          MessageId assistant_message_id, const std::string &revision,
                          const std::string &request_id,
                          const std::function<bool(const Message &)> &supports_prefix,
                          const AllowNewTurn &allow_new = {},
                          const std::function<bool()> &supports_images = {});
    Status RestoreUnadmittedTurn(const GenerationRef &generation, const Turn &turn);
    Status RestoreUnstartedContinuation(const GenerationRef &generation, const Turn &turn,
                                         std::uint64_t sequence, bool admitted = false);
    // sequence 防止乱序快照覆盖新内容，终态消息不能被旧进度重新置为生成中。
    // 对终态写入进度返回 Conflict，调用方应停止旧生成任务。
    Status SaveProgress(const GenerationRef &generation, const Progress &progress);
    // 仅接受紧接上次成功保存的非空增量。序号或任一字节偏移不符（包括重复提交）返回 Conflict。
    Status AppendProgress(const GenerationRef &generation, const ProgressDelta &delta);
    // 在生成活跃期间续期当前生成租约，不改动消息内容或 sequence。
    // 若消息已结束、租约已过期或已被其他生成接管，返回 Conflict。
    Status RenewLease(const GenerationRef &generation);
    // completion.state 只允许 Completed、Interrupted 或 Failed。
    Status Finish(const GenerationRef &generation, const Completion &completion);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
  };
} // namespace history
