#include "chat/chat_test_client.hpp"

#include <gtest/gtest.h>
#include <openssl/hmac.h>

#include <array>
#include <ctime>
#include <future>
#include <regex>

namespace
{
using namespace chat::test;
using namespace std::chrono_literals;

constexpr auto critical_path = "/hook/critical";
constexpr auto warning_path = "/hook/warning";
constexpr auto critical_secret = "chat-notify-critical-secret-82";
constexpr auto warning_secret = "chat-notify-warning-secret-82";
constexpr auto prompt_canary = "CANARY_PRIVATE_USER_PROMPT_82";
constexpr auto reply_canary = "CANARY_PRIVATE_ASSISTANT_REPLY_82";
constexpr auto reasoning_canary = "CANARY_PRIVATE_REASONING_THOUGHT_82";
constexpr auto model_key = "sk-super-secret-model-api-key-never-leak-82";

void Contains(const std::string &text, std::string_view expected)
{ EXPECT_NE(text.find(expected), std::string::npos) << "missing " << expected << " in " << text; }

const Event &Last(const std::vector<Event> &events)
{
  if (events.empty())
    throw std::runtime_error("expected a nonempty SSE response");
  return events.back();
}

class ChatNotification : public testing::Test
{
protected:
  static std::string Prompt(const std::string &scenario)
  { return scenario + ":" + prompt_canary; }

  static std::string UniquePrompt(const std::string &scenario)
  { return Prompt(scenario + "-" + crypto::Random(8)); }

  static Json Body(const std::string &conversation, const std::string &prompt, bool stream,
                   const char *provider = "deepseek", const char *model = "deepseek-flash")
  {
    return {{"conversation_id", conversation}, {"request_id", crypto::Random(16)}, {"provider", provider},
            {"model", model}, {"content", prompt}, {"stream", stream}};
  }

  static void Arm(const std::string &prompt, Json runs)
  { Control("/fixture/gate", {{"prompt", prompt}, {"runs", std::move(runs)}}); }

  static void Release(const std::string &prompt)
  { Control("/fixture/release", {{"prompt", prompt}, {"run", 0}}); }

  static Json GateState(const std::string &prompt, int run = 0)
  { return Control("/fixture/gate-state", {{"prompt", prompt}, {"run", run}}, 200); }

  static void AwaitGate(const std::string &prompt, const std::string &state)
  { Await("upstream gate " + state, [&] { return GateState(prompt).at(state).get<bool>(); }); }

  static Json Requests(const std::string &path = {})
  {
    const auto result = Request("GET", "/fixture/webhooks", std::nullopt, {},
                                 FixturePort("CHAT_TEST_NOTIFY_CONTROL"));
    if (result.status != 200)
      throw std::runtime_error("webhook fixture returned HTTP " + std::to_string(result.status));
    auto entries = result.Json();
    if (!path.empty())
    {
      auto end = std::remove_if(entries.begin(), entries.end(), [&](const auto &entry) {
        return entry.at("path") != path;
      });
      entries.erase(end, entries.end());
    }
    return entries;
  }

  static void AwaitAlerts(const std::string &path, std::size_t count)
  {
    Await("webhook " + path + " to contain " + std::to_string(count) + " requests",
          [&] { return Requests(path).size() >= count; });
  }

  static void Privacy()
  {
    for (const auto &entry : Requests())
    {
      const auto wire = entry.at("payload").dump();
      for (const auto *sensitive : {model_key, prompt_canary, reply_canary, reasoning_canary,
                                    critical_secret, warning_secret})
        EXPECT_EQ(wire.find(sensitive), std::string::npos) << wire;
    }
  }

  static std::string Markdown(const Json &entry)
  {
    const auto &payload = entry.at("payload");
    EXPECT_EQ(payload.at("msg_type"), "interactive");
    const auto &elements = payload.at("card").at("elements");
    EXPECT_TRUE(elements.is_array());
    EXPECT_FALSE(elements.empty());
    std::string markup;
    for (const auto &element : elements)
    {
      if (element.value("tag", "") == "markdown")
        markup += element.at("content").get<std::string>() + "\n";
    }
    return markup;
  }

