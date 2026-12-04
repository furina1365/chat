#include "common/Crypto.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace
{
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto lease = 3s;
constexpr double beyond_lease = 4.6;

unsigned ParseUnsigned(std::string_view text, int base = 10)
{
  unsigned value{};
  const auto parsed = std::from_chars(text.data(), text.data() + text.size(), value, base);
  if (parsed.ec != std::errc{} || parsed.ptr != text.data() + text.size())
    throw std::runtime_error("Invalid HTTP value: " + std::string(text));
  return value;
}

class Connection
{
public:
  explicit Connection(unsigned port) : fd_(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0))
  {
    if (fd_ < 0)
      throw std::runtime_error("Cannot create generation lease test socket");
    const timeval timeout{15, 0};
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<std::uint16_t>(port));
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0 ||
        setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0 ||
        connect(fd_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) < 0)
    {
      close(fd_);
      throw std::runtime_error("Cannot connect to generation lease test endpoint");
    }
  }

  ~Connection()
  {
    if (fd_ >= 0)
      close(fd_);
  }
  Connection(const Connection &) = delete;
  Connection &operator=(const Connection &) = delete;

  void Send(std::string_view payload)
  {
    while (!payload.empty())
    {
      const auto sent = send(fd_, payload.data(), payload.size(), MSG_NOSIGNAL);
      if (sent <= 0)
        throw std::runtime_error("Cannot send generation lease HTTP request");
      payload.remove_prefix(static_cast<std::size_t>(sent));
    }
  }

  std::string ReadThrough(std::string_view delimiter)
  {
    auto end = buffer_.find(delimiter);
    while (end == std::string::npos)
    {
      Receive();
      end = buffer_.find(delimiter);
    }
    auto value = buffer_.substr(0, end);
    buffer_.erase(0, end + delimiter.size());
    return value;
  }

  std::string ReadBytes(std::size_t length)
  {
    if (length > 1024 * 1024)
      throw std::runtime_error("Generation lease HTTP response is too large");
    while (buffer_.size() < length)
      Receive();
    auto value = buffer_.substr(0, length);
    buffer_.erase(0, length);
    return value;
  }

  void Reset()
  {
    const linger reset{1, 0};
    if (setsockopt(fd_, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) < 0)
      throw std::runtime_error("Cannot set TCP reset behavior");
    close(fd_);
    fd_ = -1;
  }

private:
  void Receive()
  {
    char data[4096];
    const auto size = recv(fd_, data, sizeof(data), 0);
    if (size <= 0)
      throw std::runtime_error("Incomplete generation lease HTTP response");
    buffer_.append(data, static_cast<std::size_t>(size));
    if (buffer_.size() > 1024 * 1024)
      throw std::runtime_error("Generation lease HTTP response is too large");
  }

  int fd_;
  std::string buffer_;
};

struct Head
{
  unsigned status;
  std::string fields;

  std::string Header(const std::string &name) const
  {
    const auto prefix = "\r\n" + name + ": ";
    auto start = fields.find(prefix);
    if (start == fields.npos)
      return {};
    start += prefix.size();
    return fields.substr(start, fields.find("\r\n", start) - start);
  }
};

Head ReadHead(Connection &wire)
{
  auto bytes = wire.ReadThrough("\r\n\r\n");
  const auto from = bytes.find(' ');
  const auto to = bytes.find(' ', from + 1);
  if (bytes.compare(0, 7, "HTTP/1.") != 0 || from == bytes.npos || to == bytes.npos)
    throw std::runtime_error("Invalid generation lease HTTP response: " + bytes);
  return {ParseUnsigned(std::string_view(bytes).substr(from + 1, to - from - 1)), std::move(bytes)};
}

void SendRequest(Connection &wire, unsigned port, const std::string &path, const Json &data,
                 const std::string &cookie = {})
{
  const auto method = data.is_null() ? "GET " : "POST ";
  std::string request = method + path + " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
                        "\r\nConnection: close\r\n";
  if (!cookie.empty())
    request += "Cookie: " + cookie + "\r\n";
  if (data.is_null())
  {
    wire.Send(request + "\r\n");
    return;
  }
  const auto body = data.dump();
  request += "X-Chat-Request: 1\r\nContent-Type: application/json\r\nContent-Length: " +
             std::to_string(body.size()) + "\r\n\r\n" + body;
  wire.Send(request);
}

struct Reply
{
  Json body;
  std::string cookie;
};

