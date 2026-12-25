#include "history/History.hpp"
#include "GenerationState.hpp"
#include "attachments/Catalog.hpp"
#include "common/Crypto.hpp"
#include <algorithm>
#include <unordered_map>

namespace history
{
using namespace detail;
namespace
{
const std::string message_start = "id,conversation_id,parent_id,role,state,content,";
const std::string message_end = ",finish_reason,error,created_at,updated_at,generation_id,model_provider,"
                                "model_name,reasoning_effort,reasoning_prefix_unsupported,sequence";
const std::string message_columns = message_start + "reasoning" + message_end;
// 只延迟读取不能再被续写的回复。生成进度与续写前缀仍随快照返回。
const std::string finalized = "role='assistant' AND state='completed' AND finish_reason<>'length'";
const std::string lazy_columns = message_start + "IF(" + finalized + ",'',reasoning)" + message_end +
                                 ",OCTET_LENGTH(reasoning)";

const std::string model_columns =
    "id,role,content,EXISTS(SELECT 1 FROM chat_message_attachments WHERE message_id=messages.id)";

ModelMessage ReadModelMessage(Row &row)
{
  return {db::Number(row, 0), db::Text(row, 1) == "user" ? Role::User : Role::Assistant,
          std::move(row[2].value()), db::Number(row, 3) != 0};
}

struct SyncCursor
{
  std::string_view prefix;
  std::string_view whole;