  static void Location(const std::string &markdown, const std::string &source)
  {
    const std::regex metadata(R"(\x60(backend/[A-Za-z0-9_./-]+:[1-9][0-9]*)\x60\s*\(\x60([A-Za-z_][A-Za-z0-9_:()]*)\x60\))");
    std::smatch position;
    ASSERT_TRUE(std::regex_search(markdown, position, metadata)) << markdown;
    EXPECT_EQ(position[1].str().find(source + ":"), 0u);
  }

  static void SignatureAndTemplate(const Json &entry, const char *secret, const char *color)
  {
    const auto &payload = entry.at("payload");
    EXPECT_EQ(payload.at("card").at("header").at("template"), color);
    const auto timestamp = payload.at("timestamp").get<std::string>();
    ASSERT_FALSE(timestamp.empty());
    EXPECT_EQ(timestamp.find_first_not_of("0123456789"), std::string::npos);
    EXPECT_LE(std::abs(static_cast<long long>(std::time(nullptr)) - std::stoll(timestamp)), 300ll);
    const auto key = timestamp + "\n" + secret;
    std::array<unsigned char, EVP_MAX_MD_SIZE> signature{};
    unsigned int size = 0;
    ASSERT_NE(HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
                   reinterpret_cast<const unsigned char *>(""), 0, signature.data(), &size), nullptr);
    std::array<unsigned char, 4 * ((EVP_MAX_MD_SIZE + 2) / 3) + 1> base64{};
    const auto length = EVP_EncodeBlock(base64.data(), signature.data(), static_cast<int>(size));
    const std::string expected(reinterpret_cast<const char *>(base64.data()), static_cast<std::size_t>(length));
    EXPECT_EQ(payload.at("sign"), expected);
  }

  static Json Control(const std::string &action, const Json &parameters, long status = 204)
  {
    const auto result = Request("POST", action, parameters.dump(), {"Content-Type: application/json"},
                                 FixturePort("CHAT_TEST_NOTIFY_CONTROL"));
    if (result.status != status)
      throw std::runtime_error(action + " returned " + std::to_string(result.status) + ": " + result.body);
    return status == 204 ? Json{} : result.Json();
  }

  static void ExpectSaveFailureAlert(const char *summary)
  {
    AwaitAlerts(critical_path, 1);
    const auto alerts = Requests(critical_path);
    ASSERT_EQ(alerts.size(), 1u);
    SignatureAndTemplate(alerts.front(), critical_secret, "red");
    const auto markdown = Markdown(alerts.front());
    Contains(markdown, "chat / reply_save_failed");
    Contains(markdown, summary);
    Contains(markdown, "db_code=query(3819)");
    Contains(markdown, "route=POST /api/chat");
    Location(markdown, "backend/db/src/MySql.cc");
    EXPECT_TRUE(Requests(warning_path).empty());
    Privacy();
  }

  static void RestrictMessageUpdate(const std::string &conversation, const char *rule)
  {
    Control("/fixture/restrict-message-update", {{"conversation_id", std::stoull(conversation)}, {"rule", rule}});
  }

  static void AwaitRenewal(const std::string &conversation)
  {
    const auto parameters = Json{{"conversation_id", std::stoull(conversation)}};
    const auto read_deadline = [&] {
      return Control("/fixture/lease-deadline", parameters, 200).at("deadline").get<std::uint64_t>();
    };
    auto deadline = read_deadline();
    ASSERT_GT(deadline, 0u);
    Await("queued generation lease to renew", [&] { return read_deadline() > deadline; });
  }

  ChatClient chat = ChatClient::FromEnvironment();

private:
  template <class Condition>
  static void Await(const std::string &description, Condition condition)
  {
    const auto limit = std::chrono::steady_clock::now() + 5s;
    do
    {
      if (condition())
        return;
      std::this_thread::sleep_for(50ms);
    } while (std::chrono::steady_clock::now() < limit);
    throw std::runtime_error("timed out waiting for " + description);
  }
};