Reply Request(unsigned port, const std::string &path, unsigned expected, const Json &data = nullptr,
              const std::string &cookie = {})
{
  Connection wire(port);
  SendRequest(wire, port, path, data, cookie);
  const auto response = ReadHead(wire);
  const auto body = wire.ReadBytes(ParseUnsigned(response.Header("Content-Length")));
  if (response.status != expected)
    throw std::runtime_error(path + " returned HTTP " + std::to_string(response.status) + ": " + body);
  const auto stored = response.Header("Set-Cookie");
  return {Json::parse(body), stored.substr(0, stored.find(';'))};
}

struct Event
{
  std::string name;
  Json data;
  Clock::duration elapsed;
};

class Stream
{
public:
  Stream(unsigned port, const std::string &cookie, const Json &payload) : wire_(port), started_(Clock::now())
  {
    SendRequest(wire_, port, "/api/chat", payload, cookie);
    const auto response = ReadHead(wire_);
    if (response.status != 200 || response.Header("Transfer-Encoding") != "chunked" ||
        response.Header("Content-Type").find("text/event-stream") != 0)
      throw std::runtime_error("Expected HTTP 200 with chunked SSE: " + response.fields);
  }

  std::optional<Event> Next()
  {
    for (;;)
    {
      auto boundary = pending_.find("\n\n");
      if (boundary != std::string::npos)
      {
        const auto frame = pending_.substr(0, boundary);
        pending_.erase(0, boundary + 2);
        std::istringstream lines(frame);
        std::string line, name, data;
        while (std::getline(lines, line))
        {
          if (line.compare(0, 7, "event: ") == 0)
            name = line.substr(7);
          if (line.compare(0, 6, "data: ") == 0)
            data = line.substr(6);
        }
        if (!name.empty())
          return Event{std::move(name), Json::parse(data), Clock::now() - started_};
        continue;
      }
      const auto size_line = wire_.ReadThrough("\r\n");
      const auto size = ParseUnsigned(std::string_view(size_line).substr(0, size_line.find(';')), 16);
      if (!size)
      {
        while (!wire_.ReadThrough("\r\n").empty())
        {}
        if (!pending_.empty())
          throw std::runtime_error("SSE ended mid-event");
        return std::nullopt;
      }
      pending_ += wire_.ReadBytes(size);
      if (wire_.ReadBytes(2) != "\r\n")
        throw std::runtime_error("SSE HTTP chunk delimiter missing");
    }
  }

  Event ReadEvent(const std::string &name)
  {
    for (auto event = Next(); event; event = Next())
      if (event->name == name)
        return *event;
    throw std::runtime_error("SSE closed without the " + name + " event");
  }

  std::vector<Event> ReadAll()
  {
    std::vector<Event> events;
    for (auto event = Next(); event; event = Next())
      events.push_back(std::move(*event));
    return events;
  }

  void Reset() { wire_.Reset(); }

private:
  Connection wire_;
  Clock::time_point started_;
  std::string pending_;
};

struct Chat
{
  std::string server;
  unsigned port;
  std::string name_space;
  std::string cookie;

  void Login()
  {
    const auto username = "lease_" + crypto::Random(8);
    const auto password = "isolated lease regression password";
    Request(port, "/api/auth/register", 201, {{"username", username}, {"password", password}});
    cookie = Request(port, "/api/auth/login", 200, {{"identifier", username}, {"password", password}}).cookie;
    if (cookie.empty())
      throw std::runtime_error("Lease test login returned no cookie");
  }

  Json Api(const std::string &path, unsigned expected, const Json &body = nullptr) const
  {
    return Request(port, path, expected, body, cookie).body;
  }

  std::string Conversation(const std::string &title) const
  {
    return Api("/api/conversations", 201, {{"title", title}}).at("conversation").at("id");
  }

  Json View(const std::string &id) const
  {
    return Api("/api/conversation?id=" + id, 200);
  }
};

Json Payload(const std::string &conversation, bool stream, const Json &action)
{
  Json payload{{"conversation_id", conversation}, {"request_id", crypto::Random(16)}, {"provider", "local-test"},
               {"model", "lease-model"}, {"stream", stream}};
  payload.update(action);
  return payload;
}

Json FindMessage(const Json &messages, const Json &id)
{
  for (const auto &message : messages)
    if (message.at("id") == id)
      return message;
  throw std::runtime_error("No message " + id.dump() + " in lease test history");
}

std::vector<std::string> EventNames(const std::vector<Event> &events)
{
  std::vector<std::string> names;
  for (const auto &event : events)
    names.push_back(event.name);
  return names;
}

