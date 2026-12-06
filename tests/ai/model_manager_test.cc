#include "ai/ModelManager.hpp"
#include "support/curl_call_fault.hpp"

#include <gtest/gtest.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace
{
using Json = nlohmann::json;
using namespace ai;

class ModelManagerTest : public testing::Test
{
protected:
  void SetUp() override
  {
    const auto pattern = (std::filesystem::temp_directory_path() / "chat-model-config-XXXXXX").string();
    std::vector<char> path(pattern.begin(), pattern.end());
    path.push_back('\0');
    ASSERT_NE(mkdtemp(path.data()), nullptr) << std::strerror(errno);
    directory_ = path.data();
    config_ = (directory_ / "models.json").string();
  }

  void TearDown() override
  {
    if (!directory_.empty())
      std::filesystem::remove_all(directory_);
  }

  static Json ValidModel()
  {
    return {
        {"provider", "deepseek"}, {"model", "deepseek-v4-flash"},
        {"base_url", "https://example.test/v1/"}, {"api", "openai-completions"},
        {"api_key", "configuration-secret"},
    };
  }

  void Write(std::string_view contents)
  {
    std::ofstream file(config_, std::ios::binary);
    ASSERT_TRUE(file.write(contents.data(), contents.size()).good());
  }

  void WriteModels(Json models)
  {
    Write(Json{{"models", std::move(models)}}.dump());
  }

  void ExpectRejected(const std::string &diagnostic)
  {
    try
    {
      const ModelManager models(config_);
      ADD_FAILURE() << "Model configuration was accepted";
    }
    catch (const std::runtime_error &error)
    {
      const std::string message = error.what();
      EXPECT_NE(message.find(diagnostic), std::string::npos) << message;
      EXPECT_EQ(message.find("configuration-secret"), std::string::npos);
    }
  }

  std::filesystem::path directory_;
  std::string config_;
};

TEST_F(ModelManagerTest, ListsProtocolModelsAndOnlyExposesTheirIdentityAndCapabilities)
{
  const auto flash = ValidModel();
  auto pro = flash;
  pro["model"] = "deepseek-v4-pro";
  auto responses = flash;
  responses.update(Json{{"provider", "z"}, {"model", "responses"}, {"api", "openai-responses"},
                         {"max_output_tokens", 1}, {"temperature", 2}, {"top_p", 1}});
  auto messages = flash;
  messages.update(Json{{"provider", "a"}, {"model", "messages"}, {"api", "anthropic-messages"},
                        {"max_output_tokens", nullptr}, {"temperature", nullptr}, {"top_p", 0},
                        {"timeout_ms", 3000}, {"connect_timeout_ms", 19}, {"stream_idle_timeout_ms", 5},
                        {"max_response_bytes", 67108864}, {"max_stream_bytes", 268435456},
                        {"max_sse_event_bytes", 524288}, {"base_url", "http://127.0.0.1:80/v1////"}});
  WriteModels(Json::array({responses, pro, messages, flash}));
  const ModelManager models(config_);
  const auto listed = models.List();

  ASSERT_EQ(listed.size(), 4u);
  EXPECT_EQ(listed[0].provider, "a");
  EXPECT_EQ(listed[0].model, "messages");
  EXPECT_FALSE(listed[0].supports_reasoning_effort);
  EXPECT_TRUE(listed[1].supports_reasoning_effort);
  EXPECT_TRUE(listed[2].supports_reasoning_effort);
  EXPECT_EQ(listed[3].provider, "z");
  EXPECT_EQ(listed[3].model, "responses");
  EXPECT_FALSE(listed[3].supports_reasoning_effort);

  EXPECT_EQ(models.Find("absent", "messages"), nullptr);
  EXPECT_EQ(models.Find("a", "absent"), nullptr);
  const auto *flash_client = models.Find("deepseek", "deepseek-v4-flash");
  ASSERT_NE(flash_client, nullptr);
  EXPECT_TRUE(flash_client->SupportsPrefixCompletion(false));
  EXPECT_TRUE(flash_client->SupportsPrefixCompletion(true));
  const auto *pro_client = models.Find("deepseek", "deepseek-v4-pro");
  ASSERT_NE(pro_client, nullptr);
  EXPECT_TRUE(pro_client->SupportsPrefixCompletion(false));
  EXPECT_FALSE(pro_client->SupportsPrefixCompletion(true));
}

TEST_F(ModelManagerTest, RejectsUnreadableMalformedOversizedOrInvalidModelLists)
{
  ExpectRejected("Failed to read");
  Write("not JSON");
  ExpectRejected("not valid JSON");
  Write("{}");
  ExpectRejected("not valid JSON");
  Write(R"({"models":[{"temperature":1e400}]})");
  ExpectRejected("not valid JSON");
  Write(std::string(1024 * 1024 + 1, ' '));
  ExpectRejected("too large");
  WriteModels(Json::object());
  ExpectRejected("must be an array");
  WriteModels(Json::array());
  ExpectRejected("must be an array");
  Json too_many = Json::array();
  for (int i = 0; i < 129; ++i)
    too_many.push_back(ValidModel());
  WriteModels(too_many);
  ExpectRejected("must be an array");
  WriteModels(Json::array({true}));
  ExpectRejected("entry must be an object");
  WriteModels(Json::array({ValidModel(), ValidModel()}));
  ExpectRejected("Duplicate model provider/model");
}

TEST_F(ModelManagerTest, LoadsTheLargestSupportedFileAndModelList)
{
  auto entries = Json::array();
  for (int i = 0; i < 128; ++i)
  {
    auto model = ValidModel();
    model["model"] = "model-" + std::to_string(i);
    entries.push_back(std::move(model));
  }
  auto contents = Json{{"models", std::move(entries)}}.dump();
  contents.resize(1024 * 1024, ' ');
  Write(contents);

  const ModelManager models(config_);
  EXPECT_EQ(models.List().size(), 128u);
  EXPECT_NE(models.Find("deepseek", "model-127"), nullptr);
}

TEST_F(ModelManagerTest, RejectsAConfigurationFileThatCannotBeSized)
{
  ASSERT_EQ(mkfifo(config_.c_str(), 0600), 0) << std::strerror(errno);
  // Keep the pipe open for writing so the configuration reader can open it immediately.
  const int pipe = open(config_.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
  ASSERT_NE(pipe, -1) << std::strerror(errno);
  ExpectRejected("too large");
  EXPECT_EQ(close(pipe), 0);
}

TEST_F(ModelManagerTest, RejectsMissingBlankNonStringAndControlCharacterFields)
{
  for (const auto *field : {"provider", "model", "base_url", "api", "api_key"})
  {
    SCOPED_TRACE(field);
    auto missing = ValidModel();
    missing.erase(field);
    WriteModels(Json::array({missing}));
    ExpectRejected(field);
    for (const auto &invalid : {Json(""), Json(3), Json("line\nfeed"), Json("carriage\rreturn"),
                                Json(std::string("nul\0byte", 8))})
    {
      auto model = ValidModel();
      model[field] = invalid;
      WriteModels(Json::array({model}));
      ExpectRejected(field);
    }
  }
}

TEST_F(ModelManagerTest, RestrictsUpstreamAddressesAndApis)
{
  const std::pair<const char *, const char *> cases[] = {
      {"/v1", "Invalid model base_url"},
      {"////", "Invalid model base_url"},
      {"https://", "Invalid model base_url"},
      {"i am not a URL", "Invalid model base_url"},
      {"ftp://example.test/v1", "only supports HTTP/HTTPS"},
      {"https://user@example.test/v1", "must not contain"},
      {"https://:password@example.test/v1", "must not contain"},
      {"https://example.test/v1?query=yes", "must not contain"},
      {"https://example.test/v1#anchor", "must not contain"},
  };
  for (const auto &[url, diagnostic] : cases)
  {
    SCOPED_TRACE(url);
    auto model = ValidModel();
    model["base_url"] = url;
    WriteModels(Json::array({model}));
    ExpectRejected(diagnostic);
  }

  auto model = ValidModel();
  model["api"] = "unknown";
  WriteModels(Json::array({model}));
  ExpectRejected("Unknown model API");
}

TEST_F(ModelManagerTest, RejectsAnUpstreamWhenCurlCannotCreateItsAddressOrReadTheScheme)
{
  using chat::test::CurlCallFault;
  using chat::test::CurlUrlCall;
  WriteModels(Json::array({ValidModel()}));
  const std::pair<CurlCallFault::Call, const char *> cases[] = {
      {CurlUrlCall::Create, "Invalid model base_url"},
      {CURLUPART_SCHEME, "Model base_url is missing a scheme"},
  };
  for (const auto &[call, diagnostic] : cases)
  {
    SCOPED_TRACE(diagnostic);
    CurlCallFault fault(call);
    ExpectRejected(diagnostic);
    EXPECT_TRUE(fault.Triggered());
  }
  EXPECT_NO_THROW(ModelManager{config_});
}

TEST_F(ModelManagerTest, RequiresPositiveBoundedIntegerLimits)
{
  const std::pair<const char *, std::uint64_t> fields[] = {
      {"max_output_tokens", 2147483647}, {"timeout_ms", 2147483647},
      {"connect_timeout_ms", 2147483647}, {"stream_idle_timeout_ms", 2147483647},
      {"max_response_bytes", 67108864}, {"max_stream_bytes", 268435456},
      {"max_sse_event_bytes", 524288},
  };
  auto boundary = ValidModel();
  for (const auto &[field, maximum] : fields)
  {
    SCOPED_TRACE(field);
    for (const auto &invalid : {Json(0), Json(-1), Json(1.25), Json("5"), Json(true), Json(maximum + 1)})
    {
      auto model = ValidModel();
      model[field] = invalid;
      WriteModels(Json::array({model}));
      ExpectRejected(field);
    }
    boundary[field] = maximum;
  }
  WriteModels(Json::array({boundary}));
  EXPECT_NO_THROW(ModelManager{config_});
}

TEST_F(ModelManagerTest, AppliesSamplingLimitsForEachProtocol)
{
  auto model = ValidModel();
  for (const auto &invalid : {Json(-1), Json("0.5"), Json(true), Json(2.01)})
  {
    model["temperature"] = invalid;
    WriteModels(Json::array({model}));
    ExpectRejected("temperature");
  }
  model["temperature"] = 0;
  for (const auto &invalid : {Json(-1), Json("0.5"), Json(true), Json(1.01)})
  {
    model["top_p"] = invalid;
    WriteModels(Json::array({model}));
    ExpectRejected("top_p");
  }

  model["api"] = "anthropic-messages";
  model["temperature"] = 1.01;
  model["top_p"] = nullptr;
  WriteModels(Json::array({model}));
  ExpectRejected("temperature");
  model["temperature"] = 1;
  model["top_p"] = 0;
  WriteModels(Json::array({model}));
  ExpectRejected("only one of temperature and top_p");
  model["top_p"] = nullptr;
  WriteModels(Json::array({model}));
  EXPECT_NO_THROW(ModelManager{config_});
}
} // namespace
