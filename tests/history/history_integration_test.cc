#include "ServerConfig.hpp"
#include "attachments/Store.hpp"
#include "common/Crypto.hpp"
#include "db/MySql.hpp"
#include "db/Support.hpp"
#include "history/History.hpp"

#include <gtest/gtest.h>
#include <mysql.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>

namespace
{
using namespace history;
using namespace std::chrono_literals;
thread_local std::chrono::system_clock::time_point replay_lease_deadline;
thread_local std::size_t select_count = 0;
thread_local std::size_t message_body_reads = 0;

// 在指定 SQL 执行前用另一条连接提交修改，避免用 sleep 猜测两个事务的顺序。
struct BeforeQuery
{
  std::string_view prefix;
  std::function<void()> action;
  static thread_local BeforeQuery *pending;
  BeforeQuery(std::string_view sql, std::function<void()> run) : prefix(sql), action(std::move(run))
  { pending = this; }
  ~BeforeQuery() { pending = nullptr; }
};
thread_local BeforeQuery *BeforeQuery::pending = nullptr;
}

// 按实际返回列的来源判断正文回读，覆盖 SELECT * 和别名，避免误计 reasoning_effort。
extern "C" MYSQL_FIELD *__real_mysql_fetch_fields(MYSQL_RES *result);
extern "C" MYSQL_FIELD *__wrap_mysql_fetch_fields(MYSQL_RES *result)
{
  auto *fields = __real_mysql_fetch_fields(result);
  for (unsigned i = 0; i < mysql_num_fields(result); ++i)
  {
    const auto &field = fields[i];
    if (!field.org_table || std::string_view(field.org_table) != "messages" || !field.org_name) continue;
    const std::string_view name(field.org_name);
    if (name == "content" || name == "reasoning")
    {
      ++message_body_reads;
      break;
    }
  }
  return fields;
}

extern "C" int __real_mysql_real_query(MYSQL *mysql, const char *query, unsigned long length);
extern "C" int __wrap_mysql_real_query(MYSQL *mysql, const char *query, unsigned long length)
{
  const std::string_view sql(query, length);
  if (sql.rfind("SELECT ", 0) == 0 || sql.rfind("WITH ", 0) == 0) ++select_count;
  if (BeforeQuery::pending && sql.rfind(BeforeQuery::pending->prefix, 0) == 0)
    std::exchange(BeforeQuery::pending, nullptr)->action();
  if (replay_lease_deadline != std::chrono::system_clock::time_point{} &&
      std::string_view(query, length).find("SELECT request_hash,user_message_id,assistant_message_id") == 0)
  {
    const auto deadline = std::exchange(replay_lease_deadline, {});
    EXPECT_LT(std::chrono::system_clock::now(), deadline);
    std::this_thread::sleep_until(deadline + 5ms);
  }
  return __real_mysql_real_query(mysql, query, length);
}

namespace
{

template <typename T, typename Error>
T Value(std::variant<T, Error> result)
{
  if (const auto *error = std::get_if<Error>(&result))
    throw std::runtime_error(error->message);
  return std::get<T>(std::move(result));
}

template <typename T>
void ExpectError(const Result<T> &result, ErrorCode code)
{
  const auto *error = std::get_if<Error>(&result);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->code, code) << error->message;
}

class HistoryIntegration : public testing::Test
{
protected:
  void SetUp() override
  {
    const char *path = std::getenv("CHAT_TEST_CONFIG");
    ASSERT_TRUE(path && *path) << "Run the History CTest entry to prepare an isolated MySQL schema.";
    try
    {
      const auto config = LoadServerConfig(path);
      ASSERT_EQ(config.mysql.database.find("chatregression_"), 0u);
      mysql_ = std::make_unique<db::MySql>(config.mysql);
      history_ = std::make_unique<History>(*mysql_);
      user_ = NewUser();
    }
    catch (const db::Error &error)
    {
      FAIL() << error.message << " (" << db::FormatDbCode(error) << ')';
    }
  }

  void TearDown() override
  {
    for (UserId user : users_)
      Sql("DELETE FROM users WHERE id=?", {user});
  }

  UserId NewUser()
  {
    const auto user = Sql("INSERT INTO users(username,password_hash,created_at,updated_at) VALUES(?,?,0,0)",
                          {"history_" + crypto::Random(8), "history-fixture"}).insert_id;
    users_.push_back(user);
    return user;
  }

  db::WriteResult Sql(const std::string &query, const db::SqlParams &params)
  {
    auto connection = Value(mysql_->Acquire());
    return Value(connection.Execute(query, params));
  }

  GenerationRef Ref(ConversationId conversation, const Turn &turn) const
  {
    return {user_, conversation, turn.assistant_message.id, turn.assistant_message.generation_id};
  }

  bool CanLockConversation(ConversationId id)
  {
    auto writer = Value(mysql_->Acquire());
    Value(writer.Begin());
    const auto lock = writer.Query("SELECT id FROM conversations WHERE id=? FOR UPDATE NOWAIT", {id});
    Value(writer.Rollback());
    const auto *rows = std::get_if<db::Rows>(&lock);
    return rows && rows->values.size() == 1;
  }

  void ExpectSnapshot(const GenerationRef &generation, std::uint64_t sequence, MessageState state,
                      const std::string &content, const std::string &reasoning)
  {
    const auto page = Value(history_->ListMessages(generation.user_id, generation.conversation_id));
    const auto message = std::find_if(page.items.begin(), page.items.end(), [&](const Message &item) {
      return item.id == generation.message_id;
    });
    ASSERT_NE(message, page.items.end());
    EXPECT_EQ(message->sequence, sequence);
    EXPECT_EQ(message->state, state);
    EXPECT_EQ(message->content, content);
    EXPECT_EQ(message->reasoning, reasoning);
    EXPECT_EQ(message->generation_id, generation.generation_id);
  }

  std::unique_ptr<db::MySql> mysql_;
  std::unique_ptr<History> history_;
  std::vector<UserId> users_;
  UserId user_ = 0;
  const GenerationModel model_{"fixture", "test-model", "high"};
};

TEST_F(HistoryIntegration, AttachmentStartupPreservesTrackedFilesBeyondTheQueryRowLimit)
{
  const auto conversation = Value(history_->Create(user_, "Many attachments")).id;
  // 2001 tracked keys, with only the first and last files present on disk.
  Sql("INSERT INTO chat_attachments(user_id,conversation_id,name,mime_type,size_bytes,storage_key,"
      "created_at,request_id,content_hash,extracted_text) "
      "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i+1 FROM n WHERE i<666) "
      "SELECT ?,?,'test.txt','text/plain',1,LPAD(i*3+j,64,'0'),0,i*3+j,'hash','x' "
      "FROM n CROSS JOIN (SELECT 1 j UNION ALL SELECT 2 UNION ALL SELECT 3) offsets",
      {user_, conversation});
  char path[] = "/tmp/chat-attachments-XXXXXX";
  ASSERT_NE(::mkdtemp(path), nullptr);
  struct Cleanup
  {
    const char *path;
    ~Cleanup() { std::filesystem::remove_all(path); }
  } cleanup{path};
  storage::FileStore files(path, crypto::Random(16), false);
  const auto first = std::string(63, '0') + "1";
  const auto last = std::string(60, '0') + "2001";
  const auto orphan = std::string(64, 'f');
  for (const auto &key : {first, last, orphan}) files.Write(key, "x");
  attachments::Store store(*mysql_, files);
  EXPECT_EQ(files.Read(first, 1), "x");
  EXPECT_EQ(files.Read(last, 1), "x");
  EXPECT_FALSE(files.Read(orphan, 1));
}

TEST_F(HistoryIntegration, RejectsNonPositiveGenerationLeaseDurations)
{
  using std::chrono::milliseconds;
  EXPECT_THROW(History(*mysql_, milliseconds(-1)), std::invalid_argument);
  EXPECT_THROW(History(*mysql_, milliseconds(0)), std::invalid_argument);
  const History with_short_lease(*mysql_, milliseconds(1));
  EXPECT_EQ(with_short_lease.lease(), milliseconds(1));
}