TEST_F(ChatNotification, UpstreamFailures)
{
  struct Failure
  {
    const char *scenario;
    const char *provider;
    const char *model;
    const char *event_code;
    const char *error_code;
    long status;
  };
  const std::array failures{
      Failure{"upstream-502", "deepseek", "deepseek-flash", "upstream_model_failed", nullptr, 502},
      Failure{"transport-drop", "deepseek", "deepseek-flash", "upstream_model_failed", nullptr, 502},
      Failure{"stream-idle-timeout", "local-idle", "short-idle-timeout", "upstream_model_timeout",
              "upstream_idle_timeout", 200},
      Failure{"total-timeout", "local-timeout", "short-total-timeout", "upstream_model_timeout", nullptr, 504},
      Failure{"connect-timeout", "local-connect", "connect-timeout-model", "upstream_model_timeout",
              "upstream_connect_timeout", 200},
      Failure{"stream-protocol-error", "deepseek", "deepseek-flash", "upstream_model_failed", nullptr, 200},
  };
  for (const auto &failure : failures)
  {
    SCOPED_TRACE(failure.scenario);
    Control("/fixture/webhooks/clear", Json::object());
    const auto conversation = chat.Conversation(failure.scenario);
    const auto request = Body(conversation, Prompt(failure.scenario), failure.status == 200,
                              failure.provider, failure.model);
    if (failure.status == 200)
    {
      const auto final = Last(chat.Complete(request));
      EXPECT_EQ(final.first, "error");
      if (failure.error_code != nullptr)
      {
        EXPECT_EQ(final.second.at("code"), failure.error_code);
      }
    }
    else
    {
      chat.Post("/api/chat", request, failure.status);
    }

    AwaitAlerts(warning_path, 1);
    const auto alerts = Requests(warning_path);
    const auto &first = alerts.at(0);
    const auto markdown = Markdown(first);
    Contains(markdown, std::string("ai / ") + failure.event_code);
    if (std::string_view(failure.scenario) == "upstream-502")
    {
      EXPECT_EQ(alerts.size(), 1u);
      SignatureAndTemplate(first, warning_secret, "orange");
      Contains(markdown, "upstream_status=502");
      Contains(markdown, "route=POST /api/chat");
    }
    if (std::string_view(failure.scenario) == "stream-protocol-error")
    {
      Location(markdown, "backend/ai/src/protocols/ChatCompletionsClient.cc");
    }
    else
    {
      Contains(markdown, std::string("model=") + failure.provider + "/" + failure.model);
      Location(markdown, "backend/ai/src/ModelClient.cc");
    }
    EXPECT_TRUE(Requests(critical_path).empty());
    Privacy();
  }
}

TEST_F(ChatNotification, ModelQueueFull)
{
  const auto running = chat.Conversation("queue-running");
  const auto queued = chat.Conversation("queue-pending");
  const auto rejected = chat.Conversation("queue-rejected");
  const auto first = UniquePrompt("gate-running");
  const auto second = UniquePrompt("gate-pending");
  Arm(first, Json::array({Json::object()}));
  Arm(second, Json::array({Json::object()}));

  auto worker = std::async(std::launch::async, [&] { return chat.Submit("/api/chat", Body(running, first, false)); });
  AwaitGate(first, "started");
  auto stream = chat.Stream(Body(queued, second, true), 15);
  EXPECT_EQ(stream.NextFrame(), (SseFrame{{"comment", "connected"}}));
  EXPECT_EQ(GateState(second).at("started"), false);

  const auto error = chat.Post("/api/chat", Body(rejected, Prompt("queue-rejected"), false), 503);
  Contains(error.at("error").get<std::string>(), "队列");
  Release(second);
  Release(first);
  EXPECT_EQ(EventNames(stream.Collect()), (std::vector<std::string>{"meta", "delta", "done"}));
  EXPECT_EQ(worker.get().status, 200);

  AwaitAlerts(warning_path, 1);
  const auto alerts = Requests(warning_path);
  ASSERT_EQ(alerts.size(), 1u);
  SignatureAndTemplate(alerts.at(0), warning_secret, "orange");
  const auto markdown = Markdown(alerts.at(0));
  Contains(markdown, "http / worker_queue_full");
  Contains(markdown, "route=POST /api/chat");
  Contains(markdown, "http_status=503");
  Location(markdown, "backend/generation/src/Admission.hpp");
  EXPECT_TRUE(Requests(critical_path).empty());
  Privacy();
}

