#pragma once

#include "support/http_client.hpp"

#include <gtest/gtest.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <regex>
#include <string_view>
#include <thread>

namespace chat::test::webhook
{
using nlohmann::json;
using namespace std::chrono_literals;

inline std::string Required(const char *key)
{
  if (const auto *value = std::getenv(key))
    return value;
  throw std::runtime_error(std::string("Missing webhook test variable: ") + key);
}

inline std::string BaseUrl(const char *key)
{
  return "http://127.0.0.1:" + Required(key);
}

inline void Contains(const std::string &text, std::string_view expected)
{
  EXPECT_NE(text.find(expected), text.npos) << text;
}

inline const json &Header(const json &payload)
{
  return payload.at("card").at("header");
}

inline std::string Title(const json &payload)
{
  return Header(payload).at("title").at("content").get<std::string>();
}

inline std::string CardMarkdown(const json &payload)
{
  EXPECT_EQ(payload.at("msg_type"), "interactive");
  const auto &elements = payload.at("card").at("elements");
  EXPECT_TRUE(elements.is_array() && !elements.empty());
  std::string text;
  for (const auto &element : elements)
  {
    if (element.value("tag", "") == "markdown")
    {
      if (!text.empty())
        text += '\n';
      text += element.at("content").get<std::string>();
    }
  }
  return text;
}

inline std::string SourceFile(const std::string &markdown)
{
  static const std::regex location(R"location(`(backend/[A-Za-z0-9_./-]+:[1-9][0-9]*)`\s*\(`[A-Za-z_][A-Za-z0-9_:()]+`\))location");
  std::smatch match;
  if (!std::regex_search(markdown, match, location))
  {
    ADD_FAILURE() << "Missing normalized source location:\n" << markdown;
    return {};
  }
  return match[1].str();
}

inline void ExpectSignature(const json &payload, const std::string &secret)
{
  const auto timestamp = payload.at("timestamp").get<std::string>();
  const auto signature = payload.at("sign").get<std::string>();
  ASSERT_FALSE(timestamp.empty());
  EXPECT_FALSE(signature.empty());
  std::int64_t seconds = 0;
  const auto parsed = std::from_chars(timestamp.data(), timestamp.data() + timestamp.size(), seconds);
  ASSERT_EQ(parsed.ec, std::errc{});
  EXPECT_EQ(parsed.ptr, timestamp.data() + timestamp.size());
  const auto now = std::chrono::duration_cast<std::chrono::seconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  EXPECT_NEAR(seconds, now, 300);

  const auto key = timestamp + "\n" + secret;
  const auto *empty = reinterpret_cast<const unsigned char *>("");
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int size = 0;
  ASSERT_NE(HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()), empty, 0, digest.data(), &size), nullptr);
  std::array<unsigned char, 4 * ((EVP_MAX_MD_SIZE + 2) / 3) + 1> encoded{};
  const auto encoded_size = EVP_EncodeBlock(encoded.data(), digest.data(), static_cast<int>(size));
  ASSERT_GT(encoded_size, 0);
  EXPECT_EQ(signature, std::string(reinterpret_cast<char *>(encoded.data()), static_cast<std::size_t>(encoded_size)));
}

class WebhookTest : public testing::Test
{
protected:
  json Control(const json &command) const
  {
    const auto response = RequestUrl("POST", BaseUrl("CHAT_TEST_NOTIFY_CONTROL_PORT") + "/fixture",
                                     command.dump(), {"Content-Type: application/json"}, 20000);
    if (response.status != 200)
      throw std::runtime_error("Webhook fixture failed: " + response.body);
    return response.Json();
  }

  std::string Version() const
  {
    const auto output = Control({{"action", "version"}});
    EXPECT_EQ(output.at("exit_code"), 0);
    const auto version = output.at("stdout").get<std::string>();
    EXPECT_FALSE(version.empty());
    EXPECT_EQ(version.find('\n'), version.npos);
    return version;
  }

  json Channel(std::string_view path = {}, std::string_view secret = {}) const
  {
    return {{"type", "feishu"},
            {"webhook_url", path.empty() ? "" : BaseUrl("CHAT_TEST_NOTIFY_FEISHU_PORT") + std::string(path)},
            {"secret", secret}};
  }

  void Start(const json &notifications, const json &server = json::object(),
             const std::vector<std::string> &models = {})
  {
    const auto control = Control({{"action", "start"}, {"notifications", notifications}, {"server", server},
                                  {"models", models}});
    port_ = control.at("port").get<std::uint16_t>();
  }

  std::uint16_t Port() const { return port_; }

  std::string ServerUrl() const
  {
    return "http://127.0.0.1:" + std::to_string(port_);
  }

  double Stop() const
  {
    return Control({{"action", "stop"}}).at("elapsed_seconds").get<double>();
  }

  void Clear() const { Control({{"action", "clear"}}); }

  void TearDown() override
  {
    Stop();
    Clear();
  }

  std::vector<json> Requests(const std::string &path = {}) const
  {
    json command{{"action", "requests"}};
    if (!path.empty())
      command["path"] = path;
    return Control(command).get<std::vector<json>>();
  }

  void FeishuReply(const std::string &path, const json &options) const
  {
    Control({{"action", "behavior"}, {"path", path}, {"behavior", options}});
  }

  Response Read(const std::string &path) const
  {
    return RequestUrl("GET", ServerUrl() + path);
  }

  template <typename Predicate>
  bool Wait(Predicate ready, std::chrono::seconds timeout) const
  {
    const auto until = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < until)
    {
      if (ready())
        return true;
      std::this_thread::sleep_for(50ms);
    }
    return ready();
  }

private:
  std::uint16_t port_{};
};

} // namespace chat::test::webhook