TEST_F(HistoryIntegration, OlderProgressCannotReplaceNewerSnapshotOrReopenFinishedReply)
{
  const auto conversation = Value(history_->Create(user_, "Out of order progress")).id;
  const auto turn = Value(history_->BeginTurn(user_, conversation, "original", "Question", model_));
  const auto generation = Ref(conversation, turn);

  Value(history_->SaveProgress(generation, {2, "two", "thought"}));
  Value(history_->SaveProgress(generation, {1, "old", "discarded"}));
  ExpectSnapshot(generation, 2, MessageState::Generating, "two", "thought");

  Value(history_->SaveProgress(generation, {3, "two three", "thought added"}));
  Value(history_->SaveProgress(generation, {2, "two", "thought"}));
  ExpectError(history_->SaveProgress(generation, {4, "rewritten", "thought added"}), ErrorCode::Conflict);
  ExpectError(history_->SaveProgress(generation, {4, "two three", "rewritten"}), ErrorCode::Conflict);
  ExpectSnapshot(generation, 3, MessageState::Generating, "two three", "thought added");

  const Completion finished{4, MessageState::Completed, "two three done", "thought added", "stop", ""};
  Value(history_->Finish(generation, finished));
  Value(history_->Finish(generation, finished));
  ExpectError(history_->SaveProgress(generation, {2, "two", "thought"}), ErrorCode::Conflict);
  ExpectError(history_->SaveProgress(generation, {5, "two three done stale", "thought added"}), ErrorCode::Conflict);
  ExpectError(history_->Finish(generation, {5, MessageState::Interrupted, "two three done", "thought added", "", ""}),
              ErrorCode::Conflict);
  ExpectError(history_->Finish(generation, {5, MessageState::Completed, "other", "thought added", "stop", ""}),
              ErrorCode::Conflict);
  ExpectError(history_->RenewLease(generation), ErrorCode::Conflict);
  ExpectSnapshot(generation, 4, MessageState::Completed, "two three done", "thought added");
  const auto view = Value(history_->GetView(user_, conversation));
  EXPECT_EQ(view.conversation.current_message_id, generation.message_id);
  EXPECT_EQ(view.conversation.active_message_id, std::nullopt);
  ASSERT_EQ(view.messages.size(), 2u);
  EXPECT_EQ(view.messages.back().finish_reason, "stop");
}

TEST_F(HistoryIntegration, AppendsOnlyToTheExpectedGenerationSequenceAndByteOffsets)
{
  const auto conversation = Value(history_->Create(user_, "Incremental progress")).id;
  const auto generation = Ref(conversation, Value(history_->BeginTurn(user_, conversation, "turn", "Question", model_)));
  Value(history_->SaveProgress(generation, {1, "", ""}));
  const ProgressDelta first{2, 0, 0, "", "想"};
  Value(history_->AppendProgress(generation, first));
  ExpectError(history_->AppendProgress(generation, first), ErrorCode::Conflict);
  ExpectError(history_->AppendProgress(generation, {4, 0, 3, "skip", ""}), ErrorCode::Conflict);
  ExpectError(history_->AppendProgress(generation, {3, 1, 2, "wrong", ""}), ErrorCode::Conflict);
  ExpectError(history_->AppendProgress(generation, {3, 0, 1, "", "wrong"}), ErrorCode::Conflict);
  auto stale = generation;
  stale.generation_id = "Turn";
  ExpectError(history_->AppendProgress(stale, {3, 0, 3, "stale", ""}), ErrorCode::Conflict);
  auto foreign = generation;
  foreign.user_id = NewUser();
  ExpectError(history_->AppendProgress(foreign, {3, 0, 3, "foreign", ""}), ErrorCode::NotFound);
  ExpectSnapshot(generation, 2, MessageState::Generating, "", "想");
  Value(history_->AppendProgress(generation, {3, 0, 3, "答", "法"}));
  Value(history_->AppendProgress(generation, {4, 3, 6, "案", ""}));
  ExpectSnapshot(generation, 4, MessageState::Generating, "答案", "想法");
  ExpectError(history_->AppendProgress(generation, {5, 6, 6, std::string(4 * 1024 * 1024 - 11, 'x'), ""}),
              ErrorCode::InvalidRequest);
  ExpectError(history_->Finish(generation, {5, MessageState::Completed, "改写", "想法", "stop", ""}),
              ErrorCode::Conflict);
  Value(history_->Finish(generation, {5, MessageState::Completed, "答案。", "想法", "stop", ""}));
  ExpectError(history_->AppendProgress(generation, {6, 9, 6, "late", ""}), ErrorCode::Conflict);
  ExpectSnapshot(generation, 5, MessageState::Completed, "答案。", "想法");
}

TEST_F(HistoryIntegration, ExpiredTaskCannotWriteOrOverwriteContinuationOnTheSameReply)
{
  const auto conversation = Value(history_->Create(user_, "Expired generation")).id;
  const auto original = Ref(conversation, Value(history_->BeginTurn(user_, conversation, "original", "Question", model_)));
  Value(history_->SaveProgress(original, {1, "prefix", "thinking"}));
  Value(history_->RenewLease(original));

  // Move only this fixture's lease past its deadline without waiting on wall time.
  ASSERT_EQ(Sql("UPDATE conversations SET generation_deadline=1 WHERE id=?", {conversation}).affected_rows, 1u);
  ExpectError(history_->AppendProgress(original, {2, 6, 8, " stale", ""}), ErrorCode::Conflict);
  ExpectError(history_->SaveProgress(original, {2, "prefix stale", "thinking"}), ErrorCode::Conflict);
  ExpectError(history_->Finish(original, {2, MessageState::Completed, "prefix stale", "thinking", "stop", ""}),
              ErrorCode::Conflict);
  ExpectError(history_->RenewLease(original), ErrorCode::Conflict);
  ExpectSnapshot(original, 1, MessageState::Generating, "prefix", "thinking");

  const auto continuation = Value(history_->Continue(user_, conversation, original.message_id,
                                                    original.generation_id, "continuation", [](const Message &) { return true; }));
  const auto replacement = Ref(conversation, continuation);
  ASSERT_EQ(replacement.message_id, original.message_id);
  ASSERT_NE(replacement.generation_id, original.generation_id);
  EXPECT_EQ(Value(history_->Get(user_, conversation)).active_message_id, original.message_id);
  ExpectSnapshot(replacement, 0, MessageState::Generating, "prefix", "thinking");

  Value(history_->SaveProgress(replacement, {1, "prefix", "thinking"}));
  ExpectError(history_->AppendProgress(original, {2, 6, 8, " stale", ""}), ErrorCode::Conflict);
  Value(history_->AppendProgress(replacement, {2, 6, 8, " new", " new"}));
  ExpectError(history_->SaveProgress(original, {50, "prefix stale", "thinking"}), ErrorCode::Conflict);
  ExpectError(history_->Finish(original, {51, MessageState::Completed, "prefix stale", "thinking", "stop", ""}),
              ErrorCode::Conflict);
  ExpectError(history_->RenewLease(original), ErrorCode::Conflict);
  ExpectSnapshot(replacement, 2, MessageState::Generating, "prefix new", "thinking new");

  Value(history_->Finish(replacement, {3, MessageState::Completed, "prefix new done", "thinking new", "stop", ""}));
  ExpectSnapshot(replacement, 3, MessageState::Completed, "prefix new done", "thinking new");
  EXPECT_EQ(Value(history_->Get(user_, conversation)).active_message_id, std::nullopt);
}

