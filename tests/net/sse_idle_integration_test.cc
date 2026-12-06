#include "../support/streaming_http_client.hpp"
#include "common/Crypto.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{
using chat::test::Request;
using chat::test::SseFrame;
using chat::test::SseReader;
using chat::test::StreamingHttpConnection;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr double idle_seconds = 60;
constexpr double upstream_idle = 1.6;
constexpr double model_timeout = 3;
constexpr double connection_timeout = 1;
constexpr double lease_seconds = 3;

std::string Environment(const char *key)
{
  const char *value = std::getenv(key);
  if (!value)
    throw std::runtime_error(std::string("required test environment: ") + key);
  return value;
}

std::uint16_t Port(const char *key)
{
  const auto source = Environment(key);
  std::uint16_t port = 0;
  const auto parsed = std::from_chars(source.data(), source.data() + source.size(), port);
  if (parsed.ec != std::errc{} || parsed.ptr != source.data() + source.size() || !port)
    throw std::runtime_error(std::string("invalid port in test environment: ") + key);
  return port;
}

double Seconds(Clock::time_point start)
{ return std::chrono::duration<double>(Clock::now() - start).count(); }

std::string Field(const SseFrame &frame, std::string_view name)
{
  const auto field = frame.find(name);
  return field == frame.end() ? std::string{} : field->second;
}

struct TimedFrame
{
  double elapsed;
  SseFrame frame;
};

struct Event
{
  double elapsed;
  std::string name;
  Json body;
};

std::vector<Event> Events(const std::vector<TimedFrame> &frames)
{
  std::vector<Event> events;
  for (const auto &value : frames)
    if (const auto name = value.frame.find("event"); name != value.frame.end())
      events.push_back({value.elapsed, name->second, Json::parse(value.frame.at("data"))});
  return events;
}

std::vector<std::string> EventNames(const std::vector<Event> &events)
{
  std::vector<std::string> names;
  for (const auto &event : events)
    names.push_back(event.name);
  return names;
}

class Chat
{
public:
  explicit Chat(std::uint16_t port) : port_(port), cookie_(Environment("CHAT_TEST_COOKIE")) {}

  std::string Conversation(const std::string &title) const
  {
    const auto response = Request("POST", "/api/conversations", Json({{"title", title}}).dump(),
                                  {"Cookie: " + cookie_, "Content-Type: application/json", "X-Chat-Request: 1"},
                                  port_);
    if (response.status != 201)
      throw std::runtime_error("create conversation: " + response.body);
    return response.Json().at("conversation").at("id").get<std::string>();
  }

  Json View(const std::string &conversation) const
  {
    const auto response = Request("GET", "/api/conversation?id=" + conversation, std::nullopt,
                                  {"Cookie: " + cookie_}, port_);
    if (response.status != 200)
      throw std::runtime_error("read conversation: " + response.body);
    return response.Json();
  }

  void Stream(StreamingHttpConnection &connection, const std::string &conversation,
              const std::string &name, const std::string &model) const
  {
    connection.SendChat(cookie_, Json{
        {"conversation_id", conversation}, {"request_id", crypto::Random(16)},
        {"content", name}, {"provider", "local-test"}, {"model", model}, {"stream", true},
    });
  }

private:
  std::uint16_t port_;
  std::string cookie_;
};

class PressureFixture
{
public:
  explicit PressureFixture(std::string name) : name_(std::move(name)), port_(Port("CHAT_TEST_CONTROL_PORT")) {}
  ~PressureFixture()
  {
    try { Query("stop"); }
    catch (...) {}
  }

  Json Query(const char *action, std::uint16_t peer_port = 0) const
  {
    const auto response = Request("POST", "/fixture",
                                  Json({{"case", name_}, {"action", action}, {"peer_port", peer_port}}).dump(),
                                  {"Content-Type: application/json"}, port_);
    if (response.status != 200)
      throw std::runtime_error("query backpressure fixture: " + response.body);
    return response.Json();
  }

private:
  std::string name_;
  std::uint16_t port_;
};

struct StreamResult
{
  std::string conversation;
  std::vector<TimedFrame> frames;
};

class SseIdle : public testing::Test
{
protected:
  void SetUp() override { server_port_ = Port("CHAT_TEST_PORT"); }

