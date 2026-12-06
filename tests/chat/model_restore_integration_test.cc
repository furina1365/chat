#include "chat_test_client.hpp"

#include <gtest/gtest.h>

namespace
{
using namespace chat::test;

void ExpectModel(const Json &message, std::string_view provider = {}, std::string_view model = {},
                 std::string_view effort = {})
{
  if (provider.empty())
  {
    EXPECT_FALSE(message.contains("provider"));
    EXPECT_FALSE(message.contains("model"));
  }
  else
  {
    EXPECT_EQ(message.at("provider"), provider);
    EXPECT_EQ(message.at("model"), model);
  }
  if (effort.empty())
  {
    EXPECT_FALSE(message.contains("reasoning_effort"));
  }
  else
  {
    EXPECT_EQ(message.at("reasoning_effort"), effort);
  }
}

Json Generation(const std::string &conversation, const std::string &provider, const std::string &model,
                Json fields, bool streaming = false)
{
  Json request{{"conversation_id", conversation}, {"request_id", crypto::Random(16)}, {"provider", provider},
               {"model", model}, {"stream", streaming}};
  request.update(fields);
  return request;
}

std::size_t CallCount()
{
  const auto calls = Request("GET", "/fixture/call-count", std::nullopt, {}, FixturePort("CHAT_TEST_MODEL_PORT"));
  if (calls.status != 200)
    throw std::runtime_error("upstream did not return its fixture call count");
  return calls.Json().at("count").get<std::size_t>();
}

class ModelRestore : public testing::Test
{
protected:
  Json MessagePage(const std::string &conversation) const
  { return chat.Get("/api/conversation/messages?conversation_id=" + conversation).at("items"); }

  Json Context(const std::string &conversation, const std::string &message_id) const
  {
    return chat.Get("/api/conversation/context?conversation_id=" + conversation + "&last_message_id=" + message_id)
        .at("items");
  }

  Json Select(const std::string &conversation, const std::string &message_id) const
  {
    return chat.Post("/api/conversation/select", {{"conversation_id", conversation}, {"message_id", message_id}})
        .at("messages");
  }

  static const Json &ById(const Json &messages, const std::string &id)
  {
    const auto match = std::find_if(messages.begin(), messages.end(), [&](const auto &item) {
      return item.at("id") == id;
    });
    if (match == messages.end())
      throw std::runtime_error("missing message " + id);
    return *match;
  }