  static SyncCursor Parse(std::string_view token)
  {
    if (token.empty()) return {};
    constexpr std::size_t length = 64;
    constexpr auto hex = "0123456789abcdef";
    if (token.size() != 2 * length + 1 || token[length] != '.' ||
        token.substr(0, length).find_first_not_of(hex) != token.npos ||
        token.substr(length + 1).find_first_not_of(hex) != token.npos)
      throw Error{ErrorCode::InvalidRequest, "对话同步标识无效。"};
    return {token.substr(0, length), token.substr(length + 1)};
  }
};

const std::string message_bytes =
    "OCTET_LENGTH(content)+OCTET_LENGTH(reasoning)+IFNULL(OCTET_LENGTH(model_provider),0)"
    "+IFNULL(OCTET_LENGTH(model_name),0)+OCTET_LENGTH(error)";

// 递归表只存路径和元数据，避免把大段正文和思考过程复制进临时表。
std::vector<Row> ReadPath(db::MySql::Connection &connection, ConversationId conversation, MessageId last,
                          std::size_t limit, const std::string &bytes, bool revisions = false)
{
  const std::string extra = revisions
      ? ",role AS msg_role,state AS msg_state,generation_id AS generation,sequence AS seq,updated_at AS changed,"
        "finish_reason AS finish" : "";
  auto path = db::Take(connection.Query(
      "WITH RECURSIVE chain AS ("
      "SELECT id,parent_id,1 AS depth," + bytes + " AS payload" + extra + " FROM messages WHERE conversation_id=? AND id=? "
      "UNION ALL "
      "SELECT m.id,m.parent_id,c.depth+1," + bytes + extra + " FROM chain c JOIN messages m ON m.id=c.parent_id "
      "WHERE m.conversation_id=? AND c.depth<?) "
      "SELECT id,parent_id,payload" + (revisions ? ",msg_role,msg_state,generation,seq,changed,finish" : "") +
      " FROM chain ORDER BY depth DESC",
      {conversation, last, conversation, static_cast<std::uint64_t>(limit)}));
  if (path.values.empty()) throw Error{ErrorCode::NotFound, "消息不存在。"};
  if (path.values.front()[1])
  {
    // 到达深度上限仍有父节点（包括环），或链在本对话内断开。
    if (path.values.size() == limit)
      throw Error{ErrorCode::InvalidRequest, "对话过长，请新建对话继续。"};
    throw Error{ErrorCode::NotFound, "消息不存在。"};
  }

  return std::move(path.values);
}

// 每个父节点只保留同一对话中 ID 最大的非生成中子节点，避免展开其他分支。
// 每步至多有一个后继，环和超长路径都会到达第 501 层。
MessageId BranchTip(db::MySql::Connection &connection, ConversationId conversation, MessageId reply)
{
  const auto rows = db::Take(connection.Query(
      "WITH RECURSIVE latest AS ("
      "SELECT parent_id,MAX(id) AS child_id FROM messages "
      "WHERE conversation_id=? AND state<>'generating' GROUP BY parent_id),"
      "branch AS ("
      "SELECT id,(role='assistant' AND state<>'generating') AS valid_reply,1 AS depth "
      "FROM messages WHERE conversation_id=? AND id=? "
      "UNION ALL "
      "SELECT l.child_id,b.valid_reply,b.depth+1 FROM branch b JOIN latest l ON l.parent_id=b.id "
      "WHERE b.depth<=500 AND b.valid_reply) "
      "SELECT id,valid_reply,depth FROM branch ORDER BY depth DESC LIMIT 1",
      {conversation, conversation, reply}));
  if (rows.values.empty()) throw Error{ErrorCode::NotFound, "消息不存在。"};
  const auto &tip = rows.values.front();
  if (!db::Number(tip, 1))
    throw Error{ErrorCode::InvalidRequest, "请选择已结束生成的助手回复。"};
  if (db::Number(tip, 2) > 500)
    throw Error{ErrorCode::InvalidRequest, "对话过长，请新建对话继续。"};
  return db::Number(tip, 0);
}

template<class T, class Decode>
std::vector<T> ReadMessages(db::MySql::Connection &connection, ConversationId conversation,
                            const std::vector<Row> &path, std::size_t first,
                            const std::string &columns, Decode decode)
{
  std::vector<T> messages(path.size() - first);
  for (std::size_t next = first; next < path.size();)
  {
    // 每批为其他字段留出余量，避免超过 MySQL 适配层的 16 MiB 结果限制。
    constexpr std::size_t batch_bytes = 15 * 1024 * 1024;
    std::size_t size = 0;
    std::unordered_map<MessageId, std::size_t> positions;
    db::SqlParams params{conversation};
    std::string placeholders;
    while (next < path.size())
    {
      const auto &node = path[next];
      const auto payload = db::Number(node, 2);
      if (!positions.empty() && size + payload > batch_bytes) break;
      size += payload;
      const auto id = db::Number(node, 0);
      positions.emplace(id, next - first);
      ++next;
      params.emplace_back(id);
      placeholders += placeholders.empty() ? "?" : ",?";
    }
    auto rows = db::Take(connection.Query(
        "SELECT " + columns + " FROM messages WHERE conversation_id=? AND id IN (" + placeholders + ")", params));
    if (rows.values.size() != positions.size()) throw Error{ErrorCode::NotFound, "消息不存在。"};
    for (auto &row : rows.values)
      messages[positions.at(db::Number(row, 0))] = decode(row);
  }
  return messages;
}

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
  if (!supported) throw Error{ErrorCode::InvalidRequest, attachments::ImageSupportRequired};
}

bool HasImages(const Message &question)
{
  return std::any_of(question.attachments.begin(), question.attachments.end(), [](const auto &item) {
    return item.mode == attachments::Mode::Image;
  });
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
  Conversation BeginView(db::MySql::Connection &connection, UserId user, ConversationId conversation)
  {
    // 只设置下一次事务的隔离级别。归属、路径、版本与正文必须来自同一快照，
    // 即使部署环境默认使用 READ COMMITTED，也不需要阻塞生成进度写入。
    db::Take(connection.Execute("SET TRANSACTION ISOLATION LEVEL REPEATABLE READ"));
    db::Take(connection.Begin());
    auto owner = Owner(connection, user, conversation);
    const auto active = owner.conversation.active_message_id;
    if (active && !HasGenerationLease(owner, *active, Time(db::NowMs())))
    {
      // 旧快照不能与锁定读混用。等待行锁期间可能已续租、结束或切换生成。
      db::Take(connection.Rollback());
      db::Take(connection.Begin());
      owner = Owner(connection, user, conversation, true);
      Expire(connection, owner);
    }
    return std::move(owner.conversation);
  }
  Row ReadFields(db::MySql::Connection &connection, ConversationId conversation, MessageId id,
                 const std::string &columns)
  {
    auto rows = db::Take(connection.Query("SELECT " + columns + " FROM messages WHERE id=? AND conversation_id=?",
                                          {id, conversation}));
    if (rows.values.empty()) throw Error{ErrorCode::NotFound, "消息不存在。"};
    return std::move(rows.values.front());
  }
  Message Read(db::MySql::Connection &connection, ConversationId conversation, MessageId id)
  {
    return ReadMessage(ReadFields(connection, conversation, id, message_columns));
  }
  std::vector<Message> Context(db::MySql::Connection &connection, ConversationId conversation, MessageId last, std::size_t limit)
  {
    auto path = ReadPath(connection, conversation, last, limit, message_bytes);
    auto messages = ReadMessages<Message>(connection, conversation, path, 0, message_columns, ReadMessage);
    PopulateAttachments(connection, messages);
    return messages;
  }
  std::unordered_map<MessageId, ReplyVersions> Versions(db::MySql::Connection &connection,
                                                         ConversationId conversation,
                                                         const std::vector<Row> &path)
  {
    std::string placeholders;
    db::SqlParams params{conversation};
    for (const auto &row : path)
      if (row[3] == "assistant" && row[4] != "generating")
      {
        placeholders += placeholders.empty() ? "?" : ",?";
        params.emplace_back(db::Number(row, 0));
      }
    if (placeholders.empty()) return {};
    // 先在每个问题的全部已结束回复中编号，再筛出当前路径，保留路径外的相邻版本。
    auto versions = db::Take(connection.Query(
        "WITH ranked AS ("
        "SELECT id,COUNT(*) OVER (PARTITION BY parent_id) AS total,ROW_NUMBER() OVER siblings AS position_in_set,"
        "LAG(id) OVER siblings AS previous_id,LEAD(id) OVER siblings AS next_id "
        "FROM messages WHERE conversation_id=? AND parent_id IS NOT NULL AND role='assistant' AND state<>'generating' "
        "WINDOW siblings AS (PARTITION BY parent_id ORDER BY id)) "
        "SELECT id,total,position_in_set,previous_id,next_id FROM ranked WHERE id IN (" + placeholders + ")", params));
    std::unordered_map<MessageId, ReplyVersions> result;
    for (const auto &row : versions.values)
      result.emplace(db::Number(row, 0), ReplyVersions{db::Number(row, 2), db::Number(row, 1),
                                                     OptionalId(row, 3), OptionalId(row, 4)});
    return result;
  }

  ConversationView View(db::MySql::Connection &connection, Conversation conversation, SyncCursor sync,
                        ReasoningMode mode)
  {
    ConversationView view{std::move(conversation), {}};
    const auto id = view.conversation.id;
    if (!view.conversation.current_message_id) return view;
    const auto path = ReadPath(connection, id, *view.conversation.current_message_id, 500, message_bytes, true);
    std::vector<MessageId> questions;
    for (const auto &row : path)
      if (row[3] == "user") questions.push_back(db::Number(row, 0));
    auto files = attachments::ForMessages(connection, questions);
    const auto versions = Versions(connection, id, path);

    // 同时记录末条之前和包含末条的摘要。续写和生成进度会原地更新末条，
    // 新一轮则可复用整个旧分支。旧版本的兄弟回复、附件提取状态也可能变化。
    // 两种表示的已确认前缀不能互用。
    const bool lazy = mode == ReasoningMode::Lazy;
    std::string digest = crypto::Hash((lazy ? "lazy:" : "") + std::to_string(id));
    for (std::size_t i = 0; i < path.size(); ++i)
    {
      const auto &row = path[i];
      const auto message = db::Number(row, 0);
      const bool last = i + 1 == path.size();
      if (last) view.sync_token = digest + ".";
      std::string revision = digest;
      for (const auto &field : row) revision += ":" + field.value_or("");
      if (auto it = versions.find(message); it != versions.end())
      {
        const auto &v = it->second;
        revision += ":v:" + std::to_string(v.index) + ":" + std::to_string(v.total) + ":" +
                    std::to_string(v.previous_id.value_or(0)) + ":" + std::to_string(v.next_id.value_or(0));
      }
      if (auto it = files.find(message); it != files.end())
        for (const auto &file : it->second)
          revision += ":a:" + std::to_string(file.item.id) + (file.item.text_available ? ":1" : ":0");
      if (last && view.conversation.active_message_id) revision += ":active";
      digest = crypto::Hash(revision);
      // 可续写能力还取决于当前实例的模型配置。重新读取这类末条，交给路由判断。
      const bool check_continuation = last && !view.conversation.active_message_id &&
          (row[4] == "interrupted" || row[4] == "failed" || row[8] == "length");
      if (!check_continuation && (sync.whole == digest || (!last && sync.prefix == digest)))
        view.retained = i + 1;
    }
    view.sync_token += digest;
    view.messages = ReadMessages<Message>(connection, id, path, view.retained, lazy ? lazy_columns : message_columns,
        [lazy](const Row &row) {
          auto message = ReadMessage(row);
          if (lazy && message.reasoning.empty()) message.deferred_reasoning_bytes = db::Number(row, 17);
          return message;
        });
    for (auto &message : view.messages)
    {
      if (auto it = versions.find(message.id); it != versions.end()) message.versions = it->second;
      if (auto it = files.find(message.id); it != files.end()) message.attachments = std::move(it->second);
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
    else if (previous_current && db::Text(ReadFields(connection, conversation, *previous_current, "role"), 0) != "assistant")
      throw Error{ErrorCode::Conflict, "上一条消息还没有回复，请先重试。"};
    if (const auto error = attachments::CheckForTurn(connection, user, conversation, files, supports_images))
      throw Error{error->code == attachments::SelectionError::NotFound ? ErrorCode::NotFound : ErrorCode::InvalidRequest,
                  error->message};
    CheckAdmission(allow_new, model, hash, already_admitted);
    auto now = db::NowMs();
    if (!regenerate)
    {
      auto inserted = db::Take(connection.Execute("INSERT INTO messages(conversation_id,parent_id,role,state,content,reasoning,created_at,updated_at) VALUES(?,?,'user','completed',?,'',?,?)", {conversation, Id(previous_current), content, now, now}));
      question.id = inserted.insert_id;
      question.conversation_id = conversation;
      question.parent_id = previous_current;
      question.content = content;
      question.created_at = question.updated_at = Time(now);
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
    Message answer;
    answer.id = inserted.insert_id;
    answer.conversation_id = conversation;
    answer.parent_id = question.id;
    answer.role = Role::Assistant;
    answer.state = MessageState::Generating;
    answer.created_at = answer.updated_at = Time(now);
    answer.generation_id = request_id;
    answer.generation_model = model;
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
    const auto fields = ReadFields(connection, conversation, message, "role,state,generation_id");
    if (fields[0] != "assistant") throw Error{ErrorCode::InvalidRequest, "只能续租助手回复。"};
    if (fields[1] != "generating" || fields[2] != generation_id)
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
    auto current = impl_->BeginView(connection, user, conversation);
    db::Take(connection.Commit());
    return current;
  });
}
Result<ConversationView> History::GetView(UserId user, ConversationId conversation, std::string_view sync_token,
                                         ReasoningMode mode)
{
  return Guard<ConversationView>([&] {
    const auto sync = SyncCursor::Parse(sync_token);
    auto connection = db::Take(impl_->mysql.Acquire());
    auto current = impl_->BeginView(connection, user, conversation);
    auto view = impl_->View(connection, std::move(current), sync, mode);
    db::Take(connection.Commit());
    return view;
  });
}
Result<ConversationView> History::SelectReply(UserId user, ConversationId conversation, MessageId reply, ReasoningMode mode)
{
  return Guard<ConversationView>([&] {
    auto connection = db::Take(impl_->mysql.Acquire());
    db::Take(connection.Begin());
    auto owner = impl_->Owner(connection, user, conversation, true);
    impl_->Expire(connection, owner);
    if (owner.conversation.active_message_id) throw Error{ErrorCode::Conflict, "请等待当前回复生成结束后再切换版本。"};
    const auto last = BranchTip(connection, conversation, reply);
    auto now = db::NowMs();
    db::Take(connection.Execute("UPDATE conversations SET current_message_id=?,updated_at=? WHERE id=? AND user_id=?", {last, now, conversation, user}));
    owner.conversation.current_message_id = last;
    owner.conversation.updated_at = Time(now);
    auto view = impl_->View(connection, std::move(owner.conversation), {}, mode);
    db::Take(connection.Commit());
    return view;
  });
}
Result<std::string> History::Reasoning(UserId user, ConversationId conversation, MessageId message)
{
  return Guard<std::string>([&] {
    auto connection = db::Take(impl_->mysql.Acquire());
    auto rows = db::Take(connection.Query(
        "SELECT reasoning FROM messages WHERE conversation_id=? AND id=? AND " + finalized +
        " AND EXISTS(SELECT 1 FROM conversations WHERE id=messages.conversation_id AND user_id=?)",
        {conversation, message, user}));
    if (rows.values.empty()) throw Error{ErrorCode::NotFound, "消息不存在。"};
    return std::move(rows.values.front()[0].value());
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
    // 生成中的回复可能继续增长，路径大小和正文应来自同一快照。
    db::Take(connection.Begin());
    impl_->Owner(connection, user, conversation);
    auto messages = impl_->Context(connection, conversation, last, limit);
    db::Take(connection.Commit());
    return messages;
  });
}
Result<std::vector<ModelMessage>> History::ModelContext(UserId user, ConversationId conversation, MessageId last)
{
  return Guard<std::vector<ModelMessage>>([&] {
    auto connection = db::Take(impl_->mysql.Acquire());
    // 首轮只需读取当前问题，在同一条查询中校验归属。
    auto rows = db::Take(connection.Query(
        "SELECT " + model_columns + ",parent_id FROM messages WHERE conversation_id=? AND id=? "
        "AND EXISTS(SELECT 1 FROM conversations WHERE id=messages.conversation_id AND user_id=?)",
        {conversation, last, user}));
    if (rows.values.empty()) throw Error{ErrorCode::NotFound, "消息不存在。"};
    auto &question = rows.values.front();
    std::vector<ModelMessage> messages;
    constexpr std::size_t limit = 200;
    if (const auto parent = OptionalId(question, 4))
    {
      auto path = ReadPath(connection, conversation, *parent, limit - 1, "OCTET_LENGTH(content)");
      messages = ReadMessages<ModelMessage>(connection, conversation, path, 0, model_columns, ReadModelMessage);
    }
    messages.push_back(ReadModelMessage(question));
    return messages;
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
Status History::AppendProgress(const GenerationRef &generation, const ProgressDelta &delta)
{
  return Guard<std::monostate>([&] {
    if (!delta.sequence || (delta.content.empty() && delta.reasoning.empty()))
      throw Error{ErrorCode::InvalidRequest, "回复增量无效。"};
    auto remaining = chat::kMaxAssistantTextBytes;
    for (auto bytes : {delta.content_offset, delta.reasoning_offset, delta.content.size(), delta.reasoning.size()})
    {
      if (bytes > remaining) throw Error{ErrorCode::InvalidRequest, "回复内容过大。"};
      remaining -= bytes;
    }
    const auto &[user, conversation, message, generation_id] = generation;
    auto connection = db::Take(impl_->mysql.Acquire());
    db::Take(connection.Begin());
    auto owner = impl_->Owner(connection, user, conversation, true);
    const auto now = db::NowMs();
    if (!HasGenerationLease(owner, message, Time(now)))
      throw Error{ErrorCode::Conflict, "生成已过期，请刷新后重试。"};
    // 在持有会话锁时原子检查两段前缀的位置，无需把已保存的正文、思考读回服务端。
    const auto updated = db::Take(connection.Execute(
        "UPDATE messages SET content=CONCAT(content,?),reasoning=CONCAT(reasoning,?),"
        "sequence=?,finish_reason='',updated_at=? WHERE id=? AND conversation_id=? "
        "AND role='assistant' AND state='generating' AND CAST(generation_id AS BINARY)=? AND sequence=? "
        "AND OCTET_LENGTH(content)=? AND OCTET_LENGTH(reasoning)=?",
        {delta.content, delta.reasoning, delta.sequence, now, message, conversation, generation_id,
         delta.sequence - 1, std::uint64_t(delta.content_offset), std::uint64_t(delta.reasoning_offset)}));
    if (updated.affected_rows != 1)
      throw Error{ErrorCode::Conflict, "回复进度已变化，请刷新后重试。"};
    db::Take(connection.Execute("UPDATE conversations SET generation_deadline=? WHERE id=?",
                                {now + impl_->lease_ms, conversation}));
    db::Take(connection.Commit());
    return std::monostate{};
  });
}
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
