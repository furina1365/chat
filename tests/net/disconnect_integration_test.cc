#include "../support/streaming_http_client.hpp"
#include "common/Crypto.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{
using chat::test::Request;
using chat::test::Response;
using chat::test::SseFrame;
using chat::test::SseReader;
using chat::test::StreamingHttpConnection;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr double release_limit = 0.3;
const std::vector<std::string> complete_events{"meta", "delta", "done"};
const SseFrame connected{{"comment", "connected"}};

double Monotonic()
{
  timespec now{};
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
    throw std::system_error(errno, std::generic_category(), "read monotonic test clock");
  return now.tv_sec + now.tv_nsec / 1e9;
}

std::string Env(const char *key)
{
  const char *value = std::getenv(key);
  if (!value)
    throw std::runtime_error(std::string("required test environment: ") + key);
  return value;
}

std::uint16_t Port(const char *key)
{
  const auto text = Env(key);
  std::uint16_t port = 0;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), port);
  if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || !port)
    throw std::runtime_error(std::string("invalid port in test environment: ") + key);
  return port;
}

std::string EventName(const SseFrame &frame)
{
  const auto event = frame.find("event");
  return event == frame.end() ? std::string{} : event->second;
}

std::vector<std::string> ReadEvents(SseReader &reader)
{
  std::vector<std::string> events;
  while (auto frame = reader.Next())
  {
    auto event = EventName(*frame);
    if (!event.empty())
      events.push_back(std::move(event));
  }
  return events;
}

template <typename Predicate>
bool WaitFor(Predicate predicate, std::chrono::milliseconds timeout, std::chrono::milliseconds step = 10ms)
{
  const auto start = Clock::now();
  while (Clock::now() - start < timeout)
  {
    if (predicate())
      return true;
    std::this_thread::sleep_for(step);
  }
  return false;
}

enum class DisconnectMode { Fin, Reset, Fetch };

struct Turn
{
  std::string conversation;
  std::string name;
  Json body;
};

class Disconnect : public testing::Test
{
protected:
  void SetUp() override
  {
    port_ = Port("CHAT_TEST_PORT");
    control_port_ = Port("CHAT_TEST_CONTROL_PORT");
    cookie_ = Env("CHAT_TEST_COOKIE");
  }

  Turn NewTurn(const std::string &name, bool stream = true, bool partial = false,
               std::string conversation = {}) const
  {
    if (conversation.empty())
    {
      const auto created = Api("POST", "/api/conversations", Json{{"title", name}});
      if (created.status != 201)
        throw std::runtime_error("create conversation: " + created.body);
      conversation = created.Json().at("conversation").at("id").get<std::string>();
    }
    Control("add", {{"name", name}, {"partial", partial}});
    return {conversation, name,
            Json{{"conversation_id", conversation}, {"request_id", crypto::Random(16)}, {"content", name},
                 {"provider", "local-test"}, {"model", "long-timeout"}, {"stream", stream}}};
  }

  Json Control(const char *action, Json data) const
  {
    data["action"] = action;
    const auto result = Request("POST", "/fixture", data.dump(), {"Content-Type: application/json"}, control_port_);
    if (result.status != 200)
      throw std::runtime_error("fixture action " + std::string(action) + ": " + result.body);
    return result.Json();
  }

  Response Api(const std::string &method, const std::string &path, const Json &body = nullptr) const
  {
    std::optional<std::string> json;
    auto headers = std::vector<std::string>{"Cookie: " + cookie_, "X-Chat-Request: 1"};
    if (!body.is_null())
    {
      json = body.dump();
      headers.emplace_back("Content-Type: application/json");
    }
    return Request(method, path, json, headers, port_);
  }

  Json Status(const Turn &turn, const char *field) const
  { return Control("status", {{"name", turn.name}}).at(field); }

  void MarkComplete(const Turn &turn) const { Control("complete", {{"name", turn.name}}); }

  bool WaitForStatus(const Turn &turn, const char *field, std::chrono::milliseconds timeout = 2s) const
  { return WaitFor([&] { return !Status(turn, field).is_null(); }, timeout); }

  void ExpectHistory(const Turn &turn, const std::string &expected_state,
                     const std::optional<std::string> &expected_content = std::nullopt) const
  {
    Json view;
    const auto released = WaitFor([&] {
      const auto result = Api("GET", "/api/conversation?id=" + turn.conversation);
      if (result.status != 200)
        throw std::runtime_error("load conversation: " + result.body);
      view = result.Json();
      return view.at("conversation").at("active_message_id").is_null();
    }, 2s, 100ms);
    ASSERT_TRUE(released) << "conversation remained active: " << view;
    const auto &message = view.at("messages").back();
    EXPECT_EQ(message.at("state"), expected_state);
    if (expected_content)
    {
      EXPECT_EQ(message.at("content"), *expected_content);
    }
  }