TEST_F(ChatNotification, GenerationLeaseLost)
{
  const auto conversation = chat.Conversation("lease-lost");
  const auto prompt = UniquePrompt("lease-lost");
  Arm(prompt, Json::array({Json::object(), {{"immediate", true}}}));

  auto stale = chat.Stream(Body(conversation, prompt, true), 15);
  const auto [event, meta] = stale.Read();
  ASSERT_EQ(event, "meta");
  AwaitGate(prompt, "started");
  Control("/fixture/expire-lease", {{"conversation_id", std::stoull(conversation)}});

  auto replacement = Body(conversation, prompt, false);
  replacement.erase("content");
  replacement["regenerate_message_id"] = meta.at("user_message_id");
  EXPECT_EQ(chat.Post("/api/chat", replacement).at("reply"), reply_canary);
  AwaitGate(prompt, "finished");
  const auto final = Last(stale.Collect());
  EXPECT_EQ(final.first, "error");
  EXPECT_EQ(final.second.at("code"), "history_unavailable");

  AwaitAlerts(critical_path, 1);
  std::this_thread::sleep_for(200ms);
  const auto alerts = Requests(critical_path);
  ASSERT_EQ(alerts.size(), 1u);
  SignatureAndTemplate(alerts.at(0), critical_secret, "red");
  const auto markdown = Markdown(alerts.at(0));
  Contains(markdown, "chat / generation_lease_lost");
  Contains(markdown, "model=deepseek/deepseek-flash");
  Contains(markdown, "route=POST /api/chat");
  Location(markdown, "backend/generation/src/Execution.cc");
  EXPECT_TRUE(Requests(warning_path).empty());
  Privacy();
}

TEST_F(ChatNotification, QueuedLeaseLostBeforeFirstProgress)
{
  const auto running = chat.Conversation("hold-model-worker");
  const auto stale = chat.Conversation("expire-queued-lease");
  const auto witness = chat.Conversation("observe-renewal");
  const auto running_prompt = UniquePrompt("hold-model-worker");
  const auto stale_prompt = UniquePrompt("expire-queued-lease");
  const auto witness_prompt = UniquePrompt("observe-renewal");
  Arm(running_prompt, Json::array({Json::object()}));
  Arm(stale_prompt, Json::array({{{"immediate", true}}}));
  Arm(witness_prompt, Json::array({{{"immediate", true}}}));

  auto worker = std::async(std::launch::async, [&] {
    return chat.Submit("/api/chat", Body(running, running_prompt, false));
  });
  AwaitGate(running_prompt, "started");
  auto expired = chat.Stream(Body(stale, stale_prompt, true), 15);
  ASSERT_EQ(expired.NextFrame(), (SseFrame{{"comment", "connected"}}));
  auto healthy = chat.Stream(Body(witness, witness_prompt, true), 15);
  ASSERT_EQ(healthy.NextFrame(), (SseFrame{{"comment", "connected"}}));
  Control("/fixture/expire-lease", {{"conversation_id", std::stoull(stale)}});

  // Allow a full renewal interval after the first observed renewal, even if
  // the stale lease had just been renewed when the fixture expired it.
  AwaitRenewal(witness);
  AwaitRenewal(witness);
  Release(running_prompt);
  EXPECT_EQ(worker.get().status, 200);

  const auto events = expired.Collect();
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"error"}));
  EXPECT_EQ(Last(events).second.at("code"), "history_unavailable");
  EXPECT_FALSE(GateState(stale_prompt).at("started").get<bool>());
  EXPECT_EQ(EventNames(healthy.Collect()), (std::vector<std::string>{"meta", "delta", "done"}));

  AwaitAlerts(critical_path, 1);
  const auto alerts = Requests(critical_path);
  ASSERT_EQ(alerts.size(), 1u);
  const auto markdown = Markdown(alerts.front());
  Contains(markdown, "chat / generation_lease_lost");
  Contains(markdown, "model=deepseek/deepseek-flash");
  EXPECT_TRUE(Requests(warning_path).empty());
  Privacy();
}

