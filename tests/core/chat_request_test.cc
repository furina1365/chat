#include "generation/src/ModelRequest.hpp"
#include "core/src/ChatRequest.hpp"
#include "ai/ModelManager.hpp"
#include "common/AssistantText.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace
{
using generation::detail::BuildModelRequest;
using chat::detail::ConversationView;
using chat::detail::IsContinuingChat;
using generation::CanContinue;
using chat::detail::ReadCommand;
using Json = nlohmann::json;

TEST(ChatRequest, RequiresExactlyOneActionAndAContinuationRevision)
{
  EXPECT_FALSE(IsContinuingChat(Json{{"content", "question"}}));
  EXPECT_FALSE(IsContinuingChat(Json{{"regenerate_message_id", "15"}}));
  EXPECT_TRUE(IsContinuingChat(Json{{"continue_message_id", "15"}, {"continue_from", "revision"}}));

  for (const auto &body : {
      Json::object(), Json{{"continue_from", "revision"}}, Json{{"continue_message_id", "15"}},
      Json{{"content", "question"}, {"continue_from", "revision"}},
      Json{{"content", "question"}, {"regenerate_message_id", "15"}},
      Json{{"regenerate_message_id", "15"}, {"continue_message_id", "16"}, {"continue_from", "revision"}},
  })
  {
    SCOPED_TRACE(body.dump());
    EXPECT_THROW(IsContinuingChat(body), std::invalid_argument);
  }
}

TEST(ChatRequest, ParsesExactlyOneTypedCommandWithoutLoadingModelConfiguration)
{
  const Json base{{"conversation_id", "42"}, {"request_id", "r1"}};
  auto body = base;
  body.update({{"provider", "provider"}, {"model", "model"}, {"content", "hello"},
               {"attachments", Json::array({{{"id", "9"}, {"mode", "text"}}})}});
  const auto command = ReadCommand(body);
  EXPECT_EQ(command.conversation, 42u);
  EXPECT_EQ(command.request_id, "r1");
  const auto &send = std::get<generation::Send>(command.action);
  EXPECT_EQ(send.content, "hello");
  ASSERT_TRUE(send.attachments);
  ASSERT_EQ(send.attachments->size(), 1u);
  EXPECT_EQ(send.attachments->front().id, 9u);
  EXPECT_EQ(send.model.Resolve(true).reasoning_effort, "high");
  EXPECT_EQ(send.model.Resolve(false).reasoning_effort, "");

  body.erase("attachments");
  EXPECT_FALSE(std::get<generation::Send>(ReadCommand(body).action).attachments);
  body.erase("content");
  body["regenerate_message_id"] = "19";
  for (const char *effort : {"high", "max"})
  {
    body["reasoning_effort"] = effort;
    const auto retry = std::get<generation::Regenerate>(ReadCommand(body).action);
    EXPECT_EQ(retry.question, 19u);
    EXPECT_EQ(retry.model.Resolve(true).reasoning_effort, effort);
    EXPECT_THROW(retry.model.Resolve(false), std::invalid_argument);
  }
  for (const char *effort : {"low", ""})
  {
    body["reasoning_effort"] = effort;
    EXPECT_THROW(std::get<generation::Regenerate>(ReadCommand(body).action).model.Resolve(true),
                 std::invalid_argument);
  }
  body["reasoning_effort"] = nullptr;
  EXPECT_THROW(ReadCommand(body), Json::type_error);

  body = base;
  body.update({{"continue_message_id", "20"}, {"continue_from", "v2"}});
  const auto resume = std::get<generation::Continue>(ReadCommand(body).action);
  EXPECT_EQ(resume.answer, 20u);
  EXPECT_EQ(resume.revision, "v2");
  body["provider"] = "other";
  EXPECT_THROW(ReadCommand(body), std::invalid_argument);
}

history::Message Message(history::Role role, std::string text)
{
  history::Message message;
  message.role = role;
  message.content = std::move(text);
  return message;
}

history::ModelMessage Input(history::Role role, std::string text)
{
  return {0, role, std::move(text), false};
}

TEST(ChatRequest, SendsTheContinuationPrefixButOmitsPriorFailedQuestions)
{
  auto assistant = Message(history::Role::Assistant, "unfinished answer");
  assistant.reasoning = "unfinished thought";
  assistant.generation_model.reasoning_effort = "max";
  const auto request = BuildModelRequest(assistant, true, {
    Input(history::Role::Assistant, "\t"),
    Input(history::Role::User, "question"),
    Input(history::Role::Assistant, "answer"),
    Input(history::Role::User, "failed question"),
    Input(history::Role::Assistant, u8" \u3000"),
    Input(history::Role::User, "next question"),
  });
  ASSERT_TRUE(request.prefix);
  EXPECT_EQ(request.prefix->content, "unfinished answer");
  EXPECT_EQ(request.prefix->reasoning, "unfinished thought");
  EXPECT_EQ(request.reasoning_effort, ai::ReasoningEffort::Max);
  ASSERT_EQ(request.messages.size(), 3U);
  EXPECT_EQ(request.messages[0].role, ai::Role::User);
  EXPECT_EQ(request.messages[0].content, "question");
  EXPECT_EQ(request.messages[1].role, ai::Role::Assistant);
  EXPECT_EQ(request.messages[1].content, "answer");
  EXPECT_EQ(request.messages[2].role, ai::Role::User);
  EXPECT_EQ(request.messages[2].content, "next question");

  assistant.generation_model.reasoning_effort = "high";
  const auto new_turn = BuildModelRequest(assistant, false, {});
  EXPECT_FALSE(new_turn.prefix);
  EXPECT_EQ(new_turn.reasoning_effort, ai::ReasoningEffort::High);
  EXPECT_TRUE(new_turn.messages.empty());
  EXPECT_FALSE(BuildModelRequest({}, false, {}).reasoning_effort);
}

TEST(ChatRequest, EnforcesSeparateAggregateUserAndAssistantByteLimits)
{
  auto user = Input(history::Role::User, std::string(240 * 1024 - 1, 'u'));
  auto assistant = Input(history::Role::Assistant, std::string(chat::kMaxAssistantTextBytes - 1, 'a'));
  const auto last_user = Input(history::Role::User, "x");
  const auto last_assistant = Input(history::Role::Assistant, "y");
  EXPECT_EQ(BuildModelRequest({}, false, {user, assistant, last_user, last_assistant}).messages.size(), 4U);
  user.content.push_back('a');
  EXPECT_THROW(BuildModelRequest({}, false, {user, last_user}), history::Error);
  assistant.content.push_back('u');
  EXPECT_THROW(BuildModelRequest({}, false, {assistant, last_assistant}), history::Error);
}

TEST(ChatRequest, CountsAttachmentBodyAgainstTheTextContextAndRetainsOnlyCurrentImages)
{
  const attachments::Attached text{{31, "example.txt", "text/plain", 6, true}, attachments::Mode::Text};
  const attachments::Attached image{{32, "example.png", "image/png", 3, false}, attachments::Mode::Image};
  const history::ModelMessage original{4, history::Role::User, "", true};
  const history::ModelMessage question{5, history::Role::User, "看图", true};
  auto answer = Message(history::Role::Assistant, "");
  answer.parent_id = question.id;
  const auto request = BuildModelRequest(answer, false, {original, question}, {{text, "正文"}, {image, "abc"}});
  ASSERT_EQ(request.messages.size(), 2U);
  EXPECT_TRUE(request.messages.front().images.empty());
  EXPECT_FALSE(request.messages.front().content.empty());
  EXPECT_NE(request.messages.back().content.find("正文"), std::string::npos);
  ASSERT_EQ(request.messages.back().images.size(), 1U);
  EXPECT_EQ(request.messages.back().images.front().DataUrl(), "data:image/png;base64,YWJj");

  const auto long_message = Input(history::Role::User, std::string(240 * 1024 - 8, 'x'));
  EXPECT_THROW(BuildModelRequest(answer, false, {long_message, question}, {{text, "正文"}}), history::Error);
}

class ChatRequestModels : public testing::Test
{
protected:
  void SetUp() override
  {
    auto pattern = (std::filesystem::temp_directory_path() / "chat-request-models-XXXXXX").string();
    ASSERT_NE(mkdtemp(pattern.data()), nullptr);
    directory_ = pattern;
    config_ = directory_ / "models.json";
    std::ofstream file(config_);
    file << R"({"models":[
      {"provider":"deepseek","model":"deepseek-v4-flash","api":"openai-completions","base_url":"https://example.test","api_key":"configuration-secret"},
      {"provider":"deepseek","model":"deepseek-v4-pro","api":"openai-completions","base_url":"https://example.test","api_key":"configuration-secret"},
      {"provider":"other","model":"messages","api":"anthropic-messages","base_url":"https://example.test","api_key":"configuration-secret"}
    ]})";
    ASSERT_TRUE(file.good());
  }

  void TearDown() override
  {
    if (!directory_.empty())
      std::filesystem::remove_all(directory_);
  }

  std::filesystem::path directory_, config_;
};