  void ExpectRelease(const Turn &turn, double closed_at) const
  {
    ASSERT_TRUE(WaitForStatus(turn, "released_at")) << "upstream connection stayed open";
    const auto elapsed = Status(turn, "released_at").get<double>() - closed_at;
    EXPECT_GE(elapsed, 0);
    EXPECT_LE(elapsed, release_limit);
  }

  Json AcceptedDescriptor(std::uint16_t peer_port) const
  { return Control("socket", {{"peer_port", peer_port}}); }

  void ExpectSocketClosed(const Json &descriptor, double closed_at) const
  {
    ASSERT_TRUE(descriptor.is_object()) << "could not identify accepted socket";
    while (Monotonic() - closed_at <= release_limit)
    {
      if (!Control("owns_fd", descriptor).get<bool>())
        return;
      std::this_thread::sleep_for(5ms);
    }
    ADD_FAILURE() << "server still owns the socket after " << release_limit << " seconds";
  }

  void ExpectReply(StreamingHttpConnection &connection) const
  {
    const auto response = connection.ReadFixedResponse();
    ASSERT_EQ(response.status, 200);
    const auto body = response.Json();
    EXPECT_EQ(body.at("reply"), "reply");
  }

  void ResetWhileWaiting(bool half_closed) const;
  void DisconnectAfterEvent(const std::string &name, bool partial, DisconnectMode mode) const;
  void Queued(const std::string &mode) const;

  std::uint16_t port_{};
  std::uint16_t control_port_{};
  std::string cookie_;
};

void Disconnect::ResetWhileWaiting(bool half_closed) const
{
  const auto turn = NewTurn(half_closed ? "half-close-then-rst" : "first-token-rst", !half_closed);
  StreamingHttpConnection peer(port_, 3);
  peer.SendChat(cookie_, turn.body);
  ASSERT_TRUE(WaitForStatus(turn, "started_at")) << "model never received request";
  if (half_closed)
    peer.HalfClose();
  // Let the server process the FIN and the model enter its quiet wait.
  std::this_thread::sleep_for(100ms);
  const auto descriptor = AcceptedDescriptor(peer.LocalPort());
  ASSERT_TRUE(descriptor.is_object());
  const double started = Monotonic();
  peer.Reset();
  ExpectSocketClosed(descriptor, started);
  ExpectRelease(turn, started);
  ExpectHistory(turn, "interrupted");
}

TEST_F(Disconnect, ResetBeforeFirstOutputReleasesUpstream)
{ ResetWhileWaiting(false); }

TEST_F(Disconnect, ResetAfterFinReleasesNonstreamUpstream)
{ ResetWhileWaiting(true); }

TEST_F(Disconnect, FinAfterAPartialPipelinePreservesTheFirstReply)
{
  const auto turn = NewTurn("fin-with-partial-pipeline", false);
  StreamingHttpConnection peer(port_, 3);
  peer.SendChat(cookie_, turn.body);
  ASSERT_TRUE(WaitForStatus(turn, "started_at"));
  peer.Send("POST /api/echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 5\r\n\r\nabc");
  peer.HalfClose();
  EXPECT_FALSE(WaitForStatus(turn, "released_at", 150ms));
  MarkComplete(turn);

  ASSERT_NO_FATAL_FAILURE(ExpectReply(peer));
  const auto response = peer.ReadFixedResponse();
  EXPECT_EQ(response.status, 400) << response.body;
  EXPECT_EQ(response.Header("Connection"), "close");
  EXPECT_EQ(response.Json().at("error"), "请求体不完整。");
  EXPECT_TRUE(peer.ReadAvailable(1).empty());
  ExpectHistory(turn, "completed", "reply");
}

