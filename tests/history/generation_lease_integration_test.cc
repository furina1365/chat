#include "chat/chat_test_client.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <time.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace
{
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr auto lease = 3s;
constexpr double beyond_lease = 4.6;

struct Reply
{
  Json body;
  std::string cookie;
};

Reply Request(unsigned port, const std::string &path, unsigned expected, const Json &data = nullptr,
              const std::string &cookie = {})
{
  std::vector<std::string> headers;
  if (!cookie.empty())
    headers.push_back("Cookie: " + cookie);
  std::optional<std::string> payload;
  if (!data.is_null())
  {
    headers.emplace_back("X-Chat-Request: 1");
    headers.emplace_back("Content-Type: application/json");
    payload = data.dump();
  }
  const auto url = "http://127.0.0.1:" + std::to_string(port) + path;
  const auto response = chat::test::RequestUrl(payload ? "POST" : "GET", url, payload, headers, 15000);
  if (response.status != expected)
    throw std::runtime_error(path + " returned HTTP " + std::to_string(response.status) + ": " + response.body);
  const auto stored = response.Header("Set-Cookie");
  return {response.Json(), stored.substr(0, stored.find(';'))};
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
  Stream(unsigned port, const std::string &cookie, const Json &payload)
      : wire_(static_cast<std::uint16_t>(port), 15), started_(Clock::now()), reader_(Send(cookie, payload)) {}

  std::optional<Event> Next()
  {
    while (const auto frame = reader_.Next())
    {
      const auto event = frame->find("event");
      if (event != frame->end())
        return Event{event->second, Json::parse(frame->at("data")), Clock::now() - started_};
    }
    return std::nullopt;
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
  chat::test::StreamingHttpConnection &Send(const std::string &cookie, const Json &payload)
  {
    wire_.SendChat(cookie, payload);
    return wire_;
  }

  chat::test::StreamingHttpConnection wire_;
  Clock::time_point started_;
  chat::test::SseReader reader_;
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
    control_port_ = chat::test::FixturePort("CHAT_LEASE_CONTROL_PORT");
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

TEST_F(GenerationLease, SigtermCancelsConcurrentCallsAndKeepsCommittedReplies)
{
  const auto original = Start({{"server_options", {{"worker_threads", 2}}}});
  const auto first_id = original.Conversation("first in-flight generation");
  const auto second_id = original.Conversation("second in-flight generation");
  const auto gate = [&](const char *text) {
    return Model(Json::array({{{"mode", "gate"}, {"partial", Json::array({text})}}}));
  };
  const auto first_model = gate("first partial");
  const auto second_model = gate("second partial");
  Stream first(original.port, original.cookie, Payload(first_id, true, {{"content", first_model}}));
  Stream second(original.port, original.cookie, Payload(second_id, true, {{"content", second_model}}));
  const auto first_reply = first.ReadEvent("meta").data.at("assistant_message_id");
  const auto second_reply = second.ReadEvent("meta").data.at("assistant_message_id");
  EXPECT_EQ(first.ReadEvent("delta").data.at("text"), "first partial");
  EXPECT_EQ(second.ReadEvent("delta").data.at("text"), "second partial");

  WaitFor(3s, "both partial replies to be committed", [&] {
    return FindMessage(original.View(first_id).at("messages"), first_reply).at("content") == "first partial" &&
           FindMessage(original.View(second_id).at("messages"), second_reply).at("content") == "second partial";
  });
  const auto stopping = Clock::now();
  const auto stopped = Control({{"action", "stop"}, {"server", original.server}});
  servers_.erase(std::find(servers_.begin(), servers_.end(), original.server));
  EXPECT_EQ(stopped.at("exit_code"), 0);
  EXPECT_LT(Clock::now() - stopping, 4s);
  WaitFor(2s, "both model calls to be cancelled", [&] {
    return ModelStatus(first_model).at("released").get<bool>() && ModelStatus(second_model).at("released").get<bool>();
  });

  const auto restarted = Start({{"namespace", original.name_space}}, original.cookie);
  WaitFor(lease + 2s, "both generations to clear after restart", [&] {
    return restarted.View(first_id).at("conversation").at("active_message_id").is_null() &&
           restarted.View(second_id).at("conversation").at("active_message_id").is_null();
  });
  const auto saved_first = FindMessage(restarted.View(first_id).at("messages"), first_reply);
  const auto saved_second = FindMessage(restarted.View(second_id).at("messages"), second_reply);
  EXPECT_EQ(saved_first.at("state"), "interrupted");
  EXPECT_EQ(saved_first.at("content"), "first partial");
  EXPECT_EQ(saved_second.at("state"), "interrupted");
  EXPECT_EQ(saved_second.at("content"), "second partial");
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