void WaitFor(Clock::duration timeout, const std::string &description, const std::function<bool()> &probe)
{
  const auto deadline = Clock::now() + timeout;
  do
  {
    if (probe())
      return;
    std::this_thread::sleep_for(20ms);
  } while (Clock::now() < deadline);
  throw std::runtime_error("Timed out waiting for " + description);
}

class GenerationLease : public testing::Test
{
protected:
  void SetUp() override
  {
    const auto *port = std::getenv("CHAT_LEASE_CONTROL_PORT");
    ASSERT_TRUE(port) << "Run this suite with tests.history.generation_lease_fixture.";
    control_port_ = ParseUnsigned(port);
  }

  void TearDown() override
  {
    for (const auto &server : servers_)
    {
      try { Control({{"action", "stop"}, {"server", server}}); }
      catch (const std::exception &error) { ADD_FAILURE() << error.what(); }
    }
  }

  Json Control(const Json &request) const
  {
    return Request(control_port_, "/fixture", 200, request).body;
  }

  Chat Start(Json options = Json::object(), const std::string &cookie = {})
  {
    options["action"] = "start";
    const auto started = Control(options);
    Chat chat{started.at("server"), started.at("port"), started.at("namespace"), cookie};
    servers_.push_back(chat.server);
    if (chat.cookie.empty())
      chat.Login();
    return chat;
  }

  std::string Model(const Json &entries)
  {
    const auto key = "scenario-" + crypto::Random(8);
    Control({{"action", "scenario"}, {"name", key}, {"entries", entries}});
    return key;
  }

  Json ModelStatus(const std::string &name) const
  {
    return Control({{"action", "status"}, {"name", name}});
  }

  void ExpectCompleted(const Chat &chat, const std::string &id, const Json &message_id, const std::string &content)
  {
    const auto view = chat.View(id);
    EXPECT_TRUE(view.at("conversation").at("active_message_id").is_null());
    const auto message = FindMessage(view.at("messages"), message_id);
    EXPECT_EQ(message.at("state"), "completed");
    EXPECT_EQ(message.at("content"), content);
  }

  void CheckTakeover(bool complete_old);
  unsigned control_port_{};
  std::vector<std::string> servers_;
};

TEST_F(GenerationLease, SilentStreamPreservesActiveGenerationBeyondInitialLease)
{
  const auto chat = Start();
  const auto key = Model(Json::array({{{"mode", "silent"}, {"delay", beyond_lease}}}));
  const auto id = chat.Conversation("silent-stream");
  Stream stream(chat.port, chat.cookie, Payload(id, true, {{"content", key}}));
  const auto assistant = stream.ReadEvent("meta").data.at("assistant_message_id");

  std::this_thread::sleep_for(lease + 500ms);
  const auto midway = chat.View(id);
  EXPECT_EQ(midway.at("conversation").at("active_message_id"), assistant);
  EXPECT_EQ(FindMessage(midway.at("messages"), assistant).at("state"), "generating");
  chat.Api("/api/chat", 409, Payload(id, false, {{"content", "concurrent"}}));

  const auto rest = stream.ReadAll();
  ASSERT_EQ(EventNames(rest), (std::vector<std::string>{"delta", "done"}));
  EXPECT_EQ(rest[0].data.at("text"), "ok");
  EXPECT_EQ(rest[1].data.at("finish_reason"), "stop");
  EXPECT_GT(rest.back().elapsed, lease);
  EXPECT_EQ(chat.View(id).at("conversation").at("current_message_id"), assistant);
  ExpectCompleted(chat, id, assistant, "ok");
}

TEST_F(GenerationLease, HeartbeatStreamCompletesAfterInitialLease)
{
  const auto chat = Start();
  const auto key = Model(Json::array({{{"mode", "heartbeat"}, {"delay", beyond_lease}}}));
  const auto id = chat.Conversation("heartbeat-stream");
  Stream stream(chat.port, chat.cookie, Payload(id, true, {{"content", key}}));
  const auto events = stream.ReadAll();
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"meta", "delta", "done"}));
  EXPECT_EQ(events[1].data.at("text"), "ok");
  EXPECT_GT(events.back().elapsed, lease);
  ExpectCompleted(chat, id, events.front().data.at("assistant_message_id"), "ok");
}

TEST_F(GenerationLease, NonstreamReplyCompletesAfterInitialLease)
{
  const auto chat = Start();
  const auto key = Model(Json::array({{{"mode", "non-stream"}, {"delay", beyond_lease}}}));
  const auto id = chat.Conversation("non-stream");
  const auto begin = Clock::now();
  const auto reply = chat.Api("/api/chat", 200, Payload(id, false, {{"content", key}}));
  EXPECT_GT(Clock::now() - begin, lease);
  EXPECT_EQ(reply.at("reply"), "ok");
  EXPECT_EQ(reply.at("finish_reason"), "stop");
  ExpectCompleted(chat, id, reply.at("assistant_message_id"), "ok");
}

