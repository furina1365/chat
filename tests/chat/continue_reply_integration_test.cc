#include "chat_test_client.hpp"

#include <gtest/gtest.h>

#include <signal.h>

#include <limits>

namespace
{
using namespace chat::test;

constexpr std::size_t text_cap = 4 * 1024 * 1024;

Json ChatRequest(const std::string &conversation, Json fields)
{
  Json result{{"conversation_id", conversation}, {"request_id", crypto::Random(16)}, {"stream", true}};
  result.update(fields);
  return result;
}

Json Question(const std::string &conversation, const std::string &question, Json extra = Json::object())
{
  auto body = ChatRequest(conversation, {{"provider", "deepseek"}, {"model", "deepseek-flash"},
                                        {"content", question}});
  body.update(extra);
  return body;
}

Json Continue(const std::string &conversation, const Json &reply)
{
  return ChatRequest(conversation, {{"continue_message_id", reply.at("id")},
                                    {"continue_from", reply.at("continue_from")}});
}

Json Regenerate(const std::string &conversation, const Json &question_id)
{
  return ChatRequest(conversation, {{"provider", "ordinary"}, {"model", "ordinary-model"},
                                    {"regenerate_message_id", question_id}});
}

Json Select(const ChatClient &chat, const std::string &conversation, const Json &reply_id, long status = 200)
{
  return chat.Post("/api/conversation/select", {{"conversation_id", conversation}, {"message_id", reply_id}},
                   status);
}

const Event &Last(const std::vector<Event> &events)
{
  if (events.empty())
    throw std::runtime_error("expected a nonempty SSE stream");
  return events.back();
}

std::vector<std::string> FirstThree(ChatStream &stream)
{
  return {stream.Read().first, stream.Read().first, stream.Read().first};
}

Json ProviderCalls(const std::string &question)
{
  const auto response = Request("GET", "/fixture/calls?question=" + question, std::nullopt, {},
                                FixturePort("CHAT_TEST_MODEL_PORT"));
  if (response.status != 200)
    throw std::runtime_error("mock model did not return captured requests");
  return response.Json();
}

void Release(const std::string &question, const std::string &phase)
{
  const auto response = Request("POST", "/fixture/gate",
                                Json{{"question", question}, {"phase", phase}}.dump(),
                                { "Content-Type: application/json" }, FixturePort("CHAT_TEST_MODEL_PORT"));
  if (response.status != 204)
    throw std::runtime_error("mock model did not release " + phase);
}

class PausedServer
{
public:
  PausedServer()
  {
    const auto text = RequiredEnvironment("CHAT_TEST_PRIMARY_PID");
    const auto parsed = std::from_chars(text.data(), text.data() + text.size(), pid_);
    if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() || pid_ <= 1)
      throw std::runtime_error("invalid primary fixture server PID");
    raw::CheckSocketCall(kill(pid_, SIGSTOP), "pause the primary fixture server");
  }

  ~PausedServer()
  {
    if (paused_)
      kill(pid_, SIGCONT);
  }

  PausedServer(const PausedServer &) = delete;
  PausedServer &operator=(const PausedServer &) = delete;

  void Resume()
  {
    raw::CheckSocketCall(kill(pid_, SIGCONT), "resume the primary fixture server");
    paused_ = false;
  }

private:
  pid_t pid_ = 0;
  bool paused_ = true;
};

class ContinueReply : public testing::Test
{
protected:
  ChatClient chat = ChatClient::FromEnvironment();

  static std::string Unique(const std::string &scenario)
  { return scenario + ":" + crypto::Random(12); }
};

