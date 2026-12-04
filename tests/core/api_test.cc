#include "core/src/HttpSupport.hpp"

#include <gtest/gtest.h>

#include <limits>

namespace
{
using namespace chat::detail;

TEST(ApiInput, ParsesOnlyDeclaredJsonAndQueryFields)
{
  HttpRequest request;
  request.body = R"({"title":"value","message_id":"18446744073709551615"})";
  const auto body = Body(request, {"title", "message_id"});
  EXPECT_EQ(String(body, "title"), "value");
  EXPECT_EQ(Id(body, "message_id"), std::numeric_limits<std::uint64_t>::max());
  EXPECT_THROW(Body(request, {"title"}), std::invalid_argument);
  EXPECT_THROW(String(body, "missing"), Json::out_of_range);

  for (const auto &wire : {"[]", "\"a\"", "null", "123"})
  {
    request.body = wire;
    EXPECT_THROW(Body(request, {}), std::invalid_argument) << wire;
  }
  request.body = "{";
  EXPECT_THROW(Body(request, {}), Json::parse_error);
  EXPECT_EQ(String(Json{{"title", std::string(80000, 'x')}}, "title").size(), 80000U);
  EXPECT_THROW(String(Json{{"title", std::string(80001, 'x')}}, "title"), std::invalid_argument);
  EXPECT_THROW(String(Json{{"title", 27}}, "title"), Json::type_error);

  request.path = "/path";
  EXPECT_EQ(Query(request, {"limit"}), Json::object());
  request.path = "/path?limit=2&cursor=0";
  EXPECT_EQ(Query(request, {"limit", "cursor"}), Json({{"limit", "2"}, {"cursor", "0"}}));
  for (const auto &path : {"/path?limit", "/path?limit=1&limit=2", "/path?extra=2"})
  {
    request.path = path;
    EXPECT_THROW(Query(request, {"limit"}), std::invalid_argument) << path;
  }
}

TEST(ApiInput, EnforcesPositiveIdsAndStringOnlyTurnstileTokens)
{
  EXPECT_EQ(Number("001"), 1U);
  for (const auto &input : {"", "0", "-1", "+1", "1x", " 1", "184467440737095516150"})
    EXPECT_THROW(Number(input), std::invalid_argument) << input;
  EXPECT_THROW(Number("18446744073709551616"), std::out_of_range);
  EXPECT_EQ(TurnstileToken(Json::object()), "");
  EXPECT_EQ(TurnstileToken(Json{{"turnstile_token", 19}}), "");
  EXPECT_EQ(TurnstileToken(Json{{"turnstile_token", "fixture-token"}}), "fixture-token");
}

TEST(ApiSessionToken, PrefersThePrimaryCookieAndRejectsConflictingCopies)
{
  chat::AuthHttpConfig config;
  config.cookie_name = "custom";
  HttpRequest request;
  EXPECT_EQ(SessionToken(request, config), "");
  request.headers = {{"cookie", "other=unused; custom_renewal=fallback"}};
  EXPECT_EQ(SessionToken(request, config), "fallback");
  EXPECT_EQ(SessionToken(request, config, false), "");
  request.headers = {{"cookie", "custom_renewal=fallback; custom=primary"}};
  EXPECT_EQ(SessionToken(request, config), "primary");
  request.headers = {{"cookie", "custom=; custom_renewal=fallback"}};
  EXPECT_EQ(SessionToken(request, config), "");
  request.headers = {{"cookie", "custom=first; custom=second; custom_renewal=fallback"}};
  EXPECT_EQ(SessionToken(request, config), "");
  request.headers = {{"cookie", "custom_renewal=first; custom_renewal=second"}};
  EXPECT_EQ(SessionToken(request, config), "");
  request.headers = {{"cookie", "custom=first"}, {"cookie", "custom=second"}};
  EXPECT_THROW(SessionToken(request, config), std::invalid_argument);
}

TEST(ApiOutput, UsesStringIdentifiersAndPreservesOnlyPublicMetadata)
{
  auth::User user;
  user.id = 9007199254740993ULL;
  user.username = "visible";
  user.disabled = true;
  EXPECT_EQ(User(user), Json({{"id", "9007199254740993"}, {"username", "visible"}, {"email", nullptr}}));
  user.email = "verified@example.test";
  EXPECT_EQ(User(user).at("email"), "verified@example.test");

  history::ConversationView view;
  view.conversation.id = 12;
  view.conversation.title = "readable title";
  view.conversation.created_at = history::TimePoint(std::chrono::milliseconds(987));
  auto conversation = ConversationView(view);
  EXPECT_EQ(conversation.at("conversation").at("id"), "12");
  EXPECT_EQ(conversation.at("conversation").at("created_at"), 987);
  EXPECT_TRUE(conversation.at("conversation").at("active_message_id").is_null());
  EXPECT_TRUE(conversation.at("messages").empty());
  view.conversation.active_message_id = 43;
  view.conversation.current_message_id = 42;

  history::Message question;
  question.id = 7;
  question.content = "question";
  view.messages.push_back(question);
  history::Message reply;
  reply.id = 43;
  reply.parent_id = 7;
  reply.content = "saved answer";
  reply.reasoning = "displayed reasoning";
  reply.state = history::MessageState::Interrupted;
  reply.role = history::Role::Assistant;
  reply.finish_reason = "length";
  reply.versions = history::ReplyVersions{2, 3, 42, 44};
  reply.generation_model = {"provider", "model", "max"};
  reply.generation_id = "private-generation";
  view.messages.push_back(reply);
  conversation = ConversationView(view);
  const auto header = conversation.at("conversation");
  EXPECT_EQ(header.at("active_message_id"), "43");
  EXPECT_EQ(header.at("current_message_id"), "42");
  const auto messages = conversation.at("messages");
  EXPECT_EQ(messages.at(0).at("role"), "user");
  EXPECT_TRUE(messages.at(0).at("parent_id").is_null());
  EXPECT_FALSE(messages.at(0).contains("provider"));
  const auto answer = messages.at(1);
  EXPECT_EQ(answer.at("parent_id"), "7");
  EXPECT_EQ(answer.at("state"), "interrupted");
  EXPECT_EQ(answer.at("provider"), "provider");
  EXPECT_EQ(answer.at("reasoning_effort"), "max");
  EXPECT_EQ(answer.at("versions"), Json({{"index", 2}, {"total", 3}, {"previous_id", "42"}, {"next_id", "44"}}));
  EXPECT_EQ(answer.at("truncated"), true);
  EXPECT_FALSE(answer.contains("generation_id"));
  reply.state = history::MessageState::Generating;
  reply.generation_model.reasoning_effort.clear();
  reply.versions = history::ReplyVersions{1, 1, std::nullopt, std::nullopt};
  EXPECT_EQ(Message(reply).at("state"), "generating");
  EXPECT_FALSE(Message(reply).contains("reasoning_effort"));
  EXPECT_TRUE(Message(reply).at("versions").at("previous_id").is_null());
  reply.state = history::MessageState::Failed;
  reply.generation_model.model.clear();
  EXPECT_EQ(Message(reply).at("state"), "failed");
  EXPECT_FALSE(Message(reply).contains("provider"));
}
} // namespace