TEST_F(HistoryIntegration, InterruptsTheOldReplyWhenItsLeaseExpiresDuringRequestLookup)
{
  const auto conversation = Value(history_->Create(user_, "Lease expires during request lookup")).id;
  const auto original = Ref(conversation, Value(history_->BeginTurn(user_, conversation, "original", "Question", model_)));
  Value(history_->SaveProgress(original, {1, "Old partial answer", "Old thought"}));
  const auto deadline = std::chrono::system_clock::now() + 1000ms;
  const auto deadline_ms = std::chrono::duration_cast<std::chrono::milliseconds>(deadline.time_since_epoch()).count();
  ASSERT_EQ(Sql("UPDATE conversations SET generation_deadline=? WHERE id=?", {deadline_ms, conversation}).affected_rows, 1u);

  replay_lease_deadline = deadline;
  const auto replaced = history_->BeginTurn(user_, conversation, "replacement", "Another question", model_);
  EXPECT_EQ(std::exchange(replay_lease_deadline, {}), std::chrono::system_clock::time_point{});
  const auto replacement = Ref(conversation, Value(replaced));
  ExpectSnapshot(original, 1, MessageState::Interrupted, "Old partial answer", "Old thought");
  ExpectSnapshot(replacement, 0, MessageState::Generating, "", "");
  EXPECT_EQ(Value(history_->Get(user_, conversation)).active_message_id, replacement.message_id);
  ExpectError(history_->RenewLease(original), ErrorCode::Conflict);
}

TEST_F(HistoryIntegration, ConversationsAndMessagesArePaginatedAndOnlyVisibleToTheirOwner)
{
  const auto other_user = NewUser();
  ExpectError(history_->Create(user_, ""), ErrorCode::InvalidRequest);
  ExpectError(history_->Create(user_, std::string(257, 'x')), ErrorCode::InvalidRequest);
  const auto first = Value(history_->Create(user_, std::string(256, 'x'))).id;
  const auto second = Value(history_->Create(user_, "Second chat")).id;
  const auto unrelated = Value(history_->Create(other_user, "Other user")).id;

  auto chats = Value(history_->List(user_, 1));
  ASSERT_EQ(chats.items.size(), 1u);
  EXPECT_EQ(chats.items.front().id, second);
  ASSERT_TRUE(chats.next);
  chats = Value(history_->List(user_, 1, chats.next));
  ASSERT_EQ(chats.items.size(), 1u);
  EXPECT_EQ(chats.items.front().id, first);
  EXPECT_FALSE(chats.next);
  ExpectError(history_->List(user_, 0), ErrorCode::InvalidRequest);
  ExpectError(history_->List(user_, 101), ErrorCode::InvalidRequest);

  Value(history_->Rename(user_, first, "New title"));
  EXPECT_EQ(Value(history_->Get(user_, first)).title, "New title");
  ExpectError(history_->Rename(user_, first, ""), ErrorCode::InvalidRequest);
  ExpectError(history_->GetView(user_, unrelated), ErrorCode::NotFound);
  ExpectError(history_->Rename(other_user, first, "Forbidden"), ErrorCode::NotFound);
  ExpectError(history_->ListMessages(other_user, first), ErrorCode::NotFound);
  ExpectError(history_->Remove(other_user, first), ErrorCode::NotFound);
  ExpectError(history_->BeginTurn(other_user, first, "forbidden", "Question", model_), ErrorCode::NotFound);

  const auto turn = Value(history_->BeginTurn(user_, first, "first", "Question", model_));
  const auto generation = Ref(first, turn);
  auto question = generation;
  question.message_id = turn.user_message.id;
  ExpectError(history_->RenewLease(question), ErrorCode::InvalidRequest);
  Value(history_->RenewLease(generation));
  auto page = Value(history_->ListMessages(user_, first, 1));
  ASSERT_EQ(page.items.size(), 1u);
  EXPECT_EQ(page.items.front().id, generation.message_id);
  ASSERT_TRUE(page.next_before);
  page = Value(history_->ListMessages(user_, first, 1, page.next_before));
  ASSERT_EQ(page.items.size(), 1u);
  EXPECT_EQ(page.items.front().id, turn.user_message.id);
  EXPECT_FALSE(page.next_before);
  ExpectError(history_->ListMessages(user_, first, 501), ErrorCode::InvalidRequest);
  ExpectError(history_->Context(user_, first, generation.message_id, 1), ErrorCode::InvalidRequest);
  ExpectError(history_->Context(other_user, first, generation.message_id), ErrorCode::NotFound);
  const auto context = Value(history_->Context(user_, first, generation.message_id, 2));
  ASSERT_EQ(context.size(), 2u);
  EXPECT_EQ(context.front().content, "Question");
  EXPECT_EQ(context.back().role, Role::Assistant);

  Value(history_->Remove(user_, first));
  ExpectError(history_->Get(user_, first), ErrorCode::NotFound);
  ExpectError(history_->Context(user_, first, generation.message_id), ErrorCode::NotFound);
  auto side_rows = Value(mysql_->Acquire());
  EXPECT_EQ(Value(side_rows.Query("SELECT COUNT(*) FROM messages WHERE conversation_id=?", {first}))
                .values.at(0).at(0), "0");
  EXPECT_EQ(Value(side_rows.Query("SELECT COUNT(*) FROM turn_requests WHERE conversation_id=?", {first}))
                .values.at(0).at(0), "0");
  EXPECT_EQ(Value(history_->List(user_)).items.size(), 1u);
}

TEST_F(HistoryIntegration, ReplayedTurnKeepsMessageIdsAndConflictingInputsAreRejected)
{
  const auto conversation = Value(history_->Create(user_, "Turn replay")).id;
  ExpectError(history_->BeginTurn(user_, conversation, "", "Question", model_), ErrorCode::InvalidRequest);
  ExpectError(history_->BeginTurn(user_, conversation, "bad id", "Question", model_), ErrorCode::InvalidRequest);
  ExpectError(history_->BeginTurn(user_, conversation, "request", " \t\r\n", model_), ErrorCode::InvalidRequest);
  ExpectError(history_->BeginTurn(user_, conversation, "request", std::string(80001, 'x'), model_),
              ErrorCode::InvalidRequest);
  ExpectError(history_->BeginTurn(user_, conversation, "request", "Question", model_,
                                  [](const GenerationModel &, const std::string &, bool) { return false; }),
              ErrorCode::AdmissionRejected);
  EXPECT_TRUE(Value(history_->GetView(user_, conversation)).messages.empty());

  const std::string request(80, 'x');
  const std::string question(80000, 'x');
  const auto turn = Value(history_->BeginTurn(user_, conversation, request, question, model_));
  ASSERT_TRUE(turn.created);
  EXPECT_EQ(turn.user_message.content, question);
  EXPECT_EQ(turn.assistant_message.generation_model.provider, model_.provider);
  EXPECT_EQ(turn.assistant_message.generation_model.model, model_.model);
  EXPECT_EQ(turn.assistant_message.generation_model.reasoning_effort, model_.reasoning_effort);
  const auto replayed = Value(history_->BeginTurn(user_, conversation, request, question, model_));
  EXPECT_FALSE(replayed.created);
  EXPECT_EQ(replayed.user_message.id, turn.user_message.id);
  EXPECT_EQ(replayed.assistant_message.id, turn.assistant_message.id);
  ExpectError(history_->BeginTurn(user_, conversation, request, "Changed", model_), ErrorCode::Conflict);
  ExpectError(history_->BeginTurn(user_, conversation, "concurrent", "Second question", model_), ErrorCode::Conflict);

  const auto generation = Ref(conversation, turn);
  ExpectError(history_->Finish(generation, {1, MessageState::Generating, "", "", "", ""}), ErrorCode::InvalidRequest);
  ExpectError(history_->SaveProgress(generation, {1, std::string(4 * 1024 * 1024, 'x'), "extra"}),
              ErrorCode::InvalidRequest);
  Value(history_->Finish(generation, {1, MessageState::Completed, "Saved answer", "Saved thought", "stop", ""}));
  const auto finished_replay = Value(history_->BeginTurn(user_, conversation, request, question, model_));
  EXPECT_FALSE(finished_replay.created);
  EXPECT_EQ(finished_replay.assistant_message.id, generation.message_id);
  EXPECT_EQ(finished_replay.assistant_message.state, MessageState::Completed);
  EXPECT_EQ(finished_replay.assistant_message.content, "Saved answer");
  EXPECT_EQ(finished_replay.assistant_message.reasoning, "Saved thought");
}