  StreamResult Stream(const std::string &name, const std::string &model,
                      const std::function<void(const std::string &, const TimedFrame &)> &inspect = {}) const
  {
    const Chat chat(server_port_);
    StreamResult result{chat.Conversation(name), {}};
    StreamingHttpConnection socket(server_port_);
    const auto start = Clock::now();
    chat.Stream(socket, result.conversation, name, model);
    SseReader reader(socket);
    while (auto event = reader.Next())
    {
      const auto elapsed = Seconds(start);
      if (elapsed >= idle_seconds + 15)
        throw std::runtime_error("SSE did not finish within the test window");
      result.frames.push_back({elapsed, std::move(*event)});
      if (inspect)
        inspect(result.conversation, result.frames.back());
    }
    EXPECT_LT(Seconds(start), idle_seconds + 15);
    return result;
  }

  Json Reply(const Json &view, const Json &id) const
  {
    const auto &messages = view.at("messages");
    const auto message = std::find_if(messages.begin(), messages.end(),
                                     [&id](const Json &entry) { return entry.at("id") == id; });
    if (message == messages.end())
      throw std::runtime_error("assistant reply not present in history: " + view.dump());
    return *message;
  }

  Json ExpectRetainedPartialOutput(const std::string &conversation, const std::vector<Event> &events) const
  {
    const auto view = Chat(server_port_).View(conversation);
    const auto reply = Reply(view, events.front().body.at("assistant_message_id"));
    EXPECT_TRUE(view.at("conversation").at("active_message_id").is_null()) << view;
    EXPECT_EQ(reply.at("state"), "failed");
    EXPECT_EQ(reply.at("content"), "partial reply");
    EXPECT_EQ(reply.at("reasoning"), "partial reasoning");
    EXPECT_EQ(reply.at("error"), events.back().body.at("error"));
    return reply;
  }

  void ExpectIdleConnectionToClose(bool partial_request) const;
  void ExpectBlockedReceiverToClose(const std::string &name, bool slow_reader) const;

  std::uint16_t server_port_{};
};

TEST_F(SseIdle, BodyRemainsActiveAcrossIdleTimeout)
{
  const auto result = Stream("body", "steady-upstream");
  const auto events = Events(result.frames);
  std::vector<std::string> expected{"meta"};
  expected.insert(expected.end(), 17, "delta");
  expected.push_back("done");
  ASSERT_EQ(EventNames(events), expected);
  EXPECT_GT(result.frames.back().elapsed, idle_seconds);
  EXPECT_LT(events[1].elapsed, 5);
  EXPECT_GT(events[17].elapsed, idle_seconds);
  for (std::size_t index = 0; index < 17; ++index)
    EXPECT_EQ(events[index + 1].body.at("text"), std::to_string(index) + ",");
}

TEST_F(SseIdle, DownstreamHeartbeatKeepsSilentStreamOpen)
{
  const auto result = Stream("heartbeat", "long-timeout");
  const auto events = Events(result.frames);
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"meta", "delta", "done"}));
  EXPECT_GT(result.frames.back().elapsed, idle_seconds);
  EXPECT_EQ(events[1].body.at("text"), "delayed reply");
  EXPECT_GT(events[1].elapsed, idle_seconds);
  bool early_ping = false;
  bool late_ping = false;
  for (const auto &frame : result.frames)
  {
    if (Field(frame.frame, "comment") != "ping")
      continue;
    early_ping |= frame.elapsed < idle_seconds;
    late_ping |= idle_seconds < frame.elapsed && frame.elapsed < events[1].elapsed;
  }
  EXPECT_TRUE(early_ping);
  EXPECT_TRUE(late_ping);
}

void SseIdle::ExpectIdleConnectionToClose(bool partial_request) const
{
  StreamingHttpConnection socket(server_port_, 64);
  auto start = Clock::now();
  if (partial_request)
  {
    socket.Send("POST /api/chat HTTP/1.1\r\nHost: localhost\r\nContent-Length: 32\r\n\r\n{");
    std::this_thread::sleep_for(4s);
    start = Clock::now();
    socket.Send("\"content\"");
  }
  EXPECT_TRUE(socket.ReadAvailable(1).empty()) << "idle connection returned data instead of EOF";
  const auto elapsed = Seconds(start);
  EXPECT_GE(elapsed, idle_seconds - 0.5);
  EXPECT_LE(elapsed, idle_seconds + 3);
}