TEST_F(ContinueReply, ResumesTheSameReplyAndReplaysBothOriginalAndContinuedRequests)
{
  const auto question = Unique("same-reply");
  const auto conversation = chat.Conversation(question);
  const auto first = Question(conversation, question, {{"reasoning_effort", "max"}});
  const auto original = chat.Complete(first);
  ASSERT_EQ(Last(original).first, "done");
  EXPECT_EQ(Last(original).second.at("truncated"), true);
  const auto before = chat.History(conversation).at("messages");
  ASSERT_EQ(before.size(), 2u);
  const auto &user = before.at(0);
  const auto &partial = before.at(1);
  const auto original_replay = chat.Complete(first);

  const auto continued = Continue(conversation, partial);
  const auto events = chat.Complete(continued);
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"meta", "delta", "done"}));
  EXPECT_EQ(events.at(0).second.at("assistant_message_id"), partial.at("id"));
  EXPECT_EQ(events.at(0).second.at("user_message_id"), user.at("id"));
  EXPECT_EQ(events.at(1).second.at("text"), " after");
  const auto after = chat.History(conversation).at("messages");
  ASSERT_EQ(after.size(), 2u);
  EXPECT_EQ(after.at(0), user);
  const auto &saved = after.at(1);
  EXPECT_EQ(saved.at("id"), partial.at("id"));
  EXPECT_EQ(saved.at("content"), "Before after");
  EXPECT_EQ(saved.at("reasoning"), "thought");
  EXPECT_EQ(saved.at("state"), "completed");
  EXPECT_FALSE(partial.at("continue_from").get<std::string>().empty());
  EXPECT_FALSE(saved.contains("continue_from"));

  const auto upstream = ProviderCalls(question).at(1);
  EXPECT_EQ(upstream.at(0), "/beta/chat/completions");
  EXPECT_EQ(upstream.at(1).at("reasoning_effort"), "max");
  EXPECT_EQ(upstream.at(1).at("messages"), (Json::array({
      {{"role", "user"}, {"content", question}},
      {{"role", "assistant"}, {"content", "Before"}, {"prefix", true}},
  })));
  EXPECT_EQ(chat.Complete(first), original_replay);
  const auto replay = chat.Complete(continued);
  EXPECT_EQ(replay.at(0).second.at("snapshot"), true);
  EXPECT_EQ(replay.at(1), (Event{"delta", {{"text", "Before after"}}}));
  EXPECT_EQ(ProviderCalls(question).size(), 2u);

  const auto follow_up = Unique("follow-up");
  chat.Complete(Question(conversation, follow_up));
  const auto context = ProviderCalls(follow_up).at(0).at(1).at("messages");
  EXPECT_EQ(context.at(context.size() - 2), (Json{{"role", "assistant"}, {"content", "Before after"}}));
}

TEST_F(ContinueReply, PreservesLargeCombinedRepliesAsContextForLaterTurns)
{
  const auto question = Unique("large-history");
  const auto conversation = chat.Conversation(question);
  ASSERT_EQ(Last(chat.Complete(Question(conversation, question))).first, "done");
  const auto partial = chat.Latest(conversation);
  ASSERT_EQ(Last(chat.Complete(Continue(conversation, partial))).first, "done");
  const auto saved = chat.Latest(conversation);
  const auto text = std::string(130 * 1024, 'a') + std::string(130 * 1024, 'b');
  EXPECT_EQ(saved.at("id"), partial.at("id"));
  EXPECT_TRUE(saved.at("content") == text);

  const auto follow_up = Unique("follow-up");
  EXPECT_EQ(Last(chat.Complete(Question(conversation, follow_up))).first, "done");
  const auto context = ProviderCalls(follow_up).at(0).at(1).at("messages");
  EXPECT_TRUE(context.at(context.size() - 2) == (Json{{"role", "assistant"}, {"content", text}}));
}

TEST_F(ContinueReply, KeepsTheConfiguredProxyMountWhenSwitchingToThePrefixEndpoint)
{
  const ChatClient mounted(FixturePort("CHAT_TEST_MOUNTED_PORT"), RequiredEnvironment("CHAT_TEST_MOUNTED_COOKIE"));
  const auto question = Unique("mounted-prefix");
  const auto conversation = mounted.Conversation(question);
  ASSERT_EQ(Last(mounted.Complete(Question(conversation, question))).first, "done");
  ASSERT_EQ(Last(mounted.Complete(Continue(conversation, mounted.Latest(conversation)))).first, "done");
  std::vector<std::string> paths;
  for (const auto &call : ProviderCalls(question))
    paths.push_back(call.at(0).get<std::string>());
  EXPECT_EQ(paths, (std::vector<std::string>{"/deepseek/v1/chat/completions", "/deepseek/beta/chat/completions"}));
}

