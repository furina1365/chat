#include "history/History.hpp"
#include "GenerationState.hpp"
#include "attachments/Catalog.hpp"
#include "common/Crypto.hpp"
#include <algorithm>
#include <set>

namespace history
{
using namespace detail;
namespace
{
const std::string message_columns = "id,conversation_id,parent_id,role,state,content,reasoning,finish_reason,error,created_at,updated_at,generation_id,model_provider,model_name,reasoning_effort,reasoning_prefix_unsupported,sequence";

void PopulateAttachments(db::MySql::Connection &connection, std::vector<Message> &messages)
{
  std::vector<MessageId> questions;
  for (const auto &message : messages)
    if (message.role == Role::User) questions.push_back(message.id);
  auto files = attachments::ForMessages(connection, questions);
  for (auto &message : messages)
    if (auto found = files.find(message.id); found != files.end())
      message.attachments = std::move(found->second);
}

void ReadAttachments(db::MySql::Connection &connection, Message &question)
{
  auto files = attachments::ForMessages(connection, {question.id});
  if (auto found = files.find(question.id); found != files.end())
    question.attachments = std::move(found->second);
}

void RequireImageSupport(bool supported)
{
  if (!supported) throw Error{ErrorCode::InvalidRequest, "当前模型无法直接读取图片，请切换模型或提取文字后发送。"};
}

bool HasImages(const Message &question)
{
  return std::any_of(question.attachments.begin(), question.attachments.end(), [](const auto &item) {
    return item.mode == attachments::Mode::Image;
  });
}

void ValidateAttachments(db::MySql::Connection &connection, UserId user, ConversationId conversation,
                         std::vector<attachments::Selection> selections, bool supports_images)
{
  if (selections.size() > attachments::MaxPerMessage)
    throw Error{ErrorCode::InvalidRequest, "每条消息最多添加四个附件。"};
  std::sort(selections.begin(), selections.end(), [](const auto &a, const auto &b) { return a.id < b.id; });
  std::uint64_t previous = 0, text_bytes = 0, image_bytes = 0;
  for (const auto &selection : selections)
  {
    if (selection.id == previous)
      throw Error{ErrorCode::InvalidRequest, "同一附件只能添加一次。"};
    previous = selection.id;
    const auto stored = attachments::FindOwned(connection, user, selection.id, true);
    if (!stored || (stored->conversation && *stored->conversation != conversation))
      throw Error{ErrorCode::NotFound, "附件不存在、已过期或不在当前对话中。"};
    if (selection.mode == attachments::Mode::Image)
    {
      RequireImageSupport(supports_images);
      if (!attachments::IsImage(stored->item.mime_type))
        throw Error{ErrorCode::InvalidRequest, "仅 PNG 和 JPEG 支持图片发送。"};
      image_bytes += stored->item.size;
    }
    else
    {
      if (!stored->text_size)
        throw Error{ErrorCode::InvalidRequest, "附件还没有可发送的正文，请先提取文字。"};
      text_bytes += stored->text_size;
    }
  }
  if (text_bytes > attachments::MaxTurnTextBytes)
    throw Error{ErrorCode::InvalidRequest, "这条消息的附件正文合计超过 192 KiB，请分开询问。"};
  if (image_bytes > attachments::MaxTurnImageBytes)
    throw Error{ErrorCode::InvalidRequest, "这条消息的图片合计超过 12 MiB，请分开发送。"};
}

std::string MessageDigest(const std::string &content, const std::vector<attachments::Selection> &selections)
{
  if (selections.empty()) return crypto::Hash("message:" + content);
  auto fingerprint = "attachment_message:" + std::to_string(content.size()) + ":" + content;
  for (const auto &selection : selections)
    fingerprint += ":" + std::to_string(selection.id) + ":" + attachments::ModeName(selection.mode);
  return crypto::Hash(fingerprint);
}
}
bool Message::CanContinue() const
{
  return role == Role::Assistant && !generation_id.empty() && (chat::HasMeaningfulText(content) || chat::HasMeaningfulText(reasoning)) &&
      !reasoning_prefix_unsupported &&
      content.size() + reasoning.size() < chat::kMaxAssistantTextBytes &&
      (state == MessageState::Interrupted || state == MessageState::Failed ||
       (state == MessageState::Completed && finish_reason == "length"));
}
struct History::Impl
{
  // 保留原请求标识和内容摘要。此状态只用于额度拒绝并撤回的续写，回放结束原因另有固定取值。
  static constexpr const char *quota_retry = "quota_retry";
  db::MySql &mysql;
  std::int64_t lease_ms;
  ConversationState Owner(db::MySql::Connection &connection, UserId user, ConversationId conversation,
                          bool lock = false)
  {
    auto rows = db::Take(connection.Query("SELECT " + conversation_columns + " FROM conversations WHERE id=? AND user_id=?" + (lock ? " FOR UPDATE" : ""), {conversation, user}));
    if (rows.values.empty()) throw Error{ErrorCode::NotFound, "对话不存在。"};
    return ReadConversationState(rows.values.front());
  }
  Message Read(db::MySql::Connection &connection, ConversationId conversation, MessageId id)
  {
    auto rows = db::Take(connection.Query("SELECT " + message_columns + " FROM messages WHERE id=? AND conversation_id=?", {id, conversation}));
    if (rows.values.empty()) throw Error{ErrorCode::NotFound, "消息不存在。"};
    return ReadMessage(rows.values.front());
  }
  std::vector<Message> Context(db::MySql::Connection &connection, ConversationId conversation, MessageId last, std::size_t limit)
  {
    std::vector<Message> messages;
    std::set<MessageId> seen;
    for (std::optional<MessageId> id = last; id;)
    {
      if (messages.size() >= limit || !seen.insert(*id).second)
        throw Error{ErrorCode::InvalidRequest, "对话过长，请新建对话继续。"};
      auto message = Read(connection, conversation, *id);
      id = message.parent_id;
      messages.push_back(std::move(message));
    }
    std::reverse(messages.begin(), messages.end());
    PopulateAttachments(connection, messages);
    return messages;
  }
  ConversationView View(db::MySql::Connection &connection, Conversation conversation)
  {
    ConversationView view{std::move(conversation), {}};
    if (!view.conversation.current_message_id) return view;
    view.messages = Context(connection, view.conversation.id, *view.conversation.current_message_id, 500);
    std::string placeholders;
    db::SqlParams params{view.conversation.id};
    for (const auto &message : view.messages)
      if (message.role == Role::Assistant && message.state != MessageState::Generating)
      {
        placeholders += placeholders.empty() ? "?" : ",?";
        params.emplace_back(message.id);
      }
    if (placeholders.empty()) return view;
    auto versions = db::Take(connection.Query(
        "SELECT selected.id,COUNT(sibling.id),SUM(sibling.id<=selected.id),"
        "MAX(CASE WHEN sibling.id<selected.id THEN sibling.id END),"
        "MIN(CASE WHEN sibling.id>selected.id THEN sibling.id END) "
        "FROM messages selected JOIN messages sibling ON sibling.conversation_id=selected.conversation_id "
        "AND sibling.parent_id=selected.parent_id AND sibling.role='assistant' AND sibling.state<>'generating' "
        "WHERE selected.conversation_id=? AND selected.id IN (" + placeholders + ") GROUP BY selected.id", params));
    for (const auto &version : versions.values)
      for (auto &message : view.messages)
        if (message.id == db::Number(version, 0))
        {
          message.versions = ReplyVersions{db::Number(version, 2), db::Number(version, 1), OptionalId(version, 3), OptionalId(version, 4)};
          break;
        }
    return view;
  }
  void Expire(db::MySql::Connection &connection, ConversationState &owner)
  {
    auto &active = owner.conversation.active_message_id;
    if (active && !HasGenerationLease(owner, *active, Time(db::NowMs())))
    {
      db::Take(connection.Execute("UPDATE messages SET state='interrupted',error='生成连接已中断，请重试。',updated_at=? WHERE id=? AND state='generating'", {db::NowMs(), *active}));
      db::Take(connection.Execute("UPDATE conversations SET active_message_id=NULL,generation_deadline=NULL WHERE id=?", {owner.conversation.id}));
      active.reset();
      owner.generation_deadline.reset();
    }
  }
  std::optional<Turn> Replay(db::MySql::Connection &connection, ConversationId conversation,
                             const std::string &request_id, const std::string &hash, bool &already_admitted)
  {
    auto previous = db::Take(connection.Query(
        "SELECT request_hash,user_message_id,assistant_message_id,replay_content_bytes,"
        "replay_reasoning_bytes,replay_finish_reason FROM turn_requests WHERE conversation_id=? AND request_id=?",
        {conversation, request_id}));
    if (previous.values.empty()) return std::nullopt;
    const auto &request = previous.values.front();
    if (db::Text(request, 0) != hash)
      throw Error{ErrorCode::Conflict, "同一请求标识不能用于不同的消息。"};
    if (request[5] && db::Text(request, 5) == quota_retry)
    {
      already_admitted = true;
      return std::nullopt;
    }
    auto answer = Read(connection, conversation, db::Number(request, 2));
    RestoreReplaySnapshot(answer, request_id, request);
    auto question = Read(connection, conversation, db::Number(request, 1));
    ReadAttachments(connection, question);
    return Turn{std::move(question), std::move(answer), false};
  }
  void Remember(db::MySql::Connection &connection, ConversationId conversation,
                const std::string &request_id, const std::string &hash, MessageId question, MessageId answer)
  {
    db::Take(connection.Execute(
        "INSERT INTO turn_requests(conversation_id,request_id,request_hash,user_message_id,assistant_message_id) VALUES(?,?,?,?,?)",
        {conversation, request_id, hash, question, answer}));
  }
  Turn Start(UserId user, ConversationId conversation, const std::string &request_id,
             const std::string &content, std::optional<MessageId> regenerate, const GenerationModel &model,
             const AllowNewTurn &allow_new, const std::vector<attachments::Selection> &files, bool supports_images)
  {
    ValidateRequestId(request_id);
    if (!regenerate)
      ValidateNewMessage(content, !files.empty());
    auto hash = regenerate ? crypto::Hash("regenerate:" + std::to_string(*regenerate)) : MessageDigest(content, files);
    auto connection = db::Take(mysql.Acquire());
    db::Take(connection.Begin());
    auto owner = Owner(connection, user, conversation, true);
    Expire(connection, owner);
    bool already_admitted = false;
    if (auto previous = Replay(connection, conversation, request_id, hash, already_admitted))
    {
      db::Take(connection.Commit());
      return std::move(*previous);
    }
    // 重放查询期间租约也可能到期。替换活动消息前先持久化旧回复的中断状态。
    Expire(connection, owner);
    if (owner.conversation.active_message_id)
      throw Error{ErrorCode::Conflict, "当前对话正在生成回复，请稍后重试。"};
    const auto previous_current = owner.conversation.current_message_id;
    Message question;
    if (regenerate)
    {
      question = Read(connection, conversation, *regenerate);
      if (question.role != Role::User) throw Error{ErrorCode::InvalidRequest, "只能为用户问题重新生成回复。"};
      ReadAttachments(connection, question);
      if (HasImages(question)) RequireImageSupport(supports_images);
    }
    else if (previous_current && Read(connection, conversation, *previous_current).role != Role::Assistant)
      throw Error{ErrorCode::Conflict, "上一条消息还没有回复，请先重试。"};
    ValidateAttachments(connection, user, conversation, files, supports_images);
    CheckAdmission(allow_new, model, hash, already_admitted);
    auto now = db::NowMs();
    if (!regenerate)
    {
      auto inserted = db::Take(connection.Execute("INSERT INTO messages(conversation_id,parent_id,role,state,content,reasoning,created_at,updated_at) VALUES(?,?,'user','completed',?,'',?,?)", {conversation, Id(previous_current), content, now, now}));
      question = Read(connection, conversation, inserted.insert_id);
      if (!files.empty())
      {
        attachments::Bind(connection, conversation, question.id, files);
        ReadAttachments(connection, question);
      }
    }
    auto inserted = db::Take(connection.Execute(
        "INSERT INTO messages(conversation_id,parent_id,role,state,content,reasoning,created_at,updated_at,"
        "generation_id,model_provider,model_name,reasoning_effort) VALUES(?,?,'assistant','generating','','',?,?,?,?,?,?)",
        {conversation, question.id, now, now, request_id, model.provider, model.model, model.reasoning_effort}));
    auto answer = Read(connection, conversation, inserted.insert_id);
    Remember(connection, conversation, request_id, hash, question.id, answer.id);
    if (regenerate)
      db::Take(connection.Execute("UPDATE conversations SET active_message_id=?,generation_deadline=?,updated_at=? WHERE id=?", {answer.id, now + lease_ms, now, conversation}));
    else
      db::Take(connection.Execute("UPDATE conversations SET current_message_id=?,active_message_id=?,generation_deadline=?,updated_at=? WHERE id=?", {answer.id, answer.id, now + lease_ms, now, conversation}));
    db::Take(connection.Commit());
    return Turn{std::move(question), std::move(answer), true, std::nullopt,
                NewTurnBase{previous_current, Millis(owner.conversation.updated_at), now, !regenerate}};
  }
  Turn Continue(UserId user, ConversationId conversation, MessageId message, const std::string &revision,
                const std::string &request_id, const std::function<bool(const Message &)> &supports_prefix,
                const AllowNewTurn &allow_new, const std::function<bool()> &supports_images)
  {
    ValidateRequestId(request_id);
    ValidateRequestId(revision);
    const auto hash = crypto::Hash("continue:" + std::to_string(message) + ":" + revision);
    auto connection = db::Take(mysql.Acquire());
    db::Take(connection.Begin());
    auto owner = Owner(connection, user, conversation, true);
    Expire(connection, owner);
    bool already_admitted = false;
    if (auto previous = Replay(connection, conversation, request_id, hash, already_admitted))
    {
      db::Take(connection.Commit());
      return std::move(*previous);
    }
    auto answer = Read(connection, conversation, message);
    ValidateContinuation(owner, answer, message, revision, supports_prefix);
    auto question = Read(connection, conversation, *answer.parent_id);
    if (question.role != Role::User)
      throw Error{ErrorCode::InvalidRequest, "此回复缺少原问题。"};
    ReadAttachments(connection, question);
    if (HasImages(question)) RequireImageSupport(supports_images && supports_images());

    CheckAdmission(allow_new, answer.generation_model, hash, already_admitted);
    if (answer.state == MessageState::Completed)
      db::Take(connection.Execute(
          "UPDATE turn_requests SET replay_content_bytes=?,replay_reasoning_bytes=?,replay_finish_reason=? "
          "WHERE conversation_id=? AND request_id=?",
          {static_cast<std::uint64_t>(answer.content.size()), static_cast<std::uint64_t>(answer.reasoning.size()),
           answer.finish_reason, conversation, answer.generation_id}));
    auto now = db::NowMs();
    db::Take(connection.Execute(
        "UPDATE messages SET generation_id=?,state='generating',sequence=0,error='',updated_at=? WHERE id=?",
        {request_id, now, message}));
    db::Take(connection.Execute(
        "UPDATE conversations SET active_message_id=?,generation_deadline=?,updated_at=? WHERE id=?",
        {message, now + lease_ms, now, conversation}));
    if (already_admitted)
      db::Take(connection.Execute(
          "UPDATE turn_requests SET replay_finish_reason=NULL WHERE conversation_id=? AND request_id=?",
          {conversation, request_id}));
    else
      Remember(connection, conversation, request_id, hash, question.id, message);
    db::Take(connection.Commit());
    answer.generation_id = request_id;
    return Turn{std::move(question), std::move(answer), true, ContinuationBase{revision, Millis(owner.conversation.updated_at), now, already_admitted}};
  }
  void RestoreUnstartedContinuation(const GenerationRef &generation, const Turn &turn,
                                    std::uint64_t sequence, bool admitted)
  {
    const auto &[user, conversation, message, generation_id] = generation;
    const auto &original = turn.assistant_message;
    const auto &base = turn.continuation.value();
    auto connection = db::Take(mysql.Acquire());
    db::Take(connection.Begin());
    auto owner = Owner(connection, user, conversation, true);
    auto current = Read(connection, conversation, message);
    if (!IsRestorableGeneration(owner, current, generation, sequence))
      throw Error{ErrorCode::ReplyChanged, "当前回复已变化，请刷新历史后继续生成。"};

    const auto updated_at = std::chrono::duration_cast<std::chrono::milliseconds>(original.updated_at.time_since_epoch());
    db::Take(connection.Execute(
        "UPDATE messages SET generation_id=?,state=?,sequence=?,error=?,updated_at=? WHERE id=?",
        {base.revision, std::string(FinishedState(original.state)), original.sequence, original.error,
         updated_at.count(), message}));
    if (admitted || base.already_admitted)
      db::Take(connection.Execute(
          "UPDATE turn_requests SET replay_finish_reason=? WHERE conversation_id=? AND request_id=?",
          {std::string(quota_retry), conversation, generation_id}));
    else
      db::Take(connection.Execute(
          "DELETE FROM turn_requests WHERE conversation_id=? AND request_id=?", {conversation, generation_id}));
    if (original.state == MessageState::Completed)
      db::Take(connection.Execute(
          "UPDATE turn_requests SET replay_content_bytes=NULL,replay_reasoning_bytes=NULL,replay_finish_reason=NULL "
          "WHERE conversation_id=? AND request_id=?", {conversation, base.revision}));
    db::Take(connection.Execute(
        "UPDATE conversations SET active_message_id=NULL,generation_deadline=NULL,"
        "updated_at=CASE WHEN updated_at=? THEN ? ELSE updated_at END WHERE id=?",
        {base.queued_at, base.conversation_updated_at, conversation}));
    db::Take(connection.Commit());
  }
  void RestoreUnadmittedTurn(const GenerationRef &generation, const Turn &turn)
  {
    if (turn.continuation)
    {
      RestoreUnstartedContinuation(generation, turn, 0, false);
      return;
    }
    const auto &[user, conversation, message, generation_id] = generation;
    const auto &base = turn.new_turn.value();
    auto connection = db::Take(mysql.Acquire());
    db::Take(connection.Begin());
    auto owner = Owner(connection, user, conversation, true);
    auto current = Read(connection, conversation, message);
    if (!IsRestorableGeneration(owner, current, generation, 0))
      throw Error{ErrorCode::Conflict, "当前回复已变化，请刷新对话。"};

    db::Take(connection.Execute(
        "DELETE FROM turn_requests WHERE conversation_id=? AND request_id=?", {conversation, generation_id}));
    db::Take(connection.Execute("DELETE FROM messages WHERE conversation_id=? AND id=?", {conversation, message}));
    if (base.created_question)
    {
      if (!turn.user_message.attachments.empty())
        attachments::ReleaseDrafts(connection, turn.user_message.id);
      db::Take(connection.Execute("DELETE FROM messages WHERE conversation_id=? AND id=?", {conversation, turn.user_message.id}));
    }
    db::Take(connection.Execute(
        "UPDATE conversations SET current_message_id=?,active_message_id=NULL,generation_deadline=NULL,"
        "updated_at=CASE WHEN updated_at=? THEN ? ELSE updated_at END WHERE id=?",
        {Id(base.current_message_id), base.queued_at, base.conversation_updated_at, conversation}));
    db::Take(connection.Commit());
  }
  void Update(const GenerationRef &generation, const Progress &progress, const Completion *completion)
  {
    const auto &[user, conversation, message, generation_id] = generation;
    ValidateProgress(progress);
    auto connection = db::Take(mysql.Acquire());
    db::Take(connection.Begin());
    auto owner = Owner(connection, user, conversation, true);
    auto value = Read(connection, conversation, message);
    auto now = db::NowMs();
    if (!ShouldApplyProgress(owner, value, generation, progress, completion, Time(now)))
    {
      db::Take(connection.Commit());
      return;
    }
    if (completion)
    {
      db::Take(connection.Execute(
          "UPDATE messages SET content=?,reasoning=?,sequence=?,state=?,finish_reason=?,error=?,reasoning_prefix_unsupported=?,updated_at=? WHERE id=?",
          {progress.content, progress.reasoning, progress.sequence, std::string(FinishedState(completion->state)), completion->finish_reason,
           completion->error, std::uint64_t(completion->reasoning_prefix_unsupported), now, message}));
      if (completion->state == MessageState::Completed)
        db::Take(connection.Execute("UPDATE conversations SET current_message_id=?,active_message_id=NULL,generation_deadline=NULL,updated_at=? WHERE id=?", {message, now, conversation}));
      else
        db::Take(connection.Execute("UPDATE conversations SET active_message_id=NULL,generation_deadline=NULL,updated_at=? WHERE id=?", {now, conversation}));
    }
    else
    {
      db::Take(connection.Execute("UPDATE messages SET content=?,reasoning=?,sequence=?,finish_reason=?,updated_at=? WHERE id=? AND state='generating'",
          {progress.content, progress.reasoning, progress.sequence,
           value.content == progress.content && value.reasoning == progress.reasoning ? value.finish_reason : "", now, message}));
      db::Take(connection.Execute("UPDATE conversations SET generation_deadline=? WHERE id=?", {now + lease_ms, conversation}));
    }
    db::Take(connection.Commit());
  }
  void Renew(const GenerationRef &generation)
  {
    const auto &[user, conversation, message, generation_id] = generation;
    auto connection = db::Take(mysql.Acquire());
    db::Take(connection.Begin());
    auto owner = Owner(connection, user, conversation, true);
    auto value = Read(connection, conversation, message);
    if (value.role != Role::Assistant) throw Error{ErrorCode::InvalidRequest, "只能续租助手回复。"};
    if (value.state != MessageState::Generating || value.generation_id != generation_id)
      throw Error{ErrorCode::Conflict, "回复已结束，请停止旧的生成任务。"};
    auto now = db::NowMs();
    if (!HasGenerationLease(owner, message, Time(now)))
      throw Error{ErrorCode::Conflict, "生成已过期，请刷新后重试。"};
    db::Take(connection.Execute(
        "UPDATE conversations SET generation_deadline=? WHERE id=? AND active_message_id=?",
        {now + lease_ms, conversation, message}));
    db::Take(connection.Commit());
  }
};
History::History(db::MySql &mysql, std::chrono::milliseconds lease)
    : impl_(std::make_unique<Impl>(Impl{mysql, lease.count()}))
{
  if (lease.count() <= 0)
    throw std::invalid_argument("History generation lease must be positive");
}
History::~History() = default;
std::chrono::milliseconds History::lease() const { return std::chrono::milliseconds(impl_->lease_ms); }
Result<Conversation> History::Create(UserId user, const std::string &title)
{
  return Guard<Conversation>([&] {
    ValidateTitle(title);
    auto connection = db::Take(impl_->mysql.Acquire());
    auto now = db::NowMs();
    auto result = db::Take(connection.Execute("INSERT INTO conversations(user_id,title,created_at,updated_at) VALUES(?,?,?,?)", {user, title, now, now}));
    return Conversation{result.insert_id, user, title, std::nullopt, Time(now), Time(now)};
  });
}
Result<Conversation> History::Get(UserId user, ConversationId conversation)
{
  return Guard<Conversation>([&] {
    auto connection = db::Take(impl_->mysql.Acquire());
    db::Take(connection.Begin());
    auto owner = impl_->Owner(connection, user, conversation, true);
    impl_->Expire(connection, owner);
    db::Take(connection.Commit());
    return std::move(owner.conversation);
  });
}
Result<ConversationView> History::GetView(UserId user, ConversationId conversation)
{
  return Guard<ConversationView>([&] {
    auto connection = db::Take(impl_->mysql.Acquire());
    db::Take(connection.Begin());
    auto owner = impl_->Owner(connection, user, conversation, true);
    impl_->Expire(connection, owner);
    auto view = impl_->View(connection, std::move(owner.conversation));
    db::Take(connection.Commit());
    return view;
  });
}
Result<ConversationView> History::SelectReply(UserId user, ConversationId conversation, MessageId reply)
{
  return Guard<ConversationView>([&] {
    auto connection = db::Take(impl_->mysql.Acquire());
    db::Take(connection.Begin());
    auto owner = impl_->Owner(connection, user, conversation, true);
    impl_->Expire(connection, owner);
    if (owner.conversation.active_message_id) throw Error{ErrorCode::Conflict, "请等待当前回复生成结束后再切换版本。"};
    auto message = impl_->Read(connection, conversation, reply);
    if (message.role != Role::Assistant || message.state == MessageState::Generating)
      throw Error{ErrorCode::InvalidRequest, "请选择已结束生成的助手回复。"};
    auto last = reply;
    std::set<MessageId> seen{reply};
    for (;;)
    {
      auto children = db::Take(connection.Query(
          "SELECT id FROM messages WHERE conversation_id=? AND parent_id=? AND state<>'generating' ORDER BY id DESC LIMIT 1",
          {conversation, last}));
      if (children.values.empty()) break;
      last = db::Number(children.values.front(), 0);
      if (seen.size() >= 500 || !seen.insert(last).second)
        throw Error{ErrorCode::InvalidRequest, "对话过长，请新建对话继续。"};
    }
    auto now = db::NowMs();
    db::Take(connection.Execute("UPDATE conversations SET current_message_id=?,updated_at=? WHERE id=? AND user_id=?", {last, now, conversation, user}));
    owner.conversation.current_message_id = last;
    owner.conversation.updated_at = Time(now);
    auto view = impl_->View(connection, std::move(owner.conversation));
    db::Take(connection.Commit());
    return view;
  });
}
Result<ConversationPage> History::List(UserId user, std::size_t limit,
                                       const std::optional<ConversationCursor> &before,
                                       const std::string &title_query)
{
  return Guard<ConversationPage>([&] {
    ValidatePageLimit(limit, 100);
    if (!title_query.empty()) ValidateTitle(title_query);
    auto connection = db::Take(impl_->mysql.Acquire());
    std::string sql = "SELECT " + conversation_columns + " FROM conversations WHERE user_id=?";
    db::SqlParams params{user};
    if (!title_query.empty())
    {
      sql += " AND LOCATE(?,title)>0";
      params.emplace_back(title_query);
    }
    if (before)
    {
      auto time = std::chrono::duration_cast<std::chrono::milliseconds>(before->updated_at.time_since_epoch()).count();
      sql += " AND (updated_at<? OR (updated_at=? AND id<?))";
      params.insert(params.end(), {time, time, before->id});
    }
    sql += " ORDER BY updated_at DESC,id DESC LIMIT ?";
    params.emplace_back(static_cast<std::uint64_t>(limit + 1));
    auto rows = db::Take(connection.Query(sql, params));
    ConversationPage page;
    for (std::size_t i = 0; i < std::min(limit, rows.values.size()); ++i)
      page.items.push_back(ReadConversationState(rows.values[i]).conversation);
    if (rows.values.size() > limit) page.next = ConversationCursor{page.items.back().updated_at, page.items.back().id};
    return page;
  });
}
Status History::Rename(UserId user, ConversationId conversation, const std::string &title)
{
  return Guard<std::monostate>([&] {
    ValidateTitle(title);
    auto connection = db::Take(impl_->mysql.Acquire());
    db::Take(connection.Begin());
    impl_->Owner(connection, user, conversation, true);
    db::Take(connection.Execute("UPDATE conversations SET title=?,updated_at=? WHERE id=? AND user_id=?", {title, db::NowMs(), conversation, user}));
    db::Take(connection.Commit());
    return std::monostate{};
  });
}
Status History::Remove(UserId user, ConversationId conversation)
{
  return Guard<std::monostate>([&] {
    auto connection = db::Take(impl_->mysql.Acquire());
    db::Take(connection.Begin());
    impl_->Owner(connection, user, conversation, true);
    db::Take(connection.Execute("DELETE FROM conversations WHERE id=? AND user_id=?", {conversation, user}));
    db::Take(connection.Commit());
    return std::monostate{};
  });
}
Result<MessagePage> History::ListMessages(UserId user, ConversationId conversation, std::size_t limit, std::optional<MessageId> before)
{
  return Guard<MessagePage>([&] {
    ValidatePageLimit(limit, 500);
    auto connection = db::Take(impl_->mysql.Acquire());
    impl_->Owner(connection, user, conversation);
    auto sql = "SELECT " + message_columns + " FROM messages WHERE conversation_id=?";
    db::SqlParams params{conversation};
    if (before) { sql += " AND id<?"; params.emplace_back(*before); }
    sql += " ORDER BY id DESC LIMIT ?";
    params.emplace_back(static_cast<std::uint64_t>(limit + 1));
    auto rows = db::Take(connection.Query(sql, params));
    MessagePage page;
    for (std::size_t i = 0; i < std::min(limit, rows.values.size()); ++i) page.items.push_back(ReadMessage(rows.values[i]));
    if (rows.values.size() > limit) page.next_before = page.items.back().id;
    std::reverse(page.items.begin(), page.items.end());
    PopulateAttachments(connection, page.items);
    return page;
  });
}
Result<std::vector<Message>> History::Context(UserId user, ConversationId conversation, MessageId last, std::size_t limit)
{
  return Guard<std::vector<Message>>([&] {
    ValidatePageLimit(limit, 500);
    auto connection = db::Take(impl_->mysql.Acquire());
    impl_->Owner(connection, user, conversation);
    return impl_->Context(connection, conversation, last, limit);
  });
}
Result<Turn> History::BeginTurn(UserId user, ConversationId conversation, const std::string &request,
                                const std::string &content, const GenerationModel &model,
                                const AllowNewTurn &allow_new, const std::vector<attachments::Selection> &files,
                                bool supports_images)
{ return Guard<Turn>([&] { return impl_->Start(user, conversation, request, content, std::nullopt, model, allow_new, files, supports_images); }); }
Result<Turn> History::Regenerate(UserId user, ConversationId conversation, MessageId question,
                                 const std::string &request, const GenerationModel &model,
                                 const AllowNewTurn &allow_new, bool supports_images)
{ return Guard<Turn>([&] { return impl_->Start(user, conversation, request, "", question, model, allow_new, {}, supports_images); }); }
Result<Turn> History::Continue(UserId user, ConversationId conversation, MessageId message,
                               const std::string &revision, const std::string &request,
                               const std::function<bool(const Message &)> &supports_prefix,
                               const AllowNewTurn &allow_new, const std::function<bool()> &supports_images)
{ return Guard<Turn>([&] { return impl_->Continue(user, conversation, message, revision, request, supports_prefix, allow_new, supports_images); }); }
Status History::RestoreUnadmittedTurn(const GenerationRef &generation, const Turn &turn)
{
  return Guard<std::monostate>([&] {
    impl_->RestoreUnadmittedTurn(generation, turn);
    return std::monostate{};
  });
}
Status History::RestoreUnstartedContinuation(const GenerationRef &generation, const Turn &turn,
                                            std::uint64_t sequence, bool admitted)
{
  return Guard<std::monostate>([&] {
    impl_->RestoreUnstartedContinuation(generation, turn, sequence, admitted);
    return std::monostate{};
  });
}
Status History::SaveProgress(const GenerationRef &generation, const Progress &progress)
{ return Guard<std::monostate>([&] { impl_->Update(generation, progress, nullptr); return std::monostate{}; }); }
Status History::RenewLease(const GenerationRef &generation)
{ return Guard<std::monostate>([&] { impl_->Renew(generation); return std::monostate{}; }); }
Status History::Finish(const GenerationRef &generation, const Completion &completion)
{
  return Guard<std::monostate>([&] {
    if (completion.state == MessageState::Generating) throw Error{ErrorCode::InvalidRequest, "结束状态无效。"};
    impl_->Update(generation, Progress{completion.sequence, completion.content, completion.reasoning}, &completion);
    return std::monostate{};
  });
}
} // namespace history