TEST_F(SseIdle, IdleConnectionClosesAfterOneMinute)
{ ExpectIdleConnectionToClose(false); }

TEST_F(SseIdle, PartialRequestResetsIdleTimer)
{ ExpectIdleConnectionToClose(true); }

TEST_F(SseIdle, UpstreamHeartbeatsDoNotResetTotalDeadline)
{
  const auto result = Stream("model-timeout", "short-timeout");
  const auto events = Events(result.frames);
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"meta", "delta", "reasoning_delta", "error"}));
  const auto elapsed = events.back().elapsed - events.front().elapsed;
  EXPECT_GE(elapsed, model_timeout - 0.25);
  EXPECT_LT(elapsed, model_timeout + 0.8);
  EXPECT_EQ(events.back().body.at("code"), "upstream_timeout");
  EXPECT_NE(events.back().body.at("error").get<std::string>().find("已达到单次调用总时限"), std::string::npos);
  EXPECT_EQ(events[1].body.at("text"), "partial reply");
  EXPECT_EQ(events[2].body.at("text"), "partial reasoning");
  EXPECT_EQ(ExpectRetainedPartialOutput(result.conversation, events).at("finish_reason"), "length");
}

TEST_F(SseIdle, NoFirstByteTriggersUpstreamIdleDeadline)
{
  const auto result = Stream("upstream-first-byte", "short-upstream-idle");
  const auto events = Events(result.frames);
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"meta", "error"}));
  const auto elapsed = events.back().elapsed - events.front().elapsed;
  EXPECT_GE(elapsed, upstream_idle - 0.2);
  EXPECT_LT(elapsed, upstream_idle + 0.8);
  EXPECT_EQ(events.back().body.at("code"), "upstream_idle_timeout");
  EXPECT_NE(events.back().body.at("error").get<std::string>().find("流式响应空闲超时"), std::string::npos);
  EXPECT_TRUE(std::any_of(result.frames.begin(), result.frames.end(), [&events](const TimedFrame &frame) {
    return events.front().elapsed < frame.elapsed && frame.elapsed < events.back().elapsed &&
           Field(frame.frame, "comment") == "ping";
  }));
}

TEST_F(SseIdle, UpstreamIdleTimeoutPreservesPartialOutput)
{
  const auto result = Stream("upstream-idle-after-output", "short-upstream-idle");
  const auto events = Events(result.frames);
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"meta", "delta", "reasoning_delta", "error"}));
  const auto silence = events.back().elapsed - events[2].elapsed;
  EXPECT_GE(silence, upstream_idle - 0.2);
  EXPECT_LT(silence, upstream_idle + 0.8);
  EXPECT_EQ(events.back().body.at("code"), "upstream_idle_timeout");
  EXPECT_NE(events.back().body.at("error").get<std::string>().find("流式响应空闲超时"), std::string::npos);
  ExpectRetainedPartialOutput(result.conversation, events);
}

TEST_F(SseIdle, UpstreamHeartbeatsPreserveGenerationLease)
{
  double meta_elapsed = 0;
  Json assistant_id;
  bool retained = false;
  const auto result = Stream("upstream-heartbeat-lease", "short-upstream-idle",
      [&, this](const std::string &conversation, const TimedFrame &frame) {
        if (Field(frame.frame, "event") == "meta")
        {
          meta_elapsed = frame.elapsed;
          assistant_id = Json::parse(frame.frame.at("data")).at("assistant_message_id");
        }
        if (!assistant_id.is_null() && !retained && frame.elapsed - meta_elapsed > lease_seconds &&
            Field(frame.frame, "comment") == "ping")
        {
          const auto view = Chat(server_port_).View(conversation);
          EXPECT_EQ(view.at("conversation").at("active_message_id"), assistant_id) << view;
          retained = true;
        }
      });
  const auto events = Events(result.frames);
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"meta", "delta", "done"}));
  EXPECT_TRUE(retained);
  EXPECT_GT(events[1].elapsed - events[0].elapsed, lease_seconds);
  EXPECT_EQ(events[1].body.at("text"), "delayed reply");
  const auto view = Chat(server_port_).View(result.conversation);
  const auto reply = Reply(view, assistant_id);
  EXPECT_TRUE(view.at("conversation").at("active_message_id").is_null()) << view;
  EXPECT_EQ(reply.at("state"), "completed");
  EXPECT_EQ(reply.at("content"), events[1].body.at("text"));
}