TEST_F(ChatRequestModels, ExposesContinuationOnlyForAnIdleConversationWithASupportedLastReply)
{
  const ai::ModelManager models(config_.string());
  history::ConversationView view;
  EXPECT_EQ(ConversationView(view, models).at("messages"), Json::array());

  auto reply = Message(history::Role::Assistant, "partial answer");
  reply.id = 2;
  reply.state = history::MessageState::Interrupted;
  reply.generation_id = "revision";
  reply.generation_model = {"deepseek", "deepseek-v4-pro", "high"};
  view.messages = {Message(history::Role::User, "question"), reply};
  ASSERT_TRUE(CanContinue(models, reply));
  auto rendered = ConversationView(view, models);
  EXPECT_FALSE(rendered.at("messages").front().contains("continue_from"));
  EXPECT_EQ(rendered.at("messages").back().at("continue_from"), "revision");

  view.conversation.active_message_id = reply.id;
  EXPECT_FALSE(ConversationView(view, models).at("messages").back().contains("continue_from"));
  view.conversation.active_message_id.reset();

  auto &last = view.messages.back();
  last.state = history::MessageState::Completed;
  last.finish_reason = "stop";
  EXPECT_FALSE(ConversationView(view, models).at("messages").back().contains("continue_from"));

  last.state = history::MessageState::Interrupted;
  last.content = u8"\u00a0";
  last.reasoning = "partial thought";
  EXPECT_FALSE(CanContinue(models, last));
  EXPECT_FALSE(ConversationView(view, models).at("messages").back().contains("continue_from"));
  last.generation_model.model = "deepseek-v4-flash";
  ASSERT_TRUE(CanContinue(models, last));
  EXPECT_EQ(ConversationView(view, models).at("messages").back().at("continue_from"), "revision");
  last.content = "partial answer";
  last.generation_model = {"other", "messages", ""};
  EXPECT_FALSE(CanContinue(models, last));
  last.generation_model.model = "unknown";
  EXPECT_FALSE(CanContinue(models, last));
}
} // namespace