TEST_F(ContinueReply, ExplicitStopRequiresOwnershipAndTerminatesOnlyTheRequestedStream)
{
  const auto question = Unique("disconnect");
  const auto conversation = chat.Conversation(question);
  const auto request = Question(conversation, question);
  const Json stop{{"conversation_id", conversation}, {"request_id", request.at("request_id")}};
  {
    auto stream = chat.Stream(request);
    ASSERT_EQ(FirstThree(stream), (std::vector<std::string>{"meta", "reasoning_delta", "delta"}));
    ChatClient other(FixturePort("CHAT_TEST_PORT"));
    other.Post("/api/chat/stop", stop, 401);
    other.Login();
    other.Post("/api/chat/stop", stop, 404);
    auto bad_id = stop;
    bad_id["request_id"] = crypto::Random(16);
    chat.Post("/api/chat/stop", bad_id, 404);
    chat.Post("/api/chat/stop", stop);
    EXPECT_EQ(stream.Collect(), (std::vector<Event>{{"error", {{"code", "generation_failed"}, {"error", "生成已停止。"}}}}));
  }

  const auto saved = chat.Latest(conversation);
  EXPECT_EQ(saved.at("state"), "interrupted");
  EXPECT_EQ(saved.at("content"), "Before");
  EXPECT_EQ(saved.at("error"), "生成已停止。");
  EXPECT_EQ(ProviderCalls(question).size(), 1u);
  chat.Post("/api/chat/stop", stop, 404);
}

TEST_F(ContinueReply, SendsAThoughtOnlyPrefixWithoutDiscardingStoredWhitespace)
{
  const auto question = Unique("reasoning-whitespace");
  const auto conversation = chat.Conversation(question);
  const auto events = chat.Complete(Question(conversation, question));
  EXPECT_EQ(Last(events).first, "error");
  EXPECT_NE(Last(events).second.at("error").get<std::string>().find("达到生成长度上限"), std::string::npos);
  const auto saved = chat.Latest(conversation);
  EXPECT_EQ(saved.at("state"), "failed");
  EXPECT_EQ(saved.at("finish_reason"), "length");
  EXPECT_EQ(saved.at("reasoning"), "First thought");
  EXPECT_FALSE(saved.at("continue_from").get<std::string>().empty());
  EXPECT_EQ(Last(chat.Complete(Continue(conversation, saved))).first, "done");
  const auto prefix = ProviderCalls(question).at(1).at(1).at("messages").back();
  EXPECT_EQ(prefix, (Json{{"role", "assistant"}, {"prefix", true}, {"content", ""},
                         {"reasoning_content", "First thought"}}));
  EXPECT_EQ(chat.Latest(conversation).at("content"), " \n\t\u3000 最终回答 ");
}

TEST_F(ContinueReply, AdvancesRevisionsAndKeepsEarlierReplayAfterRepeatedCutoffAndFailure)
{
  const auto question = Unique("repeat");
  const auto conversation = chat.Conversation(question);
  chat.Complete(Question(conversation, question));
  const auto partial = chat.Latest(conversation);
  const auto first = Continue(conversation, partial);
  EXPECT_EQ(Last(chat.Complete(first)).second.at("finish_reason"), "length");
  const auto saved = chat.Latest(conversation);
  EXPECT_EQ(saved.at("id"), partial.at("id"));
  EXPECT_EQ(saved.at("content"), "Before again");
  EXPECT_NE(saved.at("continue_from"), partial.at("continue_from"));
  EXPECT_EQ(chat.Post("/api/chat", Continue(conversation, partial), 409).at("reason"), "reply_changed");
  const auto failed = Continue(conversation, saved);
  EXPECT_EQ(Last(chat.Complete(failed)).first, "error");
  const auto after_failure = chat.Latest(conversation);
  EXPECT_EQ(after_failure.at("content"), saved.at("content"));
  EXPECT_EQ(after_failure.at("state"), "failed");
  EXPECT_EQ(chat.Post("/api/chat", failed, 409).at("reason"), "request_already_recorded");
  EXPECT_EQ(Last(chat.Complete(Continue(conversation, after_failure))).first, "done");
  const auto replay = chat.Complete(first);
  EXPECT_EQ(replay.at(0).second.at("snapshot"), true);
  EXPECT_EQ(replay.at(1), (Event{"delta", {{"text", "Before again"}}}));
  EXPECT_EQ(Last(replay).second.at("truncated"), true);
  chat.Post("/api/chat", failed, 409);
  EXPECT_EQ(chat.Latest(conversation).at("content"), "Before again after");
  EXPECT_EQ(ProviderCalls(question).size(), 4u);
}

