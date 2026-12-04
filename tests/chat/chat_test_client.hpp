#pragma once

#include "common/Crypto.hpp"
#include "support/streaming_http_client.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <thread>

namespace chat::test
{
using Json = nlohmann::json;
using Event = std::pair<std::string, Json>;

inline std::string RequiredEnvironment(const char *key)
{
  if (const auto *value = std::getenv(key))
    return value;
  throw std::runtime_error(std::string(key) + " is required");
}

inline std::uint16_t FixturePort(const char *key)
{
  const auto text = RequiredEnvironment(key);
  unsigned int port = 0;
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), port);
  if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size() ||
      port == 0 || port > std::numeric_limits<std::uint16_t>::max())
    throw std::runtime_error(std::string(key) + " is not a valid port");
  return static_cast<std::uint16_t>(port);
}

class ChatStream
{
public:
  ChatStream(std::uint16_t port, const std::string &cookie, const Json &request, int timeout_seconds = 10)
      : connection_(port, timeout_seconds), reader_(Send(cookie, request)) {}

  std::optional<SseFrame> NextFrame() { return reader_.Next(); }
  void Reset() { connection_.Reset(); }

  std::optional<Event> Next()
  {
    while (const auto frame = reader_.Next())
    {
      const auto event = frame->find("event");
      if (event != frame->end())
        return Event{event->second, Json::parse(frame->at("data"))};
    }
    return std::nullopt;
  }

  Event Read()
  {
    if (auto event = Next())
      return std::move(*event);
    throw std::runtime_error("all SSE events were consumed before the required event");
  }

  std::vector<Event> Collect()
  {
    std::vector<Event> events;
    while (auto event = Next())
      events.push_back(std::move(*event));
    return events;
  }

private:
  StreamingHttpConnection &Send(const std::string &cookie, const Json &request)
  {
    connection_.SendChat(cookie, request);
    return connection_;
  }

  StreamingHttpConnection connection_;
  SseReader reader_;
};

inline std::vector<std::string> EventNames(const std::vector<Event> &events)
{
  std::vector<std::string> names;
  names.reserve(events.size());
  for (const auto &[name, payload] : events)
    names.push_back(name);
  return names;
}

class ChatClient
{
public:
  explicit ChatClient(std::uint16_t port, std::string cookie = {})
      : port_(port), cookie_(std::move(cookie)) {}

  static ChatClient FromEnvironment()
  {
    return ChatClient(FixturePort("CHAT_TEST_PORT"), RequiredEnvironment("CHAT_TEST_SESSION_COOKIE"));
  }

  Json Get(const std::string &path, long status = 200) const
  { return Checked(Request("GET", path, std::nullopt, Headers(), port_), status, path).Json(); }

  Json Post(const std::string &path, const Json &body, long status = 200) const
  { return Checked(Submit(path, body, 5000L), status, path).Json(); }

  Response Submit(const std::string &path, const Json &body, long timeout_ms = 15000L) const
  {
    auto headers = Headers();
    headers.emplace_back("Content-Type: application/json");
    headers.emplace_back("X-Chat-Request: 1");
    const auto url = "http://127.0.0.1:" + std::to_string(port_) + path;
    return RequestUrl("POST", url, body.dump(), headers, timeout_ms);
  }

  void Login()
  {
    const auto name = "chat_test_" + crypto::Random(6);
    const std::string password = "isolated chat test account";
    Post("/api/auth/register", {{"username", name}, {"password", password}}, 201);
    Login(name, password);
  }

  void Login(const std::string &identifier, const std::string &password)
  {
    const std::string path = "/api/auth/login";
    const auto response = Checked(Submit(path, {{"identifier", identifier}, {"password", password}}, 5000L), 200, path);
    const auto cookie = response.Header("Set-Cookie");
    if (cookie.empty())
      throw std::runtime_error("chat fixture account received no login cookie");
    cookie_ = cookie.substr(0, cookie.find(';'));
  }

  std::string Conversation(const std::string &title) const
  {
    return Post("/api/conversations", {{"title", title}}, 201)
        .at("conversation").at("id").get<std::string>();
  }

  ChatStream Stream(const Json &request, int timeout_seconds = 10) const
  { return ChatStream(port_, cookie_, request, timeout_seconds); }
  std::vector<Event> Complete(const Json &request) const { return Stream(request).Collect(); }

  Json History(const std::string &conversation) const
  { return Get("/api/conversation?id=" + conversation); }

  Json Latest(const std::string &conversation) const
  { return History(conversation).at("messages").back(); }

  Json Settled(const std::string &conversation, std::chrono::milliseconds timeout = std::chrono::seconds(3)) const
  {
    using namespace std::chrono_literals;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    do
    {
      auto saved = History(conversation);
      if (saved.at("conversation").at("active_message_id").is_null())
        return saved;
      std::this_thread::sleep_for(50ms);
    } while (std::chrono::steady_clock::now() < deadline);
    throw std::runtime_error("history did not record the terminal state within " + std::to_string(timeout.count()) + " ms");
  }

private:
  std::vector<std::string> Headers() const
  {
    if (cookie_.empty())
      return {};
    return {"Cookie: " + cookie_};
  }

  static Response Checked(Response response, long status, const std::string &path)
  {
    if (response.status != status)
      throw std::runtime_error(path + " returned HTTP " + std::to_string(response.status) +
                               " (expected " + std::to_string(status) + "): " + response.body.substr(0, 500));
    return response;
  }

  std::uint16_t port_;
  std::string cookie_;
};
} // namespace chat::test