TEST_F(HistoryIntegration, NewTurnsAndRenewalsDoNotReadMessageBodies)
{
  const auto id = Value(history_->Create(user_, "Metadata only")).id;
  select_count = message_body_reads = 0;
  const auto first = Value(history_->BeginTurn(user_, id, "first", "Question", model_));
  EXPECT_LE(select_count, 2u);
  EXPECT_EQ(message_body_reads, 0u);
  const auto ref = Ref(id, first);
  Value(history_->Finish(ref, {1, MessageState::Completed, "Answer", std::string(65536, 'r'), "stop", ""}));

  select_count = message_body_reads = 0;
  const auto next = Value(history_->BeginTurn(user_, id, "second", "Next", model_));
  EXPECT_LE(select_count, 3u);
  EXPECT_EQ(message_body_reads, 0u);
  EXPECT_EQ(next.user_message.parent_id, first.assistant_message.id);
  EXPECT_EQ(next.assistant_message.parent_id, next.user_message.id);
  const auto replay = Value(history_->BeginTurn(user_, id, "second", "Next", model_));
  EXPECT_FALSE(replay.created);
  EXPECT_GT(message_body_reads, 0u) << "Replay must exercise the message body read counter";
  for (const auto &pair : {std::pair{&next.user_message, &replay.user_message},
                           std::pair{&next.assistant_message, &replay.assistant_message}})
  {
    const auto &[created, stored] = pair;
    EXPECT_EQ(created->id, stored->id);
    EXPECT_EQ(created->conversation_id, stored->conversation_id);
    EXPECT_EQ(created->parent_id, stored->parent_id);
    EXPECT_EQ(created->role, stored->role);
    EXPECT_EQ(created->state, stored->state);
    EXPECT_EQ(created->content, stored->content);
    EXPECT_EQ(created->created_at, stored->created_at);
    EXPECT_EQ(created->updated_at, stored->updated_at);
    EXPECT_EQ(created->generation_id, stored->generation_id);
    EXPECT_EQ(created->generation_model.model, stored->generation_model.model);
  }

  auto generation = Ref(id, next);
  Value(history_->SaveProgress(generation, {1, "partial", std::string(65536, 'r')}));
  message_body_reads = 0;
  Value(history_->RenewLease(generation));
  generation.generation_id = "SECOND";
  ExpectError(history_->RenewLease(generation), ErrorCode::Conflict);
  EXPECT_EQ(message_body_reads, 0u);
}

TEST_F(HistoryIntegration, ReplyVersionsShareAQuestionAndSwitchToTheirOwnTurns)
{
  const auto conversation = Value(history_->Create(user_, "Reply versions")).id;
  const auto first = Value(history_->BeginTurn(user_, conversation, "first", "Question", model_));
  const auto original = Ref(conversation, first);
  Value(history_->Finish(original, {1, MessageState::Completed, "Original", "", "stop", ""}));
  ExpectError(history_->Regenerate(user_, conversation, first.assistant_message.id, "assistant-id", model_),
              ErrorCode::InvalidRequest);

  const auto regenerated = Value(history_->Regenerate(user_, conversation, first.user_message.id, "regenerate", model_));
  const auto replacement = Ref(conversation, regenerated);
  EXPECT_EQ(regenerated.user_message.id, first.user_message.id);
  EXPECT_NE(replacement.message_id, original.message_id);
  auto current = Value(history_->Get(user_, conversation));
  EXPECT_EQ(current.current_message_id, original.message_id);
  EXPECT_EQ(current.active_message_id, replacement.message_id);
  ExpectError(history_->SelectReply(user_, conversation, original.message_id), ErrorCode::Conflict);

  Value(history_->Finish(replacement, {1, MessageState::Interrupted, "Partial", "", "", "Stopped"}));
  current = Value(history_->Get(user_, conversation));
  EXPECT_EQ(current.current_message_id, original.message_id);
  EXPECT_EQ(current.active_message_id, std::nullopt);
  ExpectError(history_->SelectReply(user_, conversation, first.user_message.id), ErrorCode::InvalidRequest);

  const auto selected = Value(history_->SelectReply(user_, conversation, replacement.message_id));
  EXPECT_EQ(selected.conversation.current_message_id, replacement.message_id);
  ASSERT_EQ(selected.messages.size(), 2u);
  ASSERT_TRUE(selected.messages.back().versions);
  EXPECT_EQ(selected.messages.back().versions->index, 2u);
  EXPECT_EQ(selected.messages.back().versions->total, 2u);
  EXPECT_EQ(selected.messages.back().versions->previous_id, original.message_id);
  EXPECT_FALSE(selected.messages.back().versions->next_id);

  const auto followup = Value(history_->BeginTurn(user_, conversation, "follow-up", "Follow-up", model_));
  const auto followup_generation = Ref(conversation, followup);
  Value(history_->Finish(followup_generation, {1, MessageState::Completed, "Follow-up answer", "", "stop", ""}));
  const auto original_branch = Value(history_->SelectReply(user_, conversation, original.message_id));
  EXPECT_EQ(original_branch.conversation.current_message_id, original.message_id);
  ASSERT_EQ(original_branch.messages.size(), 2u);
  ASSERT_TRUE(original_branch.messages.back().versions);
  EXPECT_EQ(original_branch.messages.back().versions->next_id, replacement.message_id);
  const auto replacement_branch = Value(history_->SelectReply(user_, conversation, replacement.message_id));
  EXPECT_EQ(replacement_branch.conversation.current_message_id, followup_generation.message_id);
  ASSERT_EQ(replacement_branch.messages.size(), 4u);
  EXPECT_EQ(replacement_branch.messages.back().content, "Follow-up answer");
}

TEST_F(HistoryIntegration, LazyViewDefersOnlyFinalizedReasoningAndScopesItToTheOwnedConversation)
{
  const auto id = Value(history_->Create(user_, "Lazy")).id;
  const auto other = Value(history_->Create(user_, "Other")).id;
  const auto turn = Value(history_->BeginTurn(user_, id, "first", "Question", model_));
  const auto ref = Ref(id, turn);
  Value(history_->SaveProgress(ref, {1, "", "思考"}));
  auto lazy = [&](std::string_view token = {}) {
    return Value(history_->GetView(user_, id, token, ReasoningMode::Lazy));
  };
  const auto live = lazy();
  EXPECT_EQ(live.messages.back().reasoning, "思考");
  ExpectError(history_->Reasoning(user_, id, ref.message_id), ErrorCode::NotFound);
  Value(history_->Finish(ref, {2, MessageState::Completed, "Answer", "思考🙂", "stop", ""}));
  const auto done = lazy(live.sync_token);
  ASSERT_EQ(done.retained, 1u);
  ASSERT_EQ(done.messages.size(), 1u);
  EXPECT_TRUE(done.messages.back().reasoning.empty());
  EXPECT_EQ(done.messages.back().deferred_reasoning_bytes, 10u);
  EXPECT_EQ(lazy(done.sync_token).retained, 2u);
  EXPECT_EQ(Value(history_->Reasoning(user_, id, ref.message_id)), "思考🙂");
  ExpectError(history_->Reasoning(user_, other, ref.message_id), ErrorCode::NotFound);
  ExpectError(history_->Reasoning(user_, id, turn.user_message.id), ErrorCode::NotFound);
  ExpectError(history_->Reasoning(NewUser(), id, ref.message_id), ErrorCode::NotFound);

  const auto full = Value(history_->GetView(user_, id, done.sync_token));
  EXPECT_EQ(full.retained, 0u);
  ASSERT_EQ(full.messages.size(), 2u);
  EXPECT_EQ(full.messages.back().reasoning, "思考🙂");
  EXPECT_EQ(lazy(full.sync_token).retained, 0u);
}