TEST_F(SseIdle, StalledTlsTriggersConnectionDeadline)
{
  const auto result = Stream("model-connect-timeout", "stalled-tls");
  const auto events = Events(result.frames);
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"meta", "error"}));
  const auto elapsed = events.back().elapsed - events.front().elapsed;
  EXPECT_GE(elapsed, connection_timeout - 0.2);
  EXPECT_LT(elapsed, connection_timeout + 0.8);
  EXPECT_EQ(events.back().body.at("code"), "upstream_connect_timeout");
}

void SseIdle::ExpectBlockedReceiverToClose(const std::string &name, bool slow_reader) const
{
  const PressureFixture pressure(name);
  const Chat chat(server_port_);
  const auto conversation = chat.Conversation(name);
  StreamingHttpConnection socket(server_port_, 10, 4096);
  chat.Stream(socket, conversation, name, "long-timeout");
  SseReader reader(socket);
  bool seen_meta = false;
  while (const auto event = reader.Next())
  {
    if (Field(*event, "event") == "meta")
    {
      seen_meta = true;
      break;
    }
  }
  ASSERT_TRUE(seen_meta) << "backpressure stream ended before meta";
  const auto peer_port = socket.LocalPort();
  pressure.Query("fill");

  Json state;
  Json previous;
  int stable_samples = 0;
  const auto fill_start = Clock::now();
  while (Seconds(fill_start) < 15)
  {
    const auto snapshot = pressure.Query("snapshot", peer_port);
    const auto tcp = snapshot.at("socket");
    if (tcp.is_array() && tcp[0] != 0 && tcp[2] == true &&
        snapshot.at("payload_bytes").get<int>() - tcp[1].get<int>() >= 128 * 1024)
    {
      // A zero receive window can be visible while the kernel still accepts
      // buffered sends. Start timing after the send queue reaches its plateau.
      stable_samples = tcp == previous ? stable_samples + 1 : 1;
      previous = tcp;
      if (stable_samples == 3)
      {
        state = tcp;
        break;
      }
    }
    else
      stable_samples = 0;
    std::this_thread::sleep_for(100ms);
  }
  ASSERT_TRUE(state.is_array()) << "no zero window with unwritten SSE data";
  const auto blocked = Clock::now();
  const auto queued_at_block = pressure.Query("blocked").at("payload_bytes").get<int>();
  auto last_read = blocked;
  int reads = 0;
  Json released;
  while (Seconds(blocked) < idle_seconds + 3)
  {
    const auto snapshot = pressure.Query("snapshot", peer_port);
    ASSERT_TRUE(snapshot.at("alive").get<bool>()) << "server exited while the socket was blocked";
    const auto tcp = snapshot.at("socket");
    if (tcp.is_null() || tcp[0] != state[0])
    {
      released = snapshot;
      break;
    }
    ASSERT_EQ(tcp[1], state[1]) << "TCP output queue moved after the receive window closed: " << tcp;
    ASSERT_EQ(tcp[2], true) << "receive window opened while the client was blocked: " << tcp;
    if (slow_reader && Seconds(last_read) >= 1)
    {
      char byte = 0;
      ASSERT_EQ(recv(socket.Fd(), &byte, 1, MSG_DONTWAIT), 1) << "slow reader encountered unexpected EOF";
      last_read = Clock::now();
      ++reads;
    }
    std::this_thread::sleep_for(100ms);
  }
  ASSERT_TRUE(released.is_object()) << "blocked socket was not released on time";
  EXPECT_GE(Seconds(blocked), idle_seconds - 2);
  EXPECT_GE(released.at("payload_bytes").get<int>() - queued_at_block, 50 * 1024);
  ASSERT_TRUE(released.at("pulse_age").is_number()) << "mock upstream did not continue sending";
  EXPECT_LT(released.at("pulse_age").get<double>(), 2);
  if (slow_reader)
  {
    EXPECT_GE(reads, 45);
  }
}

TEST_F(SseIdle, BlockedReceiverTimesOut)
{ ExpectBlockedReceiverToClose("backpressure", false); }

TEST_F(SseIdle, ReadingOneByteDoesNotClearBackpressure)
{ ExpectBlockedReceiverToClose("slow-reader", true); }
} // namespace