  ChatClient chat = ChatClient::FromEnvironment();
};

TEST_F(ModelRestore, ChoiceAndEffortSurviveReloadAndBranchSwitchAcrossHistoryEndpoints)
{
  const auto conversation = chat.Conversation("API contract");
  const auto plain = chat.Post("/api/chat", Generation(conversation, "openai", "gpt-alt", {{"content", "hello plain"}}));
  const auto user_id = plain.at("user_message_id").get<std::string>();
  const auto plain_id = plain.at("assistant_message_id").get<std::string>();
  const auto initial = chat.History(conversation).at("messages");
  ASSERT_EQ(initial.size(), 2u);
  ExpectModel(initial.at(0));
  ExpectModel(initial.at(1), "openai", "gpt-alt");
  const auto page = MessagePage(conversation);
  ExpectModel(ById(page, user_id));
  ExpectModel(ById(page, plain_id), "openai", "gpt-alt");
  const auto context = Context(conversation, plain_id);
  ExpectModel(context.at(0));
  ExpectModel(context.at(1), "openai", "gpt-alt");

  const auto regenerate = Generation(conversation, "deepseek", "deepseek-v4-pro",
                                     {{"regenerate_message_id", user_id}, {"reasoning_effort", "max"}});
  const auto max = chat.Post("/api/chat", regenerate);
  const auto max_id = max.at("assistant_message_id").get<std::string>();
  const auto regenerated = chat.History(conversation).at("messages");
  ExpectModel(regenerated.at(0));
  ExpectModel(regenerated.at(1), "deepseek", "deepseek-v4-pro", "max");

  const auto original = Select(conversation, plain_id);
  ExpectModel(original.at(0));
  ExpectModel(original.at(1), "openai", "gpt-alt");
  ExpectModel(Select(conversation, max_id).at(1), "deepseek", "deepseek-v4-pro", "max");

  const auto updated = MessagePage(conversation);
  ExpectModel(ById(updated, user_id));
  ExpectModel(ById(updated, plain_id), "openai", "gpt-alt");
  ExpectModel(ById(updated, max_id), "deepseek", "deepseek-v4-pro", "max");
  ExpectModel(Context(conversation, max_id).at(1), "deepseek", "deepseek-v4-pro", "max");
}

TEST_F(ModelRestore, FailedReplyRetainsTheSelectedModelAndEffort)
{
  const auto conversation = chat.Conversation("Failed reply");
  chat.Post("/api/chat", Generation(conversation, "deepseek", "deepseek-v4-flash",
                                   {{"content", "trigger-fail"}, {"reasoning_effort", "max"}}), 502);
  const auto reply = chat.Latest(conversation);
  EXPECT_EQ(reply.at("state"), "failed");
  ExpectModel(reply, "deepseek", "deepseek-v4-flash", "max");
}

TEST_F(ModelRestore, ActiveAndInterruptedReplyRetainsTheSelectedModelAndEffort)
{
  const auto conversation = chat.Conversation("Generating reply");
  const auto body = Generation(conversation, "deepseek", "deepseek-v4-pro",
                               {{"content", "slow-generate api"}, {"reasoning_effort", "max"}}, true);
  auto stream = chat.Stream(body);
  ASSERT_EQ(stream.Read().first, "meta");
  ASSERT_EQ(stream.Read(), (Event{"delta", {{"text", "working..."}}}));
  const auto generating = chat.Latest(conversation);
  EXPECT_EQ(generating.at("state"), "generating");
  ExpectModel(generating, "deepseek", "deepseek-v4-pro", "max");

  chat.Post("/api/chat/stop", {{"conversation_id", conversation}, {"request_id", body.at("request_id")}});
  const auto release = Request("POST", "/control/release-slow", "{}", {"Content-Type: application/json"},
                               FixturePort("CHAT_TEST_MODEL_PORT"));
  ASSERT_EQ(release.status, 200);
  using namespace std::chrono_literals;
  const auto stopped = chat.Settled(conversation, 5s).at("messages").back();
  EXPECT_EQ(stopped.at("state"), "interrupted");
  ExpectModel(stopped, "deepseek", "deepseek-v4-pro", "max");
}

TEST_F(ModelRestore, LegacyMessagesOmitAllModelFieldsAcrossHistoryEndpoints)
{
  const auto conversation = chat.Conversation("Legacy history");
  const auto result = chat.Post("/api/chat", Generation(conversation, "openai", "gpt-alt",
                                                       {{"content", "legacy question"}}));
  const auto id = result.at("assistant_message_id").get<std::string>();
  const auto changed = Request("POST", "/fixture/legacy-reply", Json{{"message_id", std::stoull(id)}}.dump(),
                               {"Content-Type: application/json"}, FixturePort("CHAT_TEST_MODEL_PORT"));
  ASSERT_EQ(changed.status, 204);

  const auto view = chat.History(conversation).at("messages");
  ExpectModel(view.at(0));
  ExpectModel(view.at(1));
  ExpectModel(Select(conversation, id).at(1));
  for (const auto &item : MessagePage(conversation))
    ExpectModel(item);
  for (const auto &item : Context(conversation, id))
    ExpectModel(item);
}
TEST_F(ModelRestore, ReplaysTheSameRequestAcrossStreamingAndJsonWithoutAnotherUpstreamCall)
{
  const auto conversation = chat.Conversation("replay across modes");
  const auto before = CallCount();
  auto body = Generation(conversation, "openai", "gpt-alt", {{"content", "replay the saved turn"}});
  const auto reply = chat.Post("/api/chat", body);
  ASSERT_EQ(CallCount(), before + 1);
  body["stream"] = true;
  auto stream = chat.Stream(body);
  const auto events = stream.Collect();
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"meta", "delta", "done"}));
  for (const auto *field : {"conversation_id", "user_message_id", "assistant_message_id"})
    EXPECT_EQ(events.front().second.at(field), reply.at(field));
  EXPECT_EQ(events[1].second.at("text"), reply.at("reply"));
  EXPECT_EQ(events.back().second.at("finish_reason"), reply.at("finish_reason"));

  body["stream"] = false;
  EXPECT_EQ(chat.Post("/api/chat", body).at("reply"), reply.at("reply"));
  body["content"] = "different prompt under the same request ID";
  EXPECT_EQ(chat.Post("/api/chat", body, 409).at("code"), "conflict");
  EXPECT_EQ(CallCount(), before + 1);
  EXPECT_EQ(chat.History(conversation).at("messages").size(), 2U);
}