TEST_F(ContinueReply, PersistsTheFirstNewDeltaAndResumesAfterTheClientDisconnects)
{
  const auto question = Unique("disconnect");
  const auto conversation = chat.Conversation(question);
  {
    auto stream = chat.Stream(Question(conversation, question));
    ASSERT_EQ(FirstThree(stream), (std::vector<std::string>{"meta", "reasoning_delta", "delta"}));
  }
  const auto partial = chat.Settled(conversation).at("messages").back();
  EXPECT_EQ(partial.at("state"), "interrupted");
  EXPECT_EQ(partial.at("content"), "Before");
  EXPECT_EQ(partial.at("error"), "客户端连接已断开，生成已中断。");
  const auto first = Continue(conversation, partial);
  {
    auto stream = chat.Stream(first);
    EXPECT_EQ(stream.Read().second.at("assistant_message_id"), partial.at("id"));
    EXPECT_EQ(stream.Read(), (Event{"delta", {{"text", " joined"}}}));
    const auto during = chat.Latest(conversation);
    EXPECT_EQ(during.at("state"), "generating");
    EXPECT_EQ(during.at("content"), "Before joined");
    chat.Post("/api/chat", first, 409);
    chat.Post("/api/chat", Continue(conversation, partial), 409);
    Select(chat, conversation, partial.at("id"), 409);
  }
  const auto stopped = chat.Settled(conversation).at("messages").back();
  EXPECT_EQ(stopped.at("id"), partial.at("id"));
  EXPECT_EQ(stopped.at("content"), "Before joined");
  EXPECT_EQ(stopped.at("state"), "interrupted");
  chat.Post("/api/chat", first, 409);
  chat.Complete(Continue(conversation, stopped));
  EXPECT_EQ(chat.Latest(conversation).at("content"), "Before joined after");
  EXPECT_EQ(ProviderCalls(question).size(), 3u);
}

TEST_F(ContinueReply, ReselectsAnInterruptedVersionWithoutChangingItsSibling)
{
  const auto question = Unique("upstream-close");
  const auto conversation = chat.Conversation(question);
  const auto other_conversation = chat.Conversation("unrelated");
  const auto first = Question(conversation, question);
  EXPECT_EQ(Last(chat.Complete(first)).first, "error");
  const auto original = chat.History(conversation).at("messages");
  ASSERT_EQ(original.size(), 2u);
  const auto &user = original.at(0);
  const auto &partial = original.at(1);
  chat.Post("/api/chat", Continue(other_conversation, partial), 404);
  chat.Post("/api/chat", ChatRequest(conversation, {{"continue_message_id", user.at("id")},
                                                    {"continue_from", partial.at("continue_from")}}), 409);

  const auto regenerate = Regenerate(conversation, user.at("id"));
  EXPECT_EQ(Last(chat.Complete(regenerate)).first, "done");
  const auto sibling = chat.Latest(conversation);
  chat.Post("/api/chat", Continue(conversation, partial), 409);
  EXPECT_EQ(chat.Latest(conversation), sibling);
  EXPECT_NE(sibling.at("id"), partial.at("id"));
  const auto unsupported = ChatRequest(conversation, {{"continue_message_id", sibling.at("id")},
                                                      {"continue_from", regenerate.at("request_id")}});
  EXPECT_EQ(chat.Post("/api/chat", unsupported, 400).at("reason"), "cannot_continue");
  EXPECT_FALSE(sibling.contains("continue_from"));

  const auto reselected = Select(chat, conversation, partial.at("id")).at("messages").back();
  EXPECT_EQ(reselected.at("id"), partial.at("id"));
  EXPECT_EQ(reselected.at("continue_from"), partial.at("continue_from"));
  EXPECT_EQ(Last(chat.Complete(Continue(conversation, reselected))).first, "done");
  EXPECT_EQ(chat.Latest(conversation).at("content"), "Before after");
  chat.Post("/api/chat", first, 409);
  Select(chat, conversation, sibling.at("id"));
  EXPECT_EQ(chat.Latest(conversation).at("content"), sibling.at("content"));
}

