#include "../../support/http_client.hpp"

#include <gtest/gtest.h>

#include <fstream>
#include <map>
#include <sstream>
#include <vector>

namespace
{
using chat::test::Session;
using Json = nlohmann::json;

class ModelApiTest : public testing::Test
{
protected:
  void SetUp() override
  {
    const auto *trace_file = std::getenv("CHAT_TEST_MODEL_CALLS");
    ASSERT_NE(trace_file, nullptr);
    trace_ = trace_file;
    const auto username = "model_api_" + std::to_string(++next_user_);
    const auto result = session_.Post("/api/auth/register",
                                     {{"username", username}, {"password", "isolated model API password"}});
    ASSERT_EQ(result.status, 201) << result.body;
    session_.SaveCookie(result);
  }

  Json ChatRequest(std::string_view prompt, const std::string &provider = "local-test",
                   const std::string &model = "long-timeout", std::string conversation = "")
  {
    if (conversation.empty())
    {
      const auto result = session_.Post("/api/conversations", {{"title", "model API regression"}});
      EXPECT_EQ(result.status, 201) << result.body;
      conversation = result.Json().at("conversation").at("id").get<std::string>();
    }
    return {{"conversation_id", conversation}, {"request_id", "model_case_" + std::to_string(++next_request_)},
            {"provider", provider}, {"model", model}, {"stream", false}, {"content", prompt}};
  }

  Json GetHistory(const Json &chat)
  {
    const auto result = session_.Get("/api/conversation?id=" + chat.at("conversation_id").get<std::string>());
    EXPECT_EQ(result.status, 200) << result.body;
    return result.Json();
  }

  std::vector<Json> Calls() const
  {
    std::ifstream input(trace_);
    if (!input)
      throw std::runtime_error("could not open upstream model capture");
    std::vector<Json> calls;
    std::string line;
    while (std::getline(input, line))
      calls.push_back(Json::parse(line));
    return calls;
  }