TEST_F(GenerationLease, QueuedGenerationRetainsLeasePastTheInitialDeadline)
{
  const auto chat = Start({{"server_options", {{"worker_threads", 1}}}});
  const auto first_key = Model(Json::array({{{"mode", "silent"}, {"delay", beyond_lease}, {"reply", "first"}}}));
  const auto second_key = Model(Json::array({{{"mode", "silent"}, {"delay", 0.1}, {"reply", "second"}}}));
  const auto first_id = chat.Conversation("queued-1");
  const auto second_id = chat.Conversation("queued-2");
  Stream first(chat.port, chat.cookie, Payload(first_id, true, {{"content", first_key}}));
  WaitFor(3s, "first request to reach upstream", [&] { return ModelStatus(first_key).at("started").get<bool>(); });
  Stream second(chat.port, chat.cookie, Payload(second_id, true, {{"content", second_key}}));

  std::this_thread::sleep_for(lease + 500ms);
  EXPECT_FALSE(chat.View(second_id).at("conversation").at("active_message_id").is_null());
  EXPECT_FALSE(ModelStatus(second_key).at("started").get<bool>());
  const auto first_events = first.ReadAll();
  const auto second_events = second.ReadAll();
  ASSERT_EQ(EventNames(first_events), (std::vector<std::string>{"meta", "delta", "done"}));
  ASSERT_EQ(EventNames(second_events), (std::vector<std::string>{"meta", "delta", "done"}));
  EXPECT_EQ(first_events[1].data.at("text"), "first");
  EXPECT_EQ(second_events[1].data.at("text"), "second");
  ExpectCompleted(chat, second_id, second_events.front().data.at("assistant_message_id"), "second");
}

TEST_F(GenerationLease, RestartAfterSigkillRetainsPartialContentAndReclaimsExpiredLease)
{
  const auto original = Start();
  const auto key = Model(Json::array({{{"mode", "gate"}, {"reply", "never"},
                                      {"partial", Json::array({"partial-", "before-crash"})}},
                                     {{"mode", "non-stream"}, {"delay", 0.05}, {"reply", "recovered"}}}));
  const auto id = original.Conversation("crash-recovery");
  Stream stream(original.port, original.cookie, Payload(id, true, {{"content", key}}));
  const auto assistant = stream.ReadEvent("meta").data.at("assistant_message_id");
  const auto first = stream.ReadEvent("delta").data.at("text").get<std::string>();
  const auto second = stream.ReadEvent("delta").data.at("text").get<std::string>();
  EXPECT_EQ(first + second, "partial-before-crash");
  WaitFor(2s, "upstream to start", [&] { return ModelStatus(key).at("started").get<bool>(); });
  WaitFor(3s, "partial reply to be persisted", [&] {
    return FindMessage(original.View(id).at("messages"), assistant).at("content") == "partial-before-crash";
  });

  const auto killed_at = Clock::now();
  const auto killed = Control({{"action", "kill"}, {"server", original.server}});
  EXPECT_EQ(killed.at("exit_code"), -9);
  servers_.erase(std::find(servers_.begin(), servers_.end(), original.server));
  const auto restarted = Start({{"namespace", original.name_space}}, original.cookie);
  std::this_thread::sleep_until(killed_at + lease + 400ms);

  const auto view = restarted.View(id);
  EXPECT_TRUE(view.at("conversation").at("active_message_id").is_null());
  const auto partial = FindMessage(view.at("messages"), assistant);
  EXPECT_EQ(partial.at("state"), "interrupted");
  EXPECT_EQ(partial.at("content"), "partial-before-crash");
  const auto reply = restarted.Api("/api/chat", 200, Payload(id, false, {
      {"regenerate_message_id", view.at("messages").at(0).at("id")}}));
  EXPECT_EQ(reply.at("reply"), "recovered");
}