TEST_F(ModelRestore, RejectsRegenerationWithAssistantOrForeignQuestionIds)
{
  const auto first = chat.Conversation("first conversation");
  const auto second = chat.Conversation("second conversation");
  const auto reply = chat.Post("/api/chat", Generation(first, "openai", "gpt-alt", {{"content", "question"}}));
  const auto before = CallCount();
  auto request = Generation(first, "openai", "gpt-alt",
                            {{"regenerate_message_id", reply.at("assistant_message_id")}});
  EXPECT_EQ(chat.Post("/api/chat", request, 400).at("code"), "invalid_request");
  request["conversation_id"] = second;
  request["regenerate_message_id"] = reply.at("user_message_id");
  EXPECT_EQ(chat.Post("/api/chat", request, 404).at("code"), "not_found");
  EXPECT_EQ(CallCount(), before);
  EXPECT_EQ(chat.History(first).at("messages").size(), 2U);
  EXPECT_TRUE(chat.History(second).at("messages").empty());
}

TEST_F(ModelRestore, ListsSavedMessagesWithAnOptionalLimitAndBeforeCursor)
{
  const auto conversation = chat.Conversation("paged message history");
  const std::string question = R"(Question 'literal' \ SELECT 'fixture')";
  const auto generated = chat.Post("/api/chat", Generation(conversation, "openai", "gpt-alt", {{"content", question}}));
  const auto endpoint = "/api/conversation/messages?conversation_id=" + conversation;
  const auto first = chat.Get(endpoint + "&limit=1");
  const auto cursor = first.at("next_before").get<std::string>();
  ASSERT_EQ(first.at("items").size(), 1u);
  EXPECT_EQ(first.at("items").front().at("id"), generated.at("assistant_message_id"));
  EXPECT_EQ(cursor, generated.at("assistant_message_id"));

  const auto prior = chat.Get(endpoint + "&before=" + cursor);
  ASSERT_EQ(prior.at("items").size(), 1u);
  EXPECT_EQ(prior.at("items").front().at("id"), generated.at("user_message_id"));
  EXPECT_EQ(prior.at("items").front().at("content"), question);
  EXPECT_TRUE(prior.at("next_before").is_null());
  const auto complete = chat.Get(endpoint);
  EXPECT_EQ(complete.at("items"), Json::array({prior.at("items").front(), first.at("items").front()}));
  EXPECT_TRUE(complete.at("next_before").is_null());
}

class ContextBoundary : public testing::Test
{
protected:
  Json Generate(const std::string &conversation, const std::string &question, long status = 200) const
  {
    return chat.Post("/api/chat", Generation(conversation, "openai", "gpt-alt", {{"content", question}}), status);
  }