TEST_F(HistoryIntegration, SyncReusesOnlyConfirmedPrefixesAcrossProgressAndContinuation)
{
  const auto id = Value(history_->Create(user_, "Incremental")).id;
  const auto first = Value(history_->BeginTurn(user_, id, "first", "Question", model_));
  Value(history_->Finish(Ref(id, first), {1, MessageState::Completed, "Answer", "Thought", "stop", ""}));
  const auto base = Value(history_->GetView(user_, id));
  EXPECT_EQ(base.retained, 0u);
  ASSERT_FALSE(base.sync_token.empty());
  ExpectError(history_->GetView(NewUser(), id, base.sync_token), ErrorCode::NotFound);
  ExpectError(history_->GetView(user_, id, "broken"), ErrorCode::InvalidRequest);
  auto stale = std::string(64, '0') + "." + std::string(64, '0');
  EXPECT_EQ(Value(history_->GetView(user_, id, stale)).messages.size(), 2u);

  const auto second = Value(history_->BeginTurn(user_, id, "second", "Next", model_));
  const auto generation = Ref(id, second);
  const auto pending = Value(history_->GetView(user_, id, base.sync_token));
  EXPECT_EQ(pending.retained, 2u);
  ASSERT_EQ(pending.messages.size(), 2u);
  EXPECT_EQ(pending.messages.front().parent_id, first.assistant_message.id);
  const auto idle = Value(history_->GetView(user_, id, pending.sync_token));
  EXPECT_EQ(idle.retained, 4u);
  EXPECT_TRUE(idle.messages.empty());
  EXPECT_EQ(idle.sync_token, pending.sync_token);
  Value(history_->SaveProgress(generation, {1, "半", "思考"}));
  const auto progress = Value(history_->GetView(user_, id, pending.sync_token));
  EXPECT_EQ(progress.retained, 3u);
  ASSERT_EQ(progress.messages.size(), 1u);
  EXPECT_EQ(progress.messages.back().reasoning, "思考");
  Value(history_->Finish(generation, {2, MessageState::Completed, "半", "思考", "length", ""}));
  const auto cutoff = Value(history_->GetView(user_, id, progress.sync_token));
  EXPECT_EQ(cutoff.retained, 3u);
  ASSERT_EQ(cutoff.messages.size(), 1u);
  EXPECT_TRUE(cutoff.messages.back().CanContinue());
  const auto recheck = Value(history_->GetView(user_, id, cutoff.sync_token));
  EXPECT_EQ(recheck.retained, 3u);
  ASSERT_EQ(recheck.messages.size(), 1u);
  EXPECT_TRUE(recheck.messages.back().CanContinue());
  const auto resumed = Value(history_->Continue(user_, id, generation.message_id, "second", "resume",
                                                [](const Message &) { return true; }));
  Value(history_->Finish(Ref(id, resumed), {1, MessageState::Completed, "半段", "思考", "stop", ""}));
  const auto final = Value(history_->GetView(user_, id, cutoff.sync_token));
  EXPECT_EQ(final.retained, 3u);
  ASSERT_EQ(final.messages.size(), 1u);
  EXPECT_EQ(final.messages.front().content, "半段");
  EXPECT_EQ(final.sync_token, Value(history_->GetView(user_, id)).sync_token);
}

TEST_F(HistoryIntegration, SyncInvalidatesOldBranchesAndChangedAttachmentMetadata)
{
  const auto id = Value(history_->Create(user_, "Branches")).id;
  const auto file = Sql("INSERT INTO chat_attachments(user_id,name,mime_type,size_bytes,storage_key,"
                        "created_at,request_id,content_hash,extracted_text) VALUES(?,'a.png','image/png',1,?,?,'file','hash','')",
                        {user_, crypto::Random(), db::NowMs()}).insert_id;
  const auto first = Value(history_->BeginTurn(user_, id, "first", "", model_, {},
                                               {{file, attachments::Mode::Image}}, true));
  Value(history_->Finish(Ref(id, first), {1, MessageState::Completed, "A", "", "stop", ""}));
  const auto second = Value(history_->BeginTurn(user_, id, "second", "Q", model_));
  Value(history_->Finish(Ref(id, second), {1, MessageState::Completed, "B", "", "stop", ""}));
  const auto base = Value(history_->GetView(user_, id));
  Sql("UPDATE chat_attachments SET extracted_text='image text' WHERE id=?", {file});
  const auto changed = Value(history_->GetView(user_, id, base.sync_token));
  EXPECT_EQ(changed.retained, 0u);
  ASSERT_EQ(changed.messages.size(), 4u);
  ASSERT_EQ(changed.messages.front().attachments.size(), 1u);
  EXPECT_TRUE(changed.messages.front().attachments.front().item.text_available);
  const auto alternative = Value(history_->Regenerate(user_, id, first.user_message.id, "another", model_, {}, true));
  Value(history_->Finish(Ref(id, alternative), {1, MessageState::Completed, "C", "", "stop", ""}));
  const auto branch = Value(history_->GetView(user_, id, changed.sync_token));
  EXPECT_EQ(branch.retained, 0u);
  ASSERT_EQ(branch.messages.size(), 2u);
  EXPECT_EQ(branch.messages.back().content, "C");
  Value(history_->SelectReply(user_, id, first.assistant_message.id));
  const auto restored = Value(history_->GetView(user_, id, changed.sync_token));
  EXPECT_EQ(restored.retained, 0u);
  ASSERT_EQ(restored.messages.size(), 4u);
  ASSERT_TRUE(restored.messages[1].versions);
  EXPECT_EQ(restored.messages[1].versions->total, 2u);
}

TEST_F(HistoryIntegration, AConversationEndingInAQuestionMustRetryThatQuestion)
{
  const auto conversation = Value(history_->Create(user_, "Previous question")).id;
  const auto turn = Value(history_->BeginTurn(user_, conversation, "original", "Question", model_));
  Value(history_->Finish(Ref(conversation, turn), {1, MessageState::Failed, "", "", "", "Upstream failed"}));
  ASSERT_EQ(Sql("UPDATE conversations SET current_message_id=? WHERE id=?",
                {turn.user_message.id, conversation}).affected_rows, 1u);

  ExpectError(history_->BeginTurn(user_, conversation, "next", "New question", model_), ErrorCode::Conflict);
  const auto pending = Value(history_->GetView(user_, conversation));
  ASSERT_EQ(pending.messages.size(), 1u);
  EXPECT_EQ(pending.messages.front().id, turn.user_message.id);
  EXPECT_EQ(pending.conversation.active_message_id, std::nullopt);

  const auto retry = Value(history_->Regenerate(user_, conversation, turn.user_message.id, "retry", model_));
  EXPECT_EQ(retry.user_message.id, turn.user_message.id);
  Value(history_->Finish(Ref(conversation, retry), {1, MessageState::Completed, "Recovered", "", "stop", ""}));
  EXPECT_EQ(Value(history_->Get(user_, conversation)).current_message_id, retry.assistant_message.id);
}