TEST_F(ContinueReply, StopsExactlyAtTheCombinedContentAndReasoningLimit)
{
  const auto question = Unique("accumulated-limit");
  const auto conversation = chat.Conversation(question);
  EXPECT_EQ(Last(chat.Complete(Question(conversation, question))).second.at("truncated"), true);
  const auto partial = chat.Latest(conversation);
  const auto events = chat.Complete(Continue(conversation, partial));
  EXPECT_EQ(EventNames(events), (std::vector<std::string>{"meta", "reasoning_delta", "delta", "error"}));
  EXPECT_NE(Last(events).second.at("error").get<std::string>().find("大小限制"), std::string::npos);
  const auto saved = chat.Latest(conversation);
  EXPECT_EQ(saved.at("id"), partial.at("id"));
  EXPECT_EQ(saved.at("content"), "Beforeabcdef");
  EXPECT_EQ(saved.at("content").get_ref<const std::string &>().size() +
            saved.at("reasoning").get_ref<const std::string &>().size(), text_cap);
  EXPECT_FALSE(saved.contains("continue_from"));
}

TEST_F(ContinueReply, AppendsThoughtAndBodyToTheSameSavedReasoningOnlyReply)
{
  const auto question = Unique("reasoning-only");
  const auto conversation = chat.Conversation(question);
  const auto original = chat.Complete(Question(conversation, question, {{"reasoning_effort", "max"}}));
  EXPECT_EQ(Last(original).first, "error");
  EXPECT_NE(Last(original).second.at("error").get<std::string>().find("长度"), std::string::npos);
  const auto before = chat.History(conversation).at("messages");
  ASSERT_EQ(before.size(), 2u);
  const auto &user = before.at(0);
  const auto &partial = before.at(1);
  EXPECT_EQ(partial.at("content"), "");
  EXPECT_EQ(partial.at("reasoning"), "First thought");
  EXPECT_EQ(partial.at("finish_reason"), "length");
  EXPECT_FALSE(partial.at("continue_from").get<std::string>().empty());

  const auto events = chat.Complete(Continue(conversation, partial));
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"meta", "reasoning_delta", "delta", "done"}));
  EXPECT_EQ(events.at(0).second.at("assistant_message_id"), partial.at("id"));
  EXPECT_EQ(events.at(0).second.at("user_message_id"), user.at("id"));
  EXPECT_EQ(events.at(1).second.at("text"), " followed by more thought");
  const auto after = chat.History(conversation).at("messages");
  ASSERT_EQ(after.size(), 2u);
  EXPECT_EQ(after.at(0), user);
  const auto &saved = after.at(1);
  EXPECT_EQ(saved.at("id"), partial.at("id"));
  EXPECT_EQ(saved.at("state"), "completed");
  EXPECT_EQ(saved.at("finish_reason"), "stop");
  EXPECT_EQ(saved.at("content"), "The answer");
  EXPECT_EQ(saved.at("reasoning"), "First thought followed by more thought");
  EXPECT_FALSE(saved.contains("continue_from"));

  const auto upstream = ProviderCalls(question).at(1);
  EXPECT_EQ(upstream.at(0), "/beta/chat/completions");
  EXPECT_EQ(upstream.at(1).at("reasoning_effort"), "max");
  EXPECT_EQ(upstream.at(1).at("thinking"), (Json{{"type", "enabled"}}));
  EXPECT_EQ(upstream.at(1).at("messages"), (Json::array({
      {{"role", "user"}, {"content", question}},
      {{"role", "assistant"}, {"content", ""}, {"prefix", true}, {"reasoning_content", "First thought"}},
  })));
}