  void ExpectRejected(const std::string &conversation, const std::string &message)
  {
    const auto previous_calls = CallCount();
    const auto error = Generate(conversation, "one more turn", 400);
    EXPECT_EQ(error.at("code"), "invalid_request");
    EXPECT_EQ(error.at("error"), message);
    EXPECT_EQ(CallCount(), previous_calls);
    const auto view = chat.History(conversation);
    EXPECT_TRUE(view.at("conversation").at("active_message_id").is_null());
    EXPECT_EQ(view.at("messages").back().at("state"), "failed");

    const auto fresh = chat.Conversation("new conversation after context limit");
    EXPECT_EQ(Generate(fresh, "new question").at("reply"), "reply[gpt-alt|none]: new question");
  }

  ChatClient chat = ChatClient::FromEnvironment();
};

TEST_F(ContextBoundary, CHAT15_Accepts80000Utf8BytesAndRejectsOneMore)
{
  std::string question;
  for (int index = 0; index < 26666; ++index)
    question += "问";
  question += "ok";
  ASSERT_EQ(question.size(), 80000u);
  const auto conversation = chat.Conversation("UTF-8 message boundary");
  const auto before = CallCount();
  const auto rejected = Generate(conversation, question + "!", 400);
  EXPECT_EQ(rejected.at("code"), "invalid_request");
  EXPECT_EQ(CallCount(), before);
  EXPECT_TRUE(chat.History(conversation).at("messages").empty());

  const auto accepted = Generate(conversation, question);
  EXPECT_TRUE(accepted.at("reply") == "reply[gpt-alt|none]: " + question);
  EXPECT_EQ(CallCount(), before + 1u);
  const auto messages = chat.History(conversation).at("messages");
  ASSERT_EQ(messages.size(), 2u);
  EXPECT_TRUE(messages.front().at("content") == question);
  EXPECT_EQ(messages.back().at("state"), "completed");
}

TEST_F(ContextBoundary, CHAT18_AllowsExactly240KiBOfCumulativeUserText)
{
  const auto conversation = chat.Conversation("user text limit");
  const auto start = CallCount();
  for (char content : {'a', 'b', 'c'})
    Generate(conversation, std::string(80000, content));
  constexpr auto remaining = 240 * 1024 - 3 * 80000;
  Generate(conversation, std::string(remaining, 'd'));
  EXPECT_EQ(CallCount(), start + 4u);
  ExpectRejected(conversation, "对话过长，请新建对话。");
}

TEST_F(ContextBoundary, CHAT18_AllowsExactly4MiBOfCumulativeAssistantText)
{
  const auto conversation = chat.Conversation("assistant text limit");
  const auto first = Generate(conversation, "assistant-boundary-a");
  const auto second = Generate(conversation, "assistant-boundary-b");
  EXPECT_EQ(first.at("reply").get_ref<const std::string &>().size(), 2u * 1024 * 1024);
  EXPECT_EQ(second.at("reply").get_ref<const std::string &>().size(), 2u * 1024 * 1024);
  const auto previous_calls = CallCount();
  EXPECT_EQ(Generate(conversation, "at the assistant limit").at("reply"),
            "reply[gpt-alt|none]: at the assistant limit");
  EXPECT_EQ(CallCount(), previous_calls + 1u);
  ExpectRejected(conversation, "对话过长，请新建对话。");
}

TEST_F(ContextBoundary, CHAT18_AllowsA200MessageBranchAndRejectsTheNextTurn)
{
  const auto conversation = chat.Conversation("branch depth limit");
  auto start = CallCount();
  std::string last_assistant;
  for (int turn = 1; turn <= 100; ++turn)
  {
    const auto reply = Generate(conversation, "turn " + std::to_string(turn));
    last_assistant = reply.at("assistant_message_id").get<std::string>();
  }
  EXPECT_EQ(CallCount(), start + 100u);
  const auto context = chat.Get("/api/conversation/context?conversation_id=" + conversation +
                                "&last_message_id=" + last_assistant);
  EXPECT_EQ(context.at("items").size(), 200u);
  ExpectRejected(conversation, "对话过长，请新建对话继续。");
}
} // namespace