TEST_F(HistoryIntegration, ModelContextKeepsAttachmentOnlyQuestionsAndFollowsTheRequestedBranch)
{
  const auto conversation = Value(history_->Create(user_, "Model input")).id;
  const auto file = Sql("INSERT INTO chat_attachments(user_id,name,mime_type,size_bytes,storage_key,"
                        "created_at,request_id,content_hash,extracted_text) "
                        "VALUES(?,'a.txt','text/plain',1,?,?,'upload','hash','a')",
                        {user_, crypto::Random(), db::NowMs()}).insert_id;
  const auto turn = Value(history_->BeginTurn(user_, conversation, "first", "", model_, {},
                                              {{file, attachments::Mode::Text}}));
  const auto first = Value(history_->ModelContext(user_, conversation, turn.user_message.id));
  ASSERT_EQ(first.size(), 1u);
  EXPECT_TRUE(first.front().has_attachments);
  EXPECT_EQ(first.front().id, turn.user_message.id);
  Value(history_->Finish(Ref(conversation, turn), {1, MessageState::Completed, "original", "thought", "stop", ""}));
  const auto next = Value(history_->BeginTurn(user_, conversation, "next", "follow-up", model_));
  Value(history_->Finish(Ref(conversation, next), {1, MessageState::Completed, "done", "", "stop", ""}));
  const auto alternate = Value(history_->Regenerate(user_, conversation, turn.user_message.id, "retry", model_));
  Value(history_->Finish(Ref(conversation, alternate), {1, MessageState::Completed, "alternate", "", "stop", ""}));

  const auto tip = next.user_message.id;
  const auto input = Value(history_->ModelContext(user_, conversation, tip));
  ASSERT_EQ(input.size(), 3u);
  EXPECT_TRUE(input[0].has_attachments);
  EXPECT_TRUE(input[0].content.empty());
  EXPECT_EQ(input[1].role, Role::Assistant);
  EXPECT_EQ(input[1].content, "original");
  EXPECT_EQ(input[2].id, tip);
  EXPECT_FALSE(input[2].has_attachments);
  EXPECT_EQ(input[2].content, "follow-up");
  ExpectError(history_->ModelContext(NewUser(), conversation, tip), ErrorCode::NotFound);
  EXPECT_EQ(Value(history_->Context(user_, conversation, tip)).at(1).reasoning, "thought");
}

TEST_F(HistoryIntegration, FullContextRetainsLargeRepliesInBranchOrderAndRejectsForeignParents)
{
  const auto conversation = Value(history_->Create(user_, "Large branch")).id;
  const auto other = Value(history_->Create(user_, "Other")).id;
  const auto root = Value(history_->BeginTurn(user_, conversation, "first", "Question", model_));
  auto tip = root.assistant_message.id;
  // The combined reasoning exceeds the adapter's 16 MiB per-result limit.
  for (int i = 0; i < 6; ++i)
  {
    const auto question = Sql("INSERT INTO messages(conversation_id,parent_id,role,state,content,reasoning,created_at,updated_at) "
                              "VALUES(?,?,'user','completed','next','',0,0)", {conversation, tip}).insert_id;
    tip = Sql("INSERT INTO messages(conversation_id,parent_id,role,state,content,reasoning,created_at,updated_at) "
              "VALUES(?,?,'assistant','completed',?,REPEAT('r',3145728),0,0)",
              {conversation, question, std::to_string(i)}).insert_id;
  }
  const auto context = Value(history_->Context(user_, conversation, tip));
  ASSERT_EQ(context.size(), 14u);
  for (int i = 0; i < 6; ++i)
  {
    EXPECT_EQ(context[3 + i * 2].content, std::to_string(i));
    EXPECT_EQ(context[3 + i * 2].reasoning.size(), 3u * 1024 * 1024);
  }
  const auto foreign = Value(history_->BeginTurn(user_, other, "other", "Other question", model_));
  Sql("UPDATE messages SET parent_id=? WHERE id=?", {foreign.user_message.id, tip});
  ExpectError(history_->Context(user_, conversation, tip), ErrorCode::NotFound);
}

TEST_F(HistoryIntegration, ViewDoesNotBlockCompletionOrMixTwoRevisions)
{
  const auto id = Value(history_->Create(user_, "Concurrent completion")).id;
  const auto ref = Ref(id, Value(history_->BeginTurn(user_, id, "first", "Q", model_)));
  Value(history_->SaveProgress(ref, {1, "partial", "thought"}));
  const auto before = Value(history_->GetView(user_, id));
  Sql("SET SESSION TRANSACTION ISOLATION LEVEL READ COMMITTED", {});
  bool committed = false;
  BeforeQuery on_read("SELECT id,conversation_id,parent_id,role,state,content", [&] {
    ASSERT_TRUE(CanLockConversation(id)) << "View still holds the conversation lock";
    Value(history_->Finish(ref, {2, MessageState::Completed, "partial done", "thought", "stop", ""}));
    committed = true;
  });
  const auto during = Value(history_->GetView(user_, id));
  ASSERT_TRUE(committed);
  EXPECT_EQ(during.conversation.active_message_id, ref.message_id);
  EXPECT_EQ(during.sync_token, before.sync_token);
  ASSERT_EQ(during.messages.size(), 2u);
  EXPECT_EQ(during.messages.back().state, MessageState::Generating);
  EXPECT_EQ(during.messages.back().content, "partial");
  const auto after = Value(history_->GetView(user_, id, during.sync_token));
  EXPECT_FALSE(after.conversation.active_message_id);
  EXPECT_EQ(after.retained, 1u);
  ASSERT_EQ(after.messages.size(), 1u);
  EXPECT_EQ(after.messages.back().content, "partial done");
}

TEST_F(HistoryIntegration, IncrementalViewDefersConcurrentAppendToTheNextSync)
{
  const auto id = Value(history_->Create(user_, "Concurrent progress")).id;
  const auto ref = Ref(id, Value(history_->BeginTurn(user_, id, "first", "Q", model_)));
  Value(history_->SaveProgress(ref, {1, "A", "thinking"}));
  const auto before = Value(history_->GetView(user_, id));
  Sql("SET SESSION TRANSACTION ISOLATION LEVEL READ COMMITTED", {});
  bool appended = false;
  BeforeQuery on_path("WITH RECURSIVE chain AS", [&] {
    ASSERT_TRUE(CanLockConversation(id)) << "Incremental sync still holds the conversation lock";
    Value(history_->AppendProgress(ref, {2, 1, 8, "B", " more"}));
    appended = true;
  });
  const auto during = Value(history_->GetView(user_, id, before.sync_token));
  ASSERT_TRUE(appended);
  EXPECT_EQ(during.retained, 2u);
  EXPECT_TRUE(during.messages.empty());
  EXPECT_EQ(during.sync_token, before.sync_token);

  const auto next = Value(history_->GetView(user_, id, during.sync_token));
  EXPECT_EQ(next.retained, 1u);
  ASSERT_EQ(next.messages.size(), 1u);
  EXPECT_EQ(next.messages.back().id, ref.message_id);
  EXPECT_EQ(next.messages.back().sequence, 2u);
  EXPECT_EQ(next.messages.back().content, "AB");
  EXPECT_EQ(next.messages.back().reasoning, "thinking more");
  EXPECT_NE(next.sync_token, during.sync_token);
  EXPECT_EQ(next.sync_token, Value(history_->GetView(user_, id)).sync_token);
}

TEST_F(HistoryIntegration, ViewRechecksExpiredLeaseBeforeInterrupting)
{
  const auto id = Value(history_->Create(user_, "Lease race")).id;
  const auto ref = Ref(id, Value(history_->BeginTurn(user_, id, "first", "Q", model_)));
  Sql("UPDATE conversations SET generation_deadline=1 WHERE id=?", {id});
  bool renewed = false;
  BeforeQuery on_retry("ROLLBACK", [&] {
    Sql("UPDATE conversations SET generation_deadline=? WHERE id=?", {db::NowMs() + 60000, id});
    renewed = true;
  });
  const auto view = Value(history_->GetView(user_, id));
  ASSERT_TRUE(renewed);
  EXPECT_EQ(view.conversation.active_message_id, ref.message_id);
  ASSERT_EQ(view.messages.size(), 2u);
  EXPECT_EQ(view.messages.back().state, MessageState::Generating);
  Sql("UPDATE conversations SET generation_deadline=1 WHERE id=?", {id});
  const auto expired = Value(history_->GetView(user_, id, view.sync_token));
  EXPECT_FALSE(expired.conversation.active_message_id);
  ASSERT_EQ(expired.messages.size(), 1u);
  EXPECT_EQ(expired.messages.back().state, MessageState::Interrupted);
  EXPECT_FALSE(Value(history_->Get(user_, id)).active_message_id);
}