TEST_F(ChatNotification, QueuedQuotaRejectionSaveFailed)
{
  const auto running = chat.Conversation("quota-blocker");
  const auto queued = chat.Conversation("quota-save-rejected");
  const auto blocker = UniquePrompt("quota-blocker");
  const auto waiting = UniquePrompt("quota-save-rejected");
  Arm(blocker, Json::array({{{"total_tokens", 1}}}));
  Arm(waiting, Json::array({{{"immediate", true}}}));
  RestrictMessageUpdate(queued, "failed");

  auto active = std::async(std::launch::async, [&] {
    return chat.Submit("/api/chat", Body(running, blocker, false));
  });
  AwaitGate(blocker, "started");
  auto stream = chat.Stream(Body(queued, waiting, true), 15);
  EXPECT_EQ(stream.NextFrame(), (SseFrame{{"comment", "connected"}}));
  EXPECT_FALSE(chat.History(queued).at("conversation").at("active_message_id").is_null());
  EXPECT_EQ(GateState(waiting).at("started"), false);

  Release(blocker);
  EXPECT_EQ(active.get().status, 200);
  const auto events = stream.Collect();
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"meta", "error"}));
  EXPECT_EQ(Last(events).second.at("code"), "history_unavailable");
  EXPECT_EQ(chat.Get("/api/token-usage").at("site").at("confirmed_tokens"), 1);
  EXPECT_EQ(GateState(waiting).at("started"), false);
  ExpectSaveFailureAlert("Failed to save quota-rejected chat turn");
}

TEST_F(ChatNotification, InitialProgressSaveFailed)
{
  const auto conversation = chat.Conversation("initial-progress-save");
  const auto prompt = UniquePrompt("initial-progress-save");
  Arm(prompt, Json::array({{{"immediate", true}}}));
  RestrictMessageUpdate(conversation, "initial-progress");

  const auto events = chat.Complete(Body(conversation, prompt, true));
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"error"}));
  EXPECT_EQ(Last(events).second.at("code"), "history_unavailable");
  EXPECT_EQ(GateState(prompt).at("started"), false);
  ExpectSaveFailureAlert("Failed to save initial chat progress");
}

TEST_F(ChatNotification, MidstreamProgressSaveFailed)
{
  const auto conversation = chat.Conversation("midstream-progress-save");
  const auto prompt = UniquePrompt("midstream-progress-save");
  Arm(prompt, Json::array({{{"partial", true}}}));
  RestrictMessageUpdate(conversation, "midstream-progress");

  const auto events = chat.Complete(Body(conversation, prompt, true));
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"meta", "error"}));
  EXPECT_EQ(Last(events).second.at("code"), "generation_failed");
  EXPECT_EQ(Last(events).second.at("error"), "保存回复失败，请刷新历史确认。");
  AwaitGate(prompt, "finished");
  const auto history = chat.History(conversation);
  EXPECT_TRUE(history.at("conversation").at("active_message_id").is_null());
  const auto &reply = history.at("messages").back();
  EXPECT_EQ(reply.at("state"), "interrupted");
  EXPECT_EQ(reply.at("content"), reply_canary);
  ExpectSaveFailureAlert("Failed to save mid-stream chat reply progress");
}