TEST_F(GenerationLease, DisconnectReleasesUpstreamAndClearsTheLease)
{
  const auto chat = Start();
  const auto key = Model(Json::array({{{"mode", "gate"}, {"reply", "never"}}}));
  const auto id = chat.Conversation("cancel-release");
  Stream stream(chat.port, chat.cookie, Payload(id, true, {{"content", key}}));
  const auto assistant = stream.ReadEvent("meta").data.at("assistant_message_id");
  WaitFor(2s, "upstream to start", [&] { return ModelStatus(key).at("started").get<bool>(); });
  timespec cancelled{};
  ASSERT_EQ(clock_gettime(CLOCK_MONOTONIC, &cancelled), 0);
  stream.Reset();
  Json model_status;
  WaitFor(1500ms, "upstream to release after TCP reset", [&] {
    model_status = ModelStatus(key);
    return model_status.at("released").get<bool>();
  });
  const double cancelled_at = static_cast<double>(cancelled.tv_sec) + cancelled.tv_nsec / 1e9;
  const double latency = model_status.at("released_at").get<double>() - cancelled_at;
  EXPECT_GE(latency, 0);
  EXPECT_LT(latency, 0.5);

  Json view;
  WaitFor(1500ms, "cancelled generation to clear its lease", [&] {
    view = chat.View(id);
    return view.at("conversation").at("active_message_id").is_null();
  });
  EXPECT_EQ(FindMessage(view.at("messages"), assistant).at("state"), "interrupted");
}

void GenerationLease::CheckTakeover(bool complete_old)
{
  const auto chat = Start();
  const auto key = Model(Json::array({{{"mode", "gate"}, {"reply", "stale-reply"}},
                                     {{"mode", "non-stream"}, {"delay", 0.05}, {"reply", "new-reply"}}}));
  const auto id = chat.Conversation("stale-takeover");
  Stream stream(chat.port, chat.cookie, Payload(id, true, {{"content", key}}));
  const auto first = stream.ReadEvent("meta");
  WaitFor(3s, "old upstream request to start", [&] { return ModelStatus(key).at("started").get<bool>(); });
  Control({{"action", "expire"}, {"conversation", id}});
  const auto new_reply = chat.Api("/api/chat", 200, Payload(id, false, {
      {"regenerate_message_id", first.data.at("user_message_id")}}));
  EXPECT_EQ(new_reply.at("reply"), "new-reply");

  if (complete_old)
  {
    EXPECT_FALSE(ModelStatus(key).at("released").get<bool>());
    Control({{"action", "release"}, {"name", key}});
  }
  else
    WaitFor(lease + 1500ms, "renewal to cancel the superseded upstream request", [&] {
      return ModelStatus(key).at("released").get<bool>();
    });

  const auto events = stream.ReadAll();
  const auto names = EventNames(events);
  ASSERT_FALSE(events.empty());
  if (complete_old)
  {
    EXPECT_EQ(names, (std::vector<std::string>{"error"}));
  }
  EXPECT_EQ(names.back(), "error");
  EXPECT_EQ(std::find(names.begin(), names.end(), "done"), names.end());
  EXPECT_EQ(events.back().data.at("code"), "history_unavailable");

  const auto view = chat.View(id);
  EXPECT_TRUE(view.at("conversation").at("active_message_id").is_null());
  EXPECT_EQ(view.at("conversation").at("current_message_id"), new_reply.at("assistant_message_id"));
  const auto replacement = FindMessage(view.at("messages"), new_reply.at("assistant_message_id"));
  EXPECT_EQ(replacement.at("state"), "completed");
  EXPECT_EQ(replacement.at("content"), "new-reply");
  const auto items = chat.Api("/api/conversation/messages?conversation_id=" + id, 200).at("items");
  const auto original = FindMessage(items, first.data.at("assistant_message_id"));
  EXPECT_EQ(original.at("state"), "interrupted");
  EXPECT_NE(original.at("content"), "stale-reply");
}

TEST_F(GenerationLease, RenewalCancelsARequestWhoseLeaseHasBeenTakenOver)
{
  CheckTakeover(false);
}

TEST_F(GenerationLease, LateUpstreamCompletionCannotPublishOrReplaceTheNewReply)
{
  CheckTakeover(true);
}

TEST_F(GenerationLease, StartupRejectsInvalidLeaseValuesAndAcceptsTheDefault)
{
  for (const auto &lease_value : Json::array({0, -1, 500, 999, "3000", true, 1000.5}))
  {
    SCOPED_TRACE(lease_value.dump());
    const auto result = Control({{"action", "check_config"}, {"lease", lease_value}});
    EXPECT_NE(result.at("exit_code"), 0);
    EXPECT_NE(result.at("output").get<std::string>().find("generation_lease_ms"), std::string::npos);
  }
  const auto chat = Start({{"default_lease", true}});
  EXPECT_FALSE(chat.Conversation("default lease").empty());
}
} // namespace