TEST_F(HistoryIntegration, SelectingAReplyFollowsTheNewestEligibleChildAtEachStep)
{
  const auto id = Value(history_->Create(user_, "Branches")).id;
  const auto other = Value(history_->Create(user_, "Other")).id;
  const auto first = Value(history_->BeginTurn(user_, id, "first", "Q", model_));
  Value(history_->Finish(Ref(id, first), {1, MessageState::Completed, "A", "", "stop", ""}));
  const auto root = first.assistant_message.id;
  auto append = [&](ConversationId conversation, MessageId parent, std::string role, std::string state) {
    return Sql("INSERT INTO messages(conversation_id,parent_id,role,state,content,reasoning,created_at,updated_at) "
               "VALUES(?,?,?,?,'branch','',0,0)", {conversation, parent, role, state}).insert_id;
  };
  const auto older = append(id, root, "user", "completed");
  const auto newer = append(id, root, "user", "completed");
  const auto previous = append(id, newer, "assistant", "completed");
  const auto expected = append(id, newer, "assistant", "interrupted");
  append(id, older, "assistant", "completed");
  const auto pending = append(id, newer, "assistant", "generating");
  append(other, newer, "assistant", "completed");
  const auto selected = Value(history_->SelectReply(user_, id, root));
  EXPECT_EQ(selected.conversation.current_message_id, expected);
  ASSERT_EQ(selected.messages.size(), 4u);
  EXPECT_EQ(selected.messages[2].id, newer);
  EXPECT_EQ(selected.messages.back().id, expected);
  ASSERT_TRUE(selected.messages.back().versions);
  EXPECT_EQ(selected.messages.back().versions->total, 2u);
  EXPECT_EQ(selected.messages.back().versions->previous_id, previous);
  EXPECT_FALSE(selected.messages.back().versions->next_id);
  const auto next = append(id, newer, "assistant", "failed");
  const auto changed = Value(history_->GetView(user_, id, selected.sync_token));
  EXPECT_NE(changed.sync_token, selected.sync_token);
  EXPECT_EQ(changed.retained, 3u);
  ASSERT_EQ(changed.messages.size(), 1u);
  const auto &versions = changed.messages.back().versions;
  ASSERT_TRUE(versions);
  EXPECT_EQ(versions->index, 2u);
  EXPECT_EQ(versions->total, 3u);
  EXPECT_EQ(versions->previous_id, previous);
  EXPECT_EQ(versions->next_id, next);
  ExpectError(history_->SelectReply(user_, id, pending), ErrorCode::InvalidRequest);
  ExpectError(history_->SelectReply(user_, other, root), ErrorCode::NotFound);
  ExpectError(history_->SelectReply(NewUser(), id, root), ErrorCode::NotFound);
}

TEST_F(HistoryIntegration, SelectingAReplyRejectsAnOverlongBranchWithoutChangingTheCurrentTip)
{
  const auto conversation = Value(history_->Create(user_, "Long branch")).id;
  const auto first = Value(history_->BeginTurn(user_, conversation, "first", "Question", model_));
  Value(history_->Finish(Ref(conversation, first), {1, MessageState::Completed, "First answer", "", "stop", ""}));

  auto writer = Value(mysql_->Acquire());
  auto append = [&](MessageId parent, std::string_view role) {
    return Value(writer.Execute(
        "INSERT INTO messages(conversation_id,parent_id,role,state,content,reasoning,created_at,updated_at) "
        "VALUES(?,?,?,'completed','long branch','',0,0)",
        {conversation, parent, std::string(role)})).insert_id;
  };
  auto tip = first.assistant_message.id;
  Value(writer.Begin());
  for (int turn = 0; turn < 249; ++turn)
    tip = append(append(tip, "user"), "assistant");
  Value(writer.Commit());
  // 两次返回同一条路径，只有定位末条回复时要走的层数不同。
  select_count = 0;
  const auto selected = Value(history_->SelectReply(user_, conversation, first.assistant_message.id));
  const auto branch_reads = select_count;
  ASSERT_GT(branch_reads, 0u) << "The MySQL query counter must be active";
  EXPECT_LE(branch_reads, 6u);
  ASSERT_EQ(selected.messages.size(), 500u);
  EXPECT_EQ(selected.conversation.current_message_id, tip);
  select_count = 0;
  const auto leaf = Value(history_->SelectReply(user_, conversation, tip));
  EXPECT_EQ(select_count, branch_reads) << "Selecting a branch must not query each descendant separately";
  EXPECT_EQ(selected.sync_token, leaf.sync_token);
  EXPECT_EQ(Value(history_->ModelContext(user_, conversation, selected.messages[199].id)).size(), 200u);
  ExpectError(history_->ModelContext(user_, conversation, selected.messages[200].id), ErrorCode::InvalidRequest);

  Value(writer.Begin());
  append(append(tip, "user"), "assistant");
  Value(writer.Commit());
  ExpectError(history_->SelectReply(user_, conversation, first.assistant_message.id), ErrorCode::InvalidRequest);
  EXPECT_EQ(Value(history_->Get(user_, conversation)).current_message_id, tip);
}

TEST_F(HistoryIntegration, ContinuationRequiresItsParentToBeAUserQuestion)
{
  const auto conversation = Value(history_->Create(user_, "Invalid continuation parent")).id;
  const auto turn = Value(history_->BeginTurn(user_, conversation, "original", "Question", model_));
  const auto original = Ref(conversation, turn);
  Value(history_->Finish(original, {1, MessageState::Interrupted, "partial", "", "", "Stopped"}));
  ASSERT_EQ(Sql("UPDATE messages SET role='assistant' WHERE conversation_id=? AND id=?",
                {conversation, turn.user_message.id}).affected_rows, 1u);

  const auto resume = [&] {
    return history_->Continue(user_, conversation, original.message_id, original.generation_id, "resume",
                              [](const Message &) { return true; });
  };
  ExpectError(resume(), ErrorCode::InvalidRequest);
  ExpectSnapshot(original, 1, MessageState::Interrupted, "partial", "");
  EXPECT_EQ(Value(history_->Get(user_, conversation)).active_message_id, std::nullopt);

  ASSERT_EQ(Sql("UPDATE messages SET role='user' WHERE conversation_id=? AND id=?",
                {conversation, turn.user_message.id}).affected_rows, 1u);
  const auto renewed = Ref(conversation, Value(resume()));
  EXPECT_EQ(renewed.message_id, original.message_id);
  EXPECT_EQ(renewed.generation_id, "resume");
  Value(history_->Finish(renewed, {1, MessageState::Completed, "partial answer", "", "stop", ""}));
}

TEST_F(HistoryIntegration, AReplyWithACyclicDescendantChainCannotBecomeCurrent)
{
  const auto conversation = Value(history_->Create(user_, "Cyclic reply versions")).id;
  const auto first = Value(history_->BeginTurn(user_, conversation, "original", "Question", model_));
  const auto original = Ref(conversation, first);
  Value(history_->Finish(original, {1, MessageState::Completed, "Original", "", "stop", ""}));
  const auto followup = Ref(conversation, Value(history_->BeginTurn(user_, conversation, "next", "Next", model_)));
  Value(history_->Finish(followup, {1, MessageState::Completed, "Next answer", "", "stop", ""}));
  const auto replacement = Ref(conversation,
      Value(history_->Regenerate(user_, conversation, first.user_message.id, "alternate", model_)));
  Value(history_->Finish(replacement, {1, MessageState::Completed, "Alternate", "", "stop", ""}));
  Value(history_->SelectReply(user_, conversation, replacement.message_id));
  ASSERT_EQ(Sql("UPDATE messages SET parent_id=? WHERE conversation_id=? AND id=?",
                {followup.message_id, conversation, original.message_id}).affected_rows, 1u);

  ExpectError(history_->SelectReply(user_, conversation, original.message_id), ErrorCode::InvalidRequest);
  ExpectError(history_->Context(user_, conversation, original.message_id), ErrorCode::InvalidRequest);
  const auto view = Value(history_->GetView(user_, conversation));
  EXPECT_EQ(view.conversation.current_message_id, replacement.message_id);
  ASSERT_EQ(view.messages.size(), 2u);
  EXPECT_EQ(view.messages.back().content, "Alternate");
}