TEST_F(ChatNotification, ProgressAndCompletionSaveFailed)
{
  const auto conversation = chat.Conversation("progress-and-completion-save");
  const auto prompt = UniquePrompt("progress-and-completion-save");
  Arm(prompt, Json::array({{{"partial", true}}}));
  RestrictMessageUpdate(conversation, "progress-and-completion");

  const auto events = chat.Complete(Body(conversation, prompt, true));
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"meta", "error"}));
  EXPECT_EQ(Last(events).second.at("code"), "history_unavailable");
  AwaitGate(prompt, "finished");
  const auto history = chat.History(conversation);
  const auto &reply = history.at("messages").back();
  EXPECT_EQ(history.at("conversation").at("active_message_id"), reply.at("id"));
  EXPECT_EQ(reply.at("state"), "generating");
  EXPECT_EQ(reply.at("content"), "");
  ExpectSaveFailureAlert("Failed to save chat reply progress and completion");
}

TEST_F(ChatNotification, QueuedCancellationSaveFailed)
{
  const auto running = chat.Conversation("cancel-save-blocker");
  const auto queued = chat.Conversation("cancel-save-queued");
  const auto blocker = UniquePrompt("cancel-save-blocker");
  const auto waiting = UniquePrompt("cancel-save-queued");
  Arm(blocker, Json::array({Json::object()}));
  Arm(waiting, Json::array({{{"immediate", true}}}));
  RestrictMessageUpdate(queued, "interrupted");

  auto active = std::async(std::launch::async, [&] {
    return chat.Submit("/api/chat", Body(running, blocker, false));
  });
  AwaitGate(blocker, "started");
  auto stream = chat.Stream(Body(queued, waiting, true), 15);
  EXPECT_EQ(stream.NextFrame(), (SseFrame{{"comment", "connected"}}));
  const auto message_id = chat.History(queued).at("conversation").at("active_message_id");
  EXPECT_TRUE(message_id.is_string());
  stream.Reset();

  ExpectSaveFailureAlert("Failed to save interrupted chat turn");
  EXPECT_EQ(GateState(blocker).at("finished"), false);
  EXPECT_EQ(GateState(waiting).at("started"), false);
  EXPECT_EQ(chat.History(queued).at("conversation").at("active_message_id"), message_id);
  Release(blocker);
  EXPECT_EQ(active.get().status, 200);
}

TEST_F(ChatNotification, QueuedContinuationRestoreFailed)
{
  const auto conversation = chat.Conversation("quota-continuation-restore");
  const auto prompt = Prompt("reasoning-prefix-rejected");
  const auto initial = chat.Complete(Body(conversation, prompt, true));
  ASSERT_EQ(Last(initial).first, "error");
  const auto partial = chat.Latest(conversation);
  ASSERT_EQ(partial.at("state"), "failed");
  ASSERT_FALSE(partial.at("continue_from").get<std::string>().empty());
  Arm(prompt, Json::array({{{"immediate", true}}}));

  const auto running = chat.Conversation("quota-continuation-blocker");
  const auto blocker = UniquePrompt("quota-continuation-blocker");
  Arm(blocker, Json::array({{{"total_tokens", 1}}}));
  auto active = std::async(std::launch::async, [&] {
    return chat.Submit("/api/chat", Body(running, blocker, false));
  });
  AwaitGate(blocker, "started");
  auto stream = chat.Stream({{"conversation_id", conversation}, {"request_id", crypto::Random(16)},
                             {"continue_message_id", partial.at("id")}, {"continue_from", partial.at("continue_from")},
                             {"stream", true}}, 15);
  EXPECT_EQ(stream.NextFrame(), (SseFrame{{"comment", "connected"}}));
  EXPECT_EQ(chat.History(conversation).at("conversation").at("active_message_id"), partial.at("id"));
  RestrictMessageUpdate(conversation, "failed");

  Release(blocker);
  EXPECT_EQ(active.get().status, 200);
  const auto events = stream.Collect();
  ASSERT_EQ(EventNames(events), (std::vector<std::string>{"meta", "error"}));
  EXPECT_EQ(Last(events).second.at("code"), "history_unavailable");
  EXPECT_EQ(chat.Get("/api/token-usage").at("site").at("confirmed_tokens"), 1);
  EXPECT_EQ(GateState(prompt).at("started"), false);
  ExpectSaveFailureAlert("Failed to restore continuation turn state");
}