TEST_F(ContinueReply, RemovesContinuationAfterExplicitPrefixRejectionAndAllowsRegeneration)
{
  const auto question = Unique("reasoning-rejected");
  const auto conversation = chat.Conversation(question);
  chat.Complete(Question(conversation, question));
  const auto messages = chat.History(conversation).at("messages");
  ASSERT_EQ(messages.size(), 2u);
  const auto &user = messages.at(0);
  const auto &partial = messages.at(1);
  const auto failed = Continue(conversation, partial);
  const auto terminal = Last(chat.Complete(failed));
  EXPECT_EQ(terminal.first, "error");
  EXPECT_EQ(terminal.second.at("code"), "reasoning_prefix_unsupported");
  const auto rejected = chat.Latest(conversation);
  EXPECT_EQ(rejected.at("id"), partial.at("id"));
  EXPECT_EQ(rejected.at("content"), "");
  EXPECT_EQ(rejected.at("reasoning"), "First thought");
  EXPECT_EQ(rejected.at("finish_reason"), "length");
  EXPECT_EQ(rejected.at("state"), "failed");
  EXPECT_NE(rejected.at("error").get<std::string>().find(partial.at("error").get<std::string>()), std::string::npos);
  EXPECT_FALSE(rejected.contains("continue_from"));
  chat.Post("/api/chat", ChatRequest(conversation, {{"continue_message_id", rejected.at("id")},
                                                    {"continue_from", failed.at("request_id")}}), 400);

  EXPECT_EQ(Last(chat.Complete(Regenerate(conversation, user.at("id")))).first, "done");
  EXPECT_EQ(chat.Latest(conversation).at("content"), "sibling");
  EXPECT_EQ(ProviderCalls(question).size(), 3u);
  const auto selected = Select(chat, conversation, rejected.at("id")).at("messages").back();
  EXPECT_EQ(selected.at("reasoning"), rejected.at("reasoning"));
  EXPECT_FALSE(selected.contains("continue_from"));
}

TEST_F(ContinueReply, ResumesAnInterruptedThoughtOnlyReplyInPlace)
{
  const auto question = Unique("reasoning-interrupted");
  const auto conversation = chat.Conversation(question);
  Json reply_id;
  {
    auto stream = chat.Stream(Question(conversation, question));
    reply_id = stream.Read().second.at("assistant_message_id");
    EXPECT_EQ(stream.Read(), (Event{"reasoning_delta", {{"text", "First thought"}}}));
  }
  const auto partial = chat.Settled(conversation).at("messages").back();
  EXPECT_EQ(partial.at("id"), reply_id);
  EXPECT_EQ(partial.at("state"), "interrupted");
  EXPECT_EQ(partial.at("reasoning"), "First thought");
  EXPECT_EQ(partial.at("content"), "");
  EXPECT_FALSE(partial.at("continue_from").get<std::string>().empty());
  EXPECT_EQ(Last(chat.Complete(Continue(conversation, partial))).first, "done");
  EXPECT_EQ(chat.Latest(conversation).at("id"), reply_id);
}

TEST_F(ContinueReply, KeepsAResumableRevisionAfterTransientReasoningPrefixErrors)
{
  const auto question = Unique("reasoning-retry");
  const auto conversation = chat.Conversation(question);
  chat.Complete(Question(conversation, question));
  auto partial = chat.Latest(conversation);
  for (int attempt = 0; attempt < 2; ++attempt)
  {
    SCOPED_TRACE(attempt);
    const auto last = Last(chat.Complete(Continue(conversation, partial)));
    EXPECT_EQ(last.first, "error");
    EXPECT_EQ(last.second.at("code"), "generation_failed");
    auto saved = chat.Latest(conversation);
    EXPECT_EQ(saved.at("id"), partial.at("id"));
    EXPECT_EQ(saved.at("reasoning"), "First thought");
    EXPECT_EQ(saved.at("content"), "");
    EXPECT_EQ(saved.at("finish_reason"), "length");
    EXPECT_EQ(saved.at("state"), "failed");
    EXPECT_FALSE(saved.at("continue_from").get<std::string>().empty());
    EXPECT_NE(saved.at("continue_from"), partial.at("continue_from"));
    partial = std::move(saved);
  }
  EXPECT_EQ(Last(chat.Complete(Continue(conversation, partial))).first, "done");
  const auto saved = chat.Latest(conversation);
  EXPECT_EQ(saved.at("content"), "The answer");
  EXPECT_EQ(saved.at("reasoning"), "First thought followed by more thought");
  EXPECT_EQ(ProviderCalls(question).size(), 4u);
}