TEST_F(Disconnect, FinStillAllowsReadingTheCompleteReply)
{
  for (const auto &[stream, partial] : {std::pair{false, false}, std::pair{true, false}, std::pair{true, true}})
  {
    SCOPED_TRACE(testing::PrintToString(std::pair{stream, partial}));
    const auto turn = NewTurn("legal-half-close-" + std::to_string(stream) + "-" + std::to_string(partial),
                              stream, partial);
    StreamingHttpConnection peer(port_, 3);
    peer.SendChat(cookie_, turn.body);
    if (!partial)
    {
      peer.HalfClose();
      ASSERT_TRUE(WaitForStatus(turn, "started_at")) << "FIN cancelled the request before the worker started";
      ASSERT_FALSE(WaitForStatus(turn, "released_at", 150ms)) << "FIN cancelled a client that was still reading";
      MarkComplete(turn);
    }
    if (!stream)
    {
      ExpectReply(peer);
      ExpectHistory(turn, "completed", "reply");
      continue;
    }
    SseReader reader(peer);
    std::vector<std::string> events;
    if (partial)
    {
      bool got_partial = false;
      while (const auto frame = reader.Next())
      {
        const auto event = EventName(*frame);
        if (!event.empty())
          events.push_back(event);
        if (event == "delta" && Json::parse(frame->at("data")).at("text") == "partial")
        {
          got_partial = true;
          break;
        }
      }
      ASSERT_TRUE(got_partial) << "partial reply was not received";
      peer.HalfClose();
      ASSERT_FALSE(WaitForStatus(turn, "released_at", 150ms)) << "FIN cancelled an in-progress reply";
      MarkComplete(turn);
    }
    const auto remaining = ReadEvents(reader);
    events.insert(events.end(), remaining.begin(), remaining.end());
    const auto expected = partial ? std::vector<std::string>{"meta", "delta", "delta", "done"} : complete_events;
    EXPECT_EQ(events, expected);
    ExpectHistory(turn, "completed", partial ? "partialreply" : "reply");
  }
}

void Disconnect::DisconnectAfterEvent(const std::string &name, bool partial, DisconnectMode mode) const
{
  const auto turn = NewTurn(name, true, partial);
  double started = 0;
  if (mode == DisconnectMode::Fetch)
  {
    const auto fetch_port = Control("start_fetch",
        {{"name", name}, {"body", turn.body},
         {"marker", partial ? "event: delta\ndata: {\"text\":\"partial\"}\n\n" : "event: meta\n"}});
    ASSERT_TRUE(fetch_port.is_number_unsigned()) << "fetch did not receive the expected frame and report its port";
    ASSERT_TRUE(WaitForStatus(turn, "started_at")) << "model never received request";
    const auto descriptor = AcceptedDescriptor(fetch_port.get<std::uint16_t>());
    ASSERT_TRUE(descriptor.is_object());
    started = Control("abort_fetch", {{"name", name}}).get<double>();
    ExpectSocketClosed(descriptor, started);
    ExpectRelease(turn, started);
    const auto closed = Control("finish_fetch", {{"name", name}});
    EXPECT_EQ(closed.at("status"), 0) << closed.at("stderr");
  }
  else
  {
    StreamingHttpConnection peer(port_, 3);
    peer.SendChat(cookie_, turn.body);
    const auto marker = partial ? "delta" : "meta";
    SseReader reader(peer);
    auto frame = reader.Next();
    while (frame && EventName(*frame) != marker)
      frame = reader.Next();
    ASSERT_TRUE(frame) << "SSE stream never received " << marker;
    if (partial)
    {
      EXPECT_EQ(Json::parse(frame->at("data")).at("text"), "partial");
    }
    ASSERT_TRUE(WaitForStatus(turn, "started_at")) << "model never received request";
    started = Monotonic();
    if (mode == DisconnectMode::Reset)
      peer.Reset();
    else
      peer.Close();
    ExpectRelease(turn, started);
  }
  ExpectHistory(turn, "interrupted", partial ? "partial" : "");
}

TEST_F(Disconnect, DisconnectBeforeFirstOutputReleasesUpstream)
{ DisconnectAfterEvent("first-token-fin", false, DisconnectMode::Fin); }

TEST_F(Disconnect, AbortFetchBeforeFirstOutputReleasesUpstream)
{ DisconnectAfterEvent("first-token-abort", false, DisconnectMode::Fetch); }

TEST_F(Disconnect, ResetAfterPartialReplyPreservesHistory)
{ DisconnectAfterEvent("partial-rst", true, DisconnectMode::Reset); }

TEST_F(Disconnect, DisconnectAfterPartialReplyPreservesHistory)
{ DisconnectAfterEvent("partial-fin", true, DisconnectMode::Fin); }

TEST_F(Disconnect, AbortFetchAfterPartialReplyPreservesHistory)
{ DisconnectAfterEvent("abort-fetch", true, DisconnectMode::Fetch); }