TEST_F(ChatNotification, ReplySaveFailed)
{
  const auto stream_conversation = chat.Conversation("save-fail-stream");
  const auto json_conversation = chat.Conversation("save-fail-json");
  const auto stream_prompt = UniquePrompt("save-fail-stream");
  const auto json_prompt = UniquePrompt("save-fail-json");
  Arm(stream_prompt, Json::array({Json::object()}));
  Arm(json_prompt, Json::array({Json::object()}));

  auto json = std::async(std::launch::async, [&] {
    return chat.Submit("/api/chat", Body(json_conversation, json_prompt, false));
  });
  auto stream = chat.Stream(Body(stream_conversation, stream_prompt, true), 15);
  EXPECT_EQ(stream.Read().first, "meta");
  AwaitGate(stream_prompt, "started");
  AwaitGate(json_prompt, "started");

  Control("/fixture/stop-mysql", Json::object());
  Release(stream_prompt);
  Release(json_prompt);
  EXPECT_EQ(Last(stream.Collect()).first, "error");
  const auto status = json.get().status;
  EXPECT_TRUE(status == 500 || status == 503 || status == 504) << status;

  AwaitAlerts(critical_path, 2);
  std::this_thread::sleep_for(300ms);
  const auto alerts = Requests(critical_path);
  ASSERT_EQ(alerts.size(), 2u);
  for (const auto &alert : alerts)
  {
    SignatureAndTemplate(alert, critical_secret, "red");
    const auto markdown = Markdown(alert);
    Contains(markdown, "chat / reply_save_failed");
    Contains(markdown, "model=deepseek/deepseek-flash");
    Contains(markdown, "route=POST /api/chat");
    Contains(markdown, "db_code=");
    Location(markdown, "backend/db/src/MySql.cc");
  }
  EXPECT_TRUE(Requests(warning_path).empty());
  Privacy();
}

TEST_F(ChatNotification, FilteredCases)
{
  const auto manual = chat.Conversation("manual-stop");
  const auto stopped_prompt = UniquePrompt("manual-stop");
  const auto stopped = Body(manual, stopped_prompt, true);
  Arm(stopped_prompt, Json::array({{{"partial", true}}}));
  {
    auto stream = chat.Stream(stopped);
    AwaitGate(stopped_prompt, "started");
    chat.Post("/api/chat/stop", {{"conversation_id", manual}, {"request_id", stopped.at("request_id")}});
    AwaitGate(stopped_prompt, "finished");
    stream.Collect();
  }

  const auto dropped = chat.Conversation("client-disconnect");
  const auto dropped_prompt = UniquePrompt("client-disc");
  Arm(dropped_prompt, Json::array({{{"partial", true}}}));
  {
    auto stream = chat.Stream(Body(dropped, dropped_prompt, true));
    EXPECT_EQ(stream.Read().first, "meta");
    AwaitGate(dropped_prompt, "started");
    stream.Reset();
  }
  AwaitGate(dropped_prompt, "finished");

  const auto long_context = chat.Conversation("ctx-exceeded");
  const auto rejected = chat.Post("/api/chat", Body(long_context, Prompt("context-too-long"), false), 502);
  EXPECT_EQ(rejected.at("code"), "context_length_exceeded");

  const auto reasoning = chat.Conversation("reasoning-prefix");
  const auto original = chat.Complete(Body(reasoning, Prompt("reasoning-prefix-rejected"), true));
  EXPECT_EQ(Last(original).first, "error");
  const auto partial = chat.Latest(reasoning);
  ASSERT_FALSE(partial.at("continue_from").get<std::string>().empty());
  const auto continued = chat.Complete({{"conversation_id", reasoning}, {"request_id", crypto::Random(16)},
                                        {"continue_message_id", partial.at("id")},
                                        {"continue_from", partial.at("continue_from")}, {"stream", true}});
  EXPECT_EQ(Last(continued).first, "error");
  EXPECT_EQ(Last(continued).second.at("code"), "reasoning_prefix_unsupported");

  std::this_thread::sleep_for(500ms);
  EXPECT_TRUE(Requests().empty());
}
} // namespace