TEST_F(ContinueReply, OffersRegenerationButNoReasoningPrefixOnAnUnsupportedModel)
{
  const auto question = Unique("reasoning-model-unsupported");
  const auto conversation = chat.Conversation(question);
  const auto initial = Question(conversation, question, {{"provider", "ordinary"}, {"model", "ordinary-model"}});
  chat.Complete(initial);
  const auto messages = chat.History(conversation).at("messages");
  ASSERT_EQ(messages.size(), 2u);
  const auto &user = messages.at(0);
  const auto &saved = messages.at(1);
  EXPECT_EQ(saved.at("reasoning"), "First thought");
  EXPECT_EQ(saved.at("content"), "");
  EXPECT_EQ(saved.at("finish_reason"), "length");
  EXPECT_FALSE(saved.contains("continue_from"));
  chat.Post("/api/chat", ChatRequest(conversation, {{"continue_message_id", saved.at("id")},
                                                    {"continue_from", initial.at("request_id")}}), 400);
  EXPECT_EQ(Last(chat.Complete(Regenerate(conversation, user.at("id")))).first, "done");
  EXPECT_EQ(chat.Latest(conversation).at("content"), "sibling");
  EXPECT_EQ(ProviderCalls(question).size(), 2u);
}

TEST_F(ContinueReply, RejectsAStaleWritersDeltaAfterAnotherServerReopensTheReply)
{
  ChatClient primary(FixturePort("CHAT_TEST_PORT"));
  ChatClient second(FixturePort("CHAT_TEST_SECOND_PORT"));
  const auto question = Unique("stale");
  const auto username = "continue_" + crypto::Random(6);
  const std::string password = "isolated previous writer fixture";
  primary.Post("/api/auth/register", {{"username", username}, {"password", password}}, 201);
  primary.Login(username, password);
  second.Login(username, password);
  const auto conversation = primary.Conversation(question);

  {
    auto old = primary.Stream(Question(conversation, question));
    ASSERT_EQ(FirstThree(old), (std::vector<std::string>{"meta", "reasoning_delta", "delta"}));
    PausedServer paused;
    const auto partial = second.Settled(conversation).at("messages").back();
    EXPECT_EQ(partial.at("state"), "interrupted");
    EXPECT_EQ(partial.at("content"), "Before");

    auto current = second.Stream(Continue(conversation, partial));
    EXPECT_EQ(current.Read().second.at("assistant_message_id"), partial.at("id"));
    EXPECT_EQ(current.Read(), (Event{"delta", {{"text", " fresh"}}}));
    Release(question, "release-old");
    paused.Resume();
    const auto stale = old.Collect();
    EXPECT_EQ(Last(stale).first, "error");
    EXPECT_TRUE(std::none_of(stale.begin(), stale.end(), [](const auto &event) { return event.first == "delta"; }));
    const auto generating = second.Latest(conversation);
    EXPECT_EQ(generating.at("state"), "generating");
    EXPECT_EQ(generating.at("content"), "Before fresh");
    Release(question, "finish-new");
    EXPECT_EQ(current.Read().first, "done");
  }

  const auto messages = second.History(conversation).at("messages");
  ASSERT_EQ(messages.size(), 2u);
  EXPECT_EQ(messages.back().at("content"), "Before fresh");
  EXPECT_EQ(messages.back().at("state"), "completed");
  EXPECT_EQ(primary.History(conversation).at("messages"), messages);
  EXPECT_EQ(ProviderCalls(question).size(), 2u);
}
} // namespace