  Session session_;

private:
  static inline int next_user_ = 0;
  int next_request_ = 0;
  std::string trace_;
};

TEST_F(ModelApiTest, ContextErrorsPersistFailedTurnsAndReleaseGeneration)
{
  constexpr const char *too_long = "对话内容超过模型上下文长度，请缩短本次输入，或新建对话继续。";
  constexpr const char *too_large = "模型服务拒绝了过大的请求，请缩短输入后重试。";
  constexpr const char *generic = "模型服务暂时不可用，请稍后重试。";
  const struct {
    const char *prompt;
    const char *code;
    const char *message;
  } cases[] = {
      {"openai-code", "context_length_exceeded", too_long},
      {"deepseek-message", "context_length_exceeded", too_long},
      {"responses-window", "context_length_exceeded", too_long},
      {"anthropic-prompt", "context_length_exceeded", too_long},
      {"payload-too-large", "generation_failed", too_large},
      {"other-bad-request", "generation_failed", generic},
      {"server-error", "generation_failed", generic},
  };

  for (const auto &sample : cases)
  {
    SCOPED_TRACE(sample.prompt);
    const Json expected{{"code", sample.code}, {"error", sample.message}};
    for (const bool stream : {false, true})
    {
      SCOPED_TRACE(stream);
      auto request = ChatRequest(sample.prompt);
      request["stream"] = stream;
      const auto result = session_.Post("/api/chat", request);
      if (stream)
      {
        ASSERT_EQ(result.status, 200) << result.body;
        std::istringstream wire(result.body);
        std::vector<std::string> events;
        std::string line;
        Json error;
        while (std::getline(wire, line))
        {
          if (line.rfind("event: ", 0) == 0)
            events.push_back(line.substr(7));
          else if (line.rfind("data: ", 0) == 0 && !events.empty() && events.back() == "error")
            error = Json::parse(line.substr(6));
        }
        EXPECT_EQ(events, (std::vector<std::string>{"meta", "error"}));
        EXPECT_EQ(error, expected);
      }
      else
      {
        ASSERT_EQ(result.status, 502) << result.body;
        EXPECT_EQ(result.Json(), expected);
      }

      const auto history = GetHistory(request);
      EXPECT_TRUE(history.at("conversation").at("active_message_id").is_null()) << history;
      const auto &reply = history.at("messages").back();
      EXPECT_EQ(reply.at("role"), "assistant");
      EXPECT_EQ(reply.at("state"), "failed");
      EXPECT_EQ(reply.at("error"), sample.message);
    }
  }
}

TEST_F(ModelApiTest, ShorterFollowupOmitsPreviouslyRejectedQuestion)
{
  const auto first = ChatRequest("openai-code");
  const auto denied = session_.Post("/api/chat", first);
  ASSERT_EQ(denied.status, 502) << denied.body;
  const auto follow_up = ChatRequest("short follow-up", "local-test", "long-timeout",
                                     first.at("conversation_id").get<std::string>());
  const auto reply = session_.Post("/api/chat", follow_up);
  ASSERT_EQ(reply.status, 200) << reply.body;
  EXPECT_EQ(reply.Json().at("reply"), "short reply");

  std::vector<Json> contexts;
  for (const auto &call : Calls())
  {
    const auto &messages = call.at("messages");
    if (messages.back().at("content") == "short follow-up")
      contexts.push_back(messages);
  }
  ASSERT_EQ(contexts.size(), 1u);
  EXPECT_EQ(contexts.front(), Json::parse(R"([{"role":"user","content":"short follow-up"}])"));
}

TEST_F(ModelApiTest, AdvertisesThinkingEffortOnlyForSupportedModelAndProtocolPairs)
{
  const auto reply = session_.Get("/api/models");
  ASSERT_EQ(reply.status, 200) << reply.body;
  const auto payload = reply.Json();
  std::map<std::pair<std::string, std::string>, Json> efforts;
  for (const auto &model : payload.at("models"))
    efforts[{model.at("provider"), model.at("model")}] = model.value("reasoning_efforts", Json());
  const Json supported = Json::array({"high", "max"});
  EXPECT_EQ(efforts.size(), 7u);
  EXPECT_EQ((efforts.at({"deepseek", "deepseek-flash"})), supported);
  EXPECT_EQ((efforts.at({"deepseek", "deepseek-v4-pro"})), supported);
  EXPECT_EQ((efforts.at({"deepseek", "deepseek-v4-flash"})), supported);
  EXPECT_TRUE((efforts.at({"deepseek", "deepseek-reasoner"})).is_null());
  EXPECT_TRUE((efforts.at({"deepseek", "deepseek-v4-flash-vision-exp"})).is_null());
  EXPECT_TRUE((efforts.at({"local", "deepseek-flash"})).is_null());
  EXPECT_TRUE((efforts.at({"local-test", "long-timeout"})).is_null());
}

TEST_F(ModelApiTest, SendsDefaultAndExplicitThinkingEffortAndPreservesOtherModels)
{
  auto count = Calls().size();
  const auto default_request = ChatRequest("default effort", "deepseek", "deepseek-flash");
  const auto response = session_.Post("/api/chat", default_request);
  ASSERT_EQ(response.status, 200) << response.body;
  EXPECT_EQ(response.Json().at("reply"), "mock reply");
  const auto initial = Calls();
  ++count;
  ASSERT_EQ(initial.size(), count);
  EXPECT_EQ(initial.back().at("reasoning_effort"), "high");
  EXPECT_EQ(initial.back().at("thinking"), Json({{"type", "enabled"}}));

  for (const auto *effort : {"high", "max"})
  {
    auto request = ChatRequest("selected effort", "deepseek", "deepseek-flash");
    request["reasoning_effort"] = effort;
    request["stream"] = true;
    const auto streamed = session_.Post("/api/chat", request);
    ASSERT_EQ(streamed.status, 200) << streamed.body;
    EXPECT_NE(streamed.body.find("event: done"), std::string::npos);
    EXPECT_NE(streamed.body.find("mock reply"), std::string::npos);
    const auto calls = Calls();
    ++count;
    ASSERT_EQ(calls.size(), count);
    EXPECT_EQ(calls.back().at("reasoning_effort"), effort);
    EXPECT_EQ(calls.back().at("thinking"), Json({{"type", "enabled"}}));
  }

  for (const auto &[provider, model] : {std::pair{"local", "deepseek-flash"},
                                       std::pair{"deepseek", "deepseek-reasoner"}})
  {
    const auto request = ChatRequest("legacy model", provider, model);
    const auto legacy = session_.Post("/api/chat", request);
    ASSERT_EQ(legacy.status, 200) << legacy.body;
    EXPECT_EQ(legacy.Json().at("reply"), "mock reply");
    const auto calls = Calls();
    ++count;
    ASSERT_EQ(calls.size(), count);
    EXPECT_FALSE(calls.back().contains("reasoning_effort"));
    if (std::string_view(provider) == "deepseek")
      EXPECT_EQ(calls.back().at("thinking"), Json({{"type", "enabled"}}));
    else
      EXPECT_FALSE(calls.back().contains("thinking"));
  }
}

TEST_F(ModelApiTest, RejectsInvalidOrUnsupportedThinkingBeforePersistingOrCallingUpstream)
{
  const auto count_before = Calls().size();
  auto expect_rejected = [&](const Json &request) {
    const auto result = session_.Post("/api/chat", request);
    ASSERT_EQ(result.status, 400) << result.body;
    EXPECT_EQ(result.Json().at("code"), "invalid_request");
    EXPECT_TRUE(GetHistory(request).at("messages").empty());
  };
  for (const auto &invalid : {Json("low"), Json("High"), Json(""), Json(nullptr), Json(42)})
  {
    auto request = ChatRequest("invalid effort", "deepseek", "deepseek-flash");
    request["reasoning_effort"] = invalid;
    expect_rejected(request);
  }
  for (const auto &[provider, model] : {std::pair{"local", "deepseek-flash"},
                                       std::pair{"deepseek", "deepseek-reasoner"},
                                       std::pair{"deepseek", "deepseek-v4-flash-vision-exp"}})
  {
    auto request = ChatRequest("unsupported effort", provider, model);
    request["reasoning_effort"] = "max";
    expect_rejected(request);
  }
  EXPECT_EQ(Calls().size(), count_before);
}
} // namespace