TEST_F(HistoryIntegration, UnadmittedTurnCanBeRestoredAndRetriedWithTheSameRequest)
{
  const auto conversation = Value(history_->Create(user_, "Restore original turn")).id;
  const auto turn = Value(history_->BeginTurn(user_, conversation, "original", "Question", model_));
  const auto generation = Ref(conversation, turn);
  Value(history_->RestoreUnadmittedTurn(generation, turn));
  const auto empty = Value(history_->GetView(user_, conversation));
  EXPECT_TRUE(empty.messages.empty());
  EXPECT_FALSE(empty.conversation.current_message_id);
  EXPECT_FALSE(empty.conversation.active_message_id);

  const auto retried = Value(history_->BeginTurn(user_, conversation, "original", "Question", model_));
  ASSERT_TRUE(retried.created);
  EXPECT_NE(retried.user_message.id, turn.user_message.id);
  EXPECT_NE(retried.assistant_message.id, turn.assistant_message.id);
  const auto retry_generation = Ref(conversation, retried);
  Value(history_->SaveProgress(retry_generation, {1, "Partial", ""}));
  ExpectError(history_->RestoreUnadmittedTurn(retry_generation, retried), ErrorCode::Conflict);
  ExpectSnapshot(retry_generation, 1, MessageState::Generating, "Partial", "");
}

TEST_F(HistoryIntegration, RestoredContinuationReplaysTheOriginalReplyAndReusesItsMessage)
{
  const auto accept_prefix = [](const Message &) { return true; };
  const auto conversation = Value(history_->Create(user_, "Restore continuation")).id;
  const auto original = Ref(conversation, Value(history_->BeginTurn(user_, conversation, "original", "Question", model_)));
  Value(history_->Finish(original, {1, MessageState::Completed, "Prefix", "Reason", "length", ""}));
  ExpectError(history_->Continue(user_, conversation, original.message_id, "wrong-revision", "continue", accept_prefix),
              ErrorCode::ReplyChanged);
  ExpectError(history_->Continue(user_, conversation, original.message_id, original.generation_id, "continue",
                                 [](const Message &) { return false; }), ErrorCode::CannotContinue);
  const auto continuation = Value(history_->Continue(user_, conversation, original.message_id, original.generation_id,
                                                     "continue", accept_prefix));
  const auto generation = Ref(conversation, continuation);
  ExpectError(history_->RestoreUnstartedContinuation(generation, continuation, 1), ErrorCode::ReplyChanged);
  Value(history_->RestoreUnstartedContinuation(generation, continuation, 0, true));
  ExpectSnapshot(original, 1, MessageState::Completed, "Prefix", "Reason");
  EXPECT_FALSE(Value(history_->Get(user_, conversation)).active_message_id);

  const auto retry_admitted = [&] {
    return Value(history_->Continue(user_, conversation, original.message_id, original.generation_id,
                                   "continue", accept_prefix,
        [](const GenerationModel &, const std::string &, bool already_admitted) {
          EXPECT_TRUE(already_admitted);
          return true;
        }));
  };
  const auto retry = retry_admitted();
  EXPECT_TRUE(retry.created);
  Value(history_->RestoreUnstartedContinuation(Ref(conversation, retry), retry, 0, false));
  ExpectSnapshot(original, 1, MessageState::Completed, "Prefix", "Reason");
  const auto final_retry = retry_admitted();
  EXPECT_TRUE(final_retry.created);
  EXPECT_EQ(final_retry.assistant_message.id, original.message_id);
  const auto final_generation = Ref(conversation, final_retry);
  Value(history_->Finish(final_generation, {1, MessageState::Completed, "Prefix suffix", "Reason more", "stop", ""}));
  ExpectSnapshot(final_generation, 1, MessageState::Completed, "Prefix suffix", "Reason more");
  const auto replay = Value(history_->BeginTurn(user_, conversation, "original", "Question", model_));
  EXPECT_FALSE(replay.created);
  EXPECT_EQ(replay.assistant_message.id, original.message_id);
  EXPECT_EQ(replay.assistant_message.content, "Prefix");
  EXPECT_EQ(replay.assistant_message.reasoning, "Reason");
  EXPECT_EQ(replay.assistant_message.finish_reason, "length");
}

TEST_F(HistoryIntegration, RestoringAnUnadmittedRegenerationKeepsTheQuestionAndCurrentReply)
{
  const auto conversation = Value(history_->Create(user_, "Restore regeneration")).id;
  const auto original = Value(history_->BeginTurn(user_, conversation, "original", "Question", model_));
  Value(history_->Finish(Ref(conversation, original), {1, MessageState::Completed, "Original", "", "stop", ""}));
  const auto pending = Value(history_->Regenerate(user_, conversation, original.user_message.id, "regenerate", model_));
  ASSERT_NE(pending.assistant_message.id, original.assistant_message.id);
  EXPECT_EQ(Value(history_->Get(user_, conversation)).active_message_id, pending.assistant_message.id);
  Value(history_->RestoreUnadmittedTurn(Ref(conversation, pending), pending));

  const auto view = Value(history_->GetView(user_, conversation));
  EXPECT_EQ(view.conversation.current_message_id, original.assistant_message.id);
  EXPECT_FALSE(view.conversation.active_message_id);
  ASSERT_EQ(view.messages.size(), 2u);
  EXPECT_EQ(view.messages.front().id, original.user_message.id);
  EXPECT_EQ(view.messages.back().content, "Original");

  const auto retry = Value(history_->Regenerate(user_, conversation, original.user_message.id, "regenerate", model_));
  EXPECT_TRUE(retry.created);
  EXPECT_EQ(retry.user_message.id, original.user_message.id);
  EXPECT_NE(retry.assistant_message.id, pending.assistant_message.id);
}

TEST_F(HistoryIntegration, RollingBackAnUnadmittedContinuationDoesNotConsumeTheRequestId)
{
  const auto conversation = Value(history_->Create(user_, "Unadmitted continuation")).id;
  const auto original = Value(history_->BeginTurn(user_, conversation, "original", "Question", model_));
  const auto revision = Ref(conversation, original);
  Value(history_->Finish(revision, {1, MessageState::Interrupted, "Prefix", "", "", ""}));
  const auto accept_prefix = [](const Message &) { return true; };
  const auto pending = Value(history_->Continue(user_, conversation, revision.message_id, revision.generation_id,
                                               "continue", accept_prefix));
  const auto generation = Ref(conversation, pending);
  Value(history_->RestoreUnadmittedTurn(generation, pending));
  ExpectSnapshot(revision, 1, MessageState::Interrupted, "Prefix", "");
  EXPECT_FALSE(Value(history_->Get(user_, conversation)).active_message_id);

  int admissions = 0;
  const auto retry = Value(history_->Continue(user_, conversation, revision.message_id, revision.generation_id,
                                             "continue", accept_prefix,
      [&](const GenerationModel &, const std::string &, bool already_admitted) {
        ++admissions;
        EXPECT_FALSE(already_admitted);
        return true;
      }));
  EXPECT_EQ(admissions, 1);
  EXPECT_TRUE(retry.created);
  EXPECT_EQ(retry.assistant_message.id, pending.assistant_message.id);
}
} // namespace
