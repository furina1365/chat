#pragma once

#include "../../support/http_client.hpp"

#include <gtest/gtest.h>

#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <numeric>
#include <sstream>
#include <thread>

namespace chat::test
{
using QuotaJson = nlohmann::json;
using QuotaEvent = std::pair<std::string, QuotaJson>;

inline std::string RequiredEnv(const char *key)
{
  const char *value = std::getenv(key);
  if (!value)
    throw std::runtime_error(std::string(key) + " is required for the quota fixture");
  return value;
}

inline std::uint16_t QuotaPort(const char *key)
{
  const auto value = RequiredEnv(key);
  std::uint16_t port = 0;
  const auto parsed = std::from_chars(value.data(), value.data() + value.size(), port);
  if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || !port)
    throw std::runtime_error(std::string(key) + " has an invalid port");
  return port;
}

template<typename Ready>
bool Await(Ready ready, std::chrono::milliseconds wait)
{
  const auto until = std::chrono::steady_clock::now() + wait;
  while (std::chrono::steady_clock::now() < until)
  {
    if (ready())
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return ready();
}

inline std::int64_t QuotaNow()
{
  return std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
}

inline constexpr std::int64_t kQuotaWindow = 86'400'000;
inline constexpr auto kQuotaPassword = "isolated quota test password";

inline QuotaJson QuotaView(std::uint64_t tokens, std::uint64_t limit, bool missing = false,
                           const QuotaJson &recover_at = nullptr)
{
  return {{"confirmed_tokens", tokens}, {"limit", limit}, {"missing_usage", missing},
          {"recover_at", recover_at}};
}

class QuotaAccount
{
public:
  explicit QuotaAccount(std::uint16_t port) : session_(port) {}

  void Register()
  {
    username_ = "quota_" + RequiredEnv("CHAT_TEST_QUOTA_RUN") + "_" + std::to_string(++next_user_);
    const auto response = session_.Post("/api/auth/register", {{"username", username_}, {"password", kQuotaPassword}});
    ASSERT_EQ(response.status, 201) << response.body;
    session_.SaveCookie(response);
  }

  void Login(const std::string &username)
  {
    const auto response = session_.Post("/api/auth/login", {{"identifier", username}, {"password", kQuotaPassword}});
    ASSERT_EQ(response.status, 200) << response.body;
    username_ = username;
    session_.SaveCookie(response);
  }

  std::string NewRequestId()
  {
    return "quota_" + std::to_string(++next_request_);
  }

  QuotaJson Question(std::string_view text, bool stream = false)
  {
    const auto response = session_.Post("/api/conversations", {{"title", text}});
    EXPECT_EQ(response.status, 201) << response.body;
    return {{"conversation_id", response.Json().at("conversation").at("id")},
            {"request_id", NewRequestId()}, {"provider", "deepseek"}, {"model", "deepseek-flash"},
            {"stream", stream}, {"content", text}};
  }

  QuotaJson Regenerate(QuotaJson source, const QuotaJson &reply)
  {
    source.erase("content");
    source["request_id"] = NewRequestId();
    source["regenerate_message_id"] = reply.at("user_message_id");
    return source;
  }

  QuotaJson Continue(const QuotaJson &source, const QuotaJson &reply, bool stream = false)
  {
    return {{"conversation_id", source.at("conversation_id")}, {"request_id", NewRequestId()},
            {"stream", stream}, {"continue_message_id", reply.at("assistant_message_id")},
            {"continue_from", source.at("request_id")}};
  }

  QuotaJson Generate(const QuotaJson &request, long status = 200) const
  {
    const auto response = session_.Post("/api/chat", request);
    EXPECT_EQ(response.status, status) << response.body;
    return response.Json();
  }

  std::vector<QuotaEvent> Stream(const QuotaJson &request) const
  {
    const auto response = session_.Post("/api/chat", request);
    EXPECT_EQ(response.status, 200) << response.body;
    EXPECT_EQ(response.Header("Content-Type").find("text/event-stream"), 0u);
    std::istringstream input(response.body);
    std::vector<QuotaEvent> events;
    std::string event, line;
    while (std::getline(input, line))
    {
      if (line.rfind("event: ", 0) == 0)
        event = line.substr(7);
      else if (line.rfind("data: ", 0) == 0)
        events.emplace_back(event, QuotaJson::parse(line.substr(6)));
    }
    return events;
  }

  QuotaJson Usage(long expected = 200) const
  {
    const auto response = session_.Get("/api/token-usage");
    EXPECT_EQ(response.status, expected) << response.body;
    return response.Json();
  }

  QuotaJson History(const QuotaJson &request) const
  {
    const auto response = session_.Get("/api/conversation?id=" + request.at("conversation_id").get<std::string>());
    EXPECT_EQ(response.status, 200) << response.body;
    return response.Json();
  }

  bool HasActiveReply(const QuotaJson &request) const
  {
    return !History(request).at("conversation").at("active_message_id").is_null();
  }

  QuotaJson Me() const
  {
    const auto response = session_.Get("/api/auth/me");
    EXPECT_EQ(response.status, 200) << response.body;
    return response.Json().at("user");
  }

private:
  Session session_;
  std::string username_;
  int next_request_ = 0;
  static inline int next_user_ = 0;
};

class RollingQuotaTest : public testing::Test
{
protected:
  RollingQuotaTest() : primary_port_(QuotaPort("CHAT_TEST_PORT")), primary_(primary_port_) {}

  void SetUp() override
  {
    primary_.Register();
    trace_ = RequiredEnv("CHAT_TEST_QUOTA_CALLS");
    gates_ = RequiredEnv("CHAT_TEST_QUOTA_GATES");
  }

  static std::vector<std::string> EventNames(const std::vector<QuotaEvent> &events)
  {
    std::vector<std::string> names;
    for (const auto &event : events)
      names.push_back(event.first);
    return names;
  }

  std::map<std::string, std::size_t> Calls() const
  {
    std::ifstream input(trace_);
    if (!input)
      throw std::runtime_error("could not open the rolling-quota upstream capture");
    std::map<std::string, std::size_t> calls;
    std::string line;
    while (std::getline(input, line))
      ++calls[QuotaJson::parse(line).get<std::string>()];
    return calls;
  }

  std::size_t CallCount(const std::string &question) const
  {
    const auto calls = Calls();
    const auto entry = calls.find(question);
    return entry == calls.end() ? 0u : entry->second;
  }

  bool Arrived(const std::string &worker) const
  {
    return std::filesystem::exists(gates_ / (worker + ".ready"));
  }

  void Release(const std::string &worker)
  {
    std::ofstream release(gates_ / (worker + ".release"));
    ASSERT_TRUE(release.good());
  }

  std::uint16_t primary_port_;
  QuotaAccount primary_;

private:
  std::filesystem::path trace_, gates_;
};
} // namespace chat::test