void Disconnect::Queued(const std::string &mode) const
{
  const auto name = "queue-" + mode;
  const auto running = NewTurn(name + "-running", false);
  const auto pending = NewTurn(name);
  StreamingHttpConnection active_peer(port_, 3);
  active_peer.SendChat(cookie_, running.body);
  ASSERT_TRUE(WaitForStatus(running, "started_at")) << "first request did not occupy the only worker";

  StreamingHttpConnection queued_peer(port_, 2);
  queued_peer.SendChat(cookie_, pending.body);
  SseReader queued_reader(queued_peer);
  ASSERT_EQ(queued_reader.Next(), connected);
  ASSERT_TRUE(Status(pending, "started_at").is_null()) << "queued request reached the busy worker";
  const auto rejected = NewTurn(name + "-rejected");
  const auto rejection = Api("POST", "/api/chat", rejected.body);
  ASSERT_EQ(rejection.status, 503) << rejection.body;
  EXPECT_NE(rejection.Json().at("error").get<std::string>().find("队列"), std::string::npos);
  EXPECT_EQ(rejection.Json().at("reason"), "model_queue_full");
  ExpectHistory(rejected, "failed", "");
  EXPECT_TRUE(Status(rejected, "started_at").is_null());

  if (mode == "order")
  {
    MarkComplete(pending);
    MarkComplete(running);
    EXPECT_EQ(ReadEvents(queued_reader), complete_events);
  }
  else
  {
    const auto descriptor = AcceptedDescriptor(queued_peer.LocalPort());
    ASSERT_TRUE(descriptor.is_object());
    const auto started = Monotonic();
    if (mode == "rst")
      queued_peer.Reset();
    else
      queued_peer.Close();
    ExpectSocketClosed(descriptor, started);
    ExpectHistory(pending, "interrupted", "");
    ASSERT_TRUE(Status(pending, "started_at").is_null()) << "cancelled queued job called upstream";

    const auto following = NewTurn(name + "-retry", true, false, pending.conversation);
    StreamingHttpConnection retry_peer(port_, 3);
    retry_peer.SendChat(cookie_, following.body);
    SseReader retry_reader(retry_peer);
    ASSERT_EQ(retry_reader.Next(), connected);
    ASSERT_TRUE(Status(running, "released_at").is_null());
    ASSERT_TRUE(Status(following, "started_at").is_null()) << "original call no longer holds the worker";
    MarkComplete(following);
    MarkComplete(running);
    EXPECT_EQ(ReadEvents(retry_reader), complete_events);
    EXPECT_TRUE(Status(pending, "started_at").is_null());
  }
  ExpectReply(active_peer);
  ExpectHistory(pending, "completed", "reply");
}

TEST_F(Disconnect, DisconnectWhileQueuedFreesQueueSlot)
{ Queued("fin"); }

TEST_F(Disconnect, ResetWhileQueuedFreesQueueSlot)
{ Queued("rst"); }

TEST_F(Disconnect, FullQueueRejectsANewRequestBeforeRunningQueuedWork)
{ Queued("order"); }

TEST_F(Disconnect, AbortFetchWhileQueuedNeverCallsModel)
{
  const auto running = NewTurn("queue-abort-running", false);
  const auto pending = NewTurn("queue-abort");
  StreamingHttpConnection active_peer(port_, 3);
  active_peer.SendChat(cookie_, running.body);
  ASSERT_TRUE(WaitForStatus(running, "started_at"));
  const auto fetch_port = Control("start_fetch", {{"name", pending.name}, {"body", pending.body},
                                                  {"marker", ": connected\n\n"}});
  ASSERT_TRUE(fetch_port.is_number_unsigned());
  ASSERT_TRUE(Status(pending, "started_at").is_null());
  const auto descriptor = AcceptedDescriptor(fetch_port.get<std::uint16_t>());
  ASSERT_TRUE(descriptor.is_object());
  const auto started = Control("abort_fetch", {{"name", pending.name}}).get<double>();
  ExpectSocketClosed(descriptor, started);
  const auto closed = Control("finish_fetch", {{"name", pending.name}});
  EXPECT_EQ(closed.at("status"), 0) << closed.at("stderr");
  ExpectHistory(pending, "interrupted", "");
  MarkComplete(running);
  ExpectReply(active_peer);
  EXPECT_TRUE(Status(pending, "started_at").is_null()) << "cancelled queued fetch called upstream";
}

TEST_F(Disconnect, CancelledRunningRequestLetsQueuedWorkStart)
{
  const auto running = NewTurn("worker-cancel-running");
  const auto pending = NewTurn("worker-cancel-following");
  StreamingHttpConnection active_peer(port_, 3);
  active_peer.SendChat(cookie_, running.body);
  ASSERT_TRUE(WaitForStatus(running, "started_at"));
  StreamingHttpConnection queued_peer(port_, 3);
  queued_peer.SendChat(cookie_, pending.body);
  SseReader reader(queued_peer);
  ASSERT_EQ(reader.Next(), connected);
  ASSERT_TRUE(Status(pending, "started_at").is_null());

  const auto started = Monotonic();
  active_peer.Reset();
  ASSERT_TRUE(WaitForStatus(pending, "started_at")) << "worker never started next upstream call";
  const auto latency = Status(pending, "started_at").get<double>() - started;
  EXPECT_GE(latency, 0);
  EXPECT_LE(latency, release_limit);
  MarkComplete(pending);
  EXPECT_EQ(ReadEvents(reader), complete_events);
  ExpectHistory(running, "interrupted");
}
} // namespace
