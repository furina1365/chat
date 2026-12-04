#include "webhook_test.hpp"

#include "common/Crypto.hpp"
#include "support/streaming_http_client.hpp"

#include <future>
#include <sstream>
#include <tuple>

namespace
{
using namespace chat::test;
using namespace chat::test::webhook;
using namespace std::chrono_literals;

constexpr auto kPromptCanary = "SUMMARY_PROMPT_DO_NOT_LEAK_9f1a";
constexpr auto kReplyCanary = "SUMMARY_REPLY_DO_NOT_LEAK_4c7b";
constexpr auto kPasswordCanary = "SummarySecretPass!98765";
constexpr auto kApiKeyCanary = "sk-summary-secret-key-do-not-leak";
constexpr auto kQueryCanary = "SUMMARY_QUERY_SECRET_8821";

struct Summary
{
  struct Metrics
  {
    int critical, warning, sent, suppressed, dropped, delivery_failed;

    auto Counts() const
    {
      return std::tie(critical, warning, sent, suppressed, dropped, delivery_failed);
    }
  };

  struct Entry
  {
    int rank;
    std::string severity, code;
    int count;
    std::string extra;

    auto Fields() const
    {
      return std::tie(severity, code, count, extra);
    }
  };

  std::string color, markdown;
  Metrics metrics;
  std::vector<Entry> top;
  std::optional<std::pair<int, int>> overflow;
};

Summary ParseSummary(const json &payload)
{
  static const std::regex utc(R"(\*\*统计窗口 \(UTC\)\*\*: \d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z ~ \d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z)");
  static const std::regex overview(
      R"(\*\*总览\*\*: Critical (\d+) 次、Warning (\d+) 次（实际推送 (\d+) 条、冷却折叠 (\d+) 次、队列满丢弃 (\d+) 次、Webhook 投递失败 (\d+) 次）)");
  static const std::regex top(
      R"entry(^\s*(\d+)\.\s+\[(CRITICAL|WARNING)\]\s+([a-z0-9_]+)\s+×(\d+)\s+\|\s+`backend/[A-Za-z0-9_./-]+:[1-9][0-9]*`\s*\(`[A-Za-z_][A-Za-z0-9_:()]+`\)(?:\s+\|\s+`([^`]+)`)?\s*$)entry");
  static const std::regex overflow(R"(其余 (\d+) 项合计 (\d+) 次。)");

  Summary result{};
  result.color = Header(payload).at("template").get<std::string>();
  result.markdown = CardMarkdown(payload);
  Contains(Title(payload), "[SUMMARY]");
  EXPECT_TRUE(std::regex_search(result.markdown, utc)) << result.markdown;
  std::smatch match;
  if (!std::regex_search(result.markdown, match, overview))
    throw std::runtime_error("Missing overview in summary:\n" + result.markdown);
  const auto field = [&](int index) { return std::stoi(match[index].str()); };
  result.metrics = {field(1), field(2), field(3), field(4), field(5), field(6)};

  std::istringstream lines(result.markdown);
  std::string line;
  while (std::getline(lines, line))
  {
    if (std::regex_match(line, match, top))
      result.top.push_back({field(1), match[2].str(), match[3].str(), field(4), match[5].str()});
  }
  if (std::regex_search(result.markdown, match, overflow))
    result.overflow.emplace(field(1), field(2));
  return result;
}

void ExpectPrivacy(const std::vector<json> &requests, std::string_view secret)
{
  const std::string_view forbidden[] =
      {kPromptCanary, kReplyCanary, kPasswordCanary, kApiKeyCanary, kQueryCanary, secret};
  for (const auto &request : requests)
  {
    const auto wire = request.at("payload").dump();
    for (const auto value : forbidden)
      EXPECT_TRUE(wire.find(value) == wire.npos) << "summary webhook contains private fixture data";
  }
}

class SummaryChat
{
public:
  explicit SummaryChat(std::uint16_t port) : port_(port), session_(port) {}

  void Register()
  {
    username_ = "sumuser_" + crypto::Random(5);
    const auto result = session_.Post("/api/auth/register", {{"username", username_}, {"password", kPasswordCanary}});
    ASSERT_EQ(result.status, 201) << result.body;
    const auto attrs = result.Header("Set-Cookie");
    ASSERT_FALSE(attrs.empty());
    cookie_ = attrs.substr(0, attrs.find(';'));
    session_.SaveCookie(result);
  }

  std::string Conversation(const char *title) const
  {
    const auto result = session_.Post("/api/conversations", {{"title", title}});
    EXPECT_EQ(result.status, 201) << result.body;
    return result.Json().at("conversation").at("id").get<std::string>();
  }

  void UpstreamFailure(const std::string &conversation, const std::string &model) const
  {
    const auto result = session_.Post("/api/chat", Payload(conversation, model, "fail-502:", false));
    EXPECT_EQ(result.status, 502) << result.body;
  }

  void Me() const
  {
    const auto result = session_.Get("/api/auth/me");
    ASSERT_EQ(result.status, 200) << result.body;
    EXPECT_EQ(result.Json().at("user").at("username"), username_);
  }

  void GenerateJson(const std::string &conversation) const
  {
    const auto result = session_.Post("/api/chat", Payload(conversation, "m01", "hello:", false));
    ASSERT_EQ(result.status, 200) << result.body;
    EXPECT_EQ(result.Json().at("reply"), kReplyCanary);
  }

  void GenerateSse(const std::string &conversation) const
  {
    StreamingHttpConnection connection(port_, 5);
    connection.SendChat(cookie_, Payload(conversation, "m01", "hello-sse:", true));
    SseReader reader(connection);
    std::vector<std::string> names;
    json delta;
    while (const auto frame = reader.Next())
    {
      if (const auto event = frame->find("event"); event != frame->end())
      {
        names.push_back(event->second);
        if (event->second == "delta")
          delta = json::parse(frame->at("data"));
      }
    }
    ASSERT_EQ(names, (std::vector<std::string>{"meta", "delta", "done"}));
    EXPECT_EQ(delta.at("text"), kReplyCanary);
  }

private:
  static json Payload(const std::string &conversation, const std::string &model,
                      const std::string &prompt_prefix, bool stream)
  {
    return {{"conversation_id", conversation}, {"request_id", crypto::Random(16)}, {"provider", "mock"},
            {"model", model}, {"stream", stream}, {"content", prompt_prefix + kPromptCanary}};
  }

  std::uint16_t port_;
  Session session_;
  std::string username_, cookie_;
};

class WebhookSummaryTest : public WebhookTest
{
protected:
  json SummaryOnly(const char *instance, const char *path, const char *secret, int interval, bool when_empty) const
  {
    return {{"instance", instance}, {"timeout_ms", 3000}, {"summary_interval_seconds", interval},
            {"summary_send_when_empty", when_empty},
            {"channels", {{"critical", Channel()}, {"warning", Channel()}, {"summary", Channel(path, secret)}}}};
  }

  void Error(const std::string &suffix = {}) const
  {
    EXPECT_EQ(Read("/api/test/error" + suffix).status, 500);
  }
};

TEST_F(WebhookSummaryTest, VerifyVersionAndBackend)
{
  const auto backend = Control({{"action", "backend"}});
  ASSERT_EQ(backend.at("exit_code"), 0);
  EXPECT_EQ(backend.at("stdout"), Required("CHAT_TEST_NOTIFY_BACKEND"));
  Version();
}

TEST_F(WebhookSummaryTest, SummaryOnlyTopTenAndOverflow)
{
  constexpr auto path = "/hook/summary-only";
  constexpr auto secret = "summary-only-signing-secret";
  const std::vector<std::string> models =
      {"m01", "m02", "m03", "m04", "m05", "m06", "m07", "m08", "m09", "m10", "m11", "m12"};
  auto config = SummaryOnly("summary-only-instance", path, secret, 3, false);
  config.update(json{{"queue_size", 128}, {"critical_cooldown_seconds", 60}, {"warning_cooldown_seconds", 60}});
  Start(config, {{"worker_threads", 4}}, models);
  SummaryChat chat(Port());
  ASSERT_NO_FATAL_FAILURE(chat.Register());
  const auto conversation = chat.Conversation("summary-only");

  for (int count = 0; count < 4; ++count)
    chat.UpstreamFailure(conversation, "m01");
  for (int count = 0; count < 3; ++count)
    chat.UpstreamFailure(conversation, "m02");
  for (int count = 0; count < 2; ++count)
    Error(std::string("?token=") + kQueryCanary);
  for (auto model = models.begin() + 2; model != models.end(); ++model)
    chat.UpstreamFailure(conversation, *model);

  ASSERT_TRUE(Wait([&] { return !Requests(path).empty(); }, 8s));
  const auto all = Requests();
  const auto summaries = Requests(path);
  EXPECT_EQ(all.size(), summaries.size());
  const auto &payload = summaries.front().at("payload");
  ExpectSignature(payload, secret);
  const auto card = ParseSummary(payload);
  EXPECT_EQ(card.color, "red");
  Contains(card.markdown, Version());
  Contains(card.markdown, "summary-only-instance");
  EXPECT_EQ(card.metrics.Counts(), std::make_tuple(2, 17, 0, 0, 0, 0)) << card.markdown;

  ASSERT_EQ(card.top.size(), 10u) << card.markdown;
  EXPECT_EQ(card.top[0].Fields(), std::make_tuple("WARNING", "upstream_model_failed", 4, "mock/m01"));
  EXPECT_EQ(card.top[1].Fields(), std::make_tuple("WARNING", "upstream_model_failed", 3, "mock/m02"));
  EXPECT_EQ(card.top[2].Fields(), std::make_tuple("CRITICAL", "unhandled_internal_error", 2, "GET /api/test/error"));
  for (std::size_t index = 0; index < card.top.size(); ++index)
  {
    EXPECT_EQ(card.top[index].rank, static_cast<int>(index + 1));
    if (index > 2)
    {
      EXPECT_EQ(card.top[index].count, 1);
    }
  }
  EXPECT_TRUE(std::is_sorted(card.top.begin(), card.top.end(), [](const auto &left, const auto &right) {
    return left.count > right.count;
  }));
  EXPECT_EQ(card.overflow, std::make_pair(3, 3));
  ExpectPrivacy(all, secret);
}

TEST_F(WebhookSummaryTest, EmptyWindowToggleAndHeaderColors)
{
  constexpr auto off = "/hook/sum-off";
  constexpr auto off_secret = "summary-empty-off-secret";
  Start(SummaryOnly("summary-empty-off", off, off_secret, 1, false));
  std::this_thread::sleep_for(1700ms);
  EXPECT_TRUE(Requests(off).empty());

  SummaryChat chat(Port());
  ASSERT_NO_FATAL_FAILURE(chat.Register());
  chat.UpstreamFailure(chat.Conversation("warn-only"), "m01");
  ASSERT_TRUE(Wait([&] { return !Requests(off).empty(); }, 5s));
  const auto warned = Requests(off);
  const auto &warning = warned.front().at("payload");
  ExpectSignature(warning, off_secret);
  const auto orange = ParseSummary(warning);
  EXPECT_EQ(orange.color, "orange");
  EXPECT_EQ(std::tie(orange.metrics.critical, orange.metrics.warning, orange.metrics.sent), std::make_tuple(0, 1, 0));
  std::this_thread::sleep_for(1600ms);
  EXPECT_EQ(Requests(off).size(), warned.size());
  Stop();
  Clear();

  constexpr auto on = "/hook/sum-on";
  constexpr auto on_secret = "summary-empty-on-secret";
  Start(SummaryOnly("summary-empty-on", on, on_secret, 1, true));
  ASSERT_TRUE(Wait([&] { return !Requests(on).empty(); }, 5s));
  const auto empty = Requests(on);
  const auto &payload = empty.front().at("payload");
  ExpectSignature(payload, on_secret);
  const auto green = ParseSummary(payload);
  EXPECT_EQ(green.color, "green");
  Contains(green.markdown, Version());
  Contains(green.markdown, "summary-empty-on");
  Contains(green.markdown, "本周期内未发生影响用户体验的服务异常。");
  EXPECT_EQ(green.metrics.Counts(), std::make_tuple(0, 0, 0, 0, 0, 0)) << green.markdown;
  ExpectPrivacy(Requests(), on_secret);
}

TEST_F(WebhookSummaryTest, RecordsSuccessfulSuppressedAndFailedDeliveries)
{
  constexpr auto critical = "/hook/m-crit";
  constexpr auto warning = "/hook/m-warn";
  constexpr auto summary = "/hook/m-sum";
  constexpr auto secret = "self-metrics-summary-secret";
  FeishuReply(critical, {{"status", 200}, {"body", {{"code", 0}, {"msg", "ok"}}}});
  FeishuReply(warning, {{"status", 500}, {"body", {{"error", "simulated 500"}}}});
  FeishuReply(summary, {{"status", 200}, {"body", {{"code", 0}, {"msg", "ok"}}}});
  Start({{"instance", "summary-metrics-instance"}, {"timeout_ms", 3000}, {"queue_size", 64},
         {"critical_cooldown_seconds", 60}, {"warning_cooldown_seconds", 60}, {"summary_interval_seconds", 3},
         {"summary_send_when_empty", false},
         {"channels", {{"critical", Channel(critical)}, {"warning", Channel(warning)},
                       {"summary", Channel(summary, secret)}}}},
        json::object(), {"m01", "m02"});
  SummaryChat chat(Port());
  ASSERT_NO_FATAL_FAILURE(chat.Register());
  const auto conversation = chat.Conversation("self-metrics");
  for (int count = 0; count < 4; ++count)
    Error();
  for (int count = 0; count < 2; ++count)
    chat.UpstreamFailure(conversation, "m01");
  ASSERT_TRUE(Wait([&] { return !Requests(warning).empty(); }, 5s));

  FeishuReply(warning, {{"status", 200}, {"body", {{"code", 19021}, {"msg", "sign match fail"}}}});
  chat.UpstreamFailure(conversation, "m02");
  ASSERT_TRUE(Wait([&] { return !Requests(summary).empty(); }, 8s));
  const auto reports = Requests(summary);
  const auto &payload = reports.front().at("payload");
  ExpectSignature(payload, secret);
  const auto card = ParseSummary(payload);
  EXPECT_EQ(card.metrics.Counts(), std::make_tuple(4, 3, 1, 4, 0, 2)) << card.markdown;
}

TEST_F(WebhookSummaryTest, ReportsDropsWhenDeliveryQueueFills)
{
  constexpr auto critical = "/hook/drop-crit";
  constexpr auto summary = "/hook/drop-sum";
  constexpr auto secret = "drop-summary-secret";
  FeishuReply(critical, {{"status", 200}, {"body", {{"code", 0}, {"msg", "ok"}}}, {"delay", 0.35}});
  FeishuReply(summary, {{"status", 200}, {"body", {{"code", 0}, {"msg", "ok"}}}});
  Start({{"instance", "summary-drop-instance"}, {"timeout_ms", 3000}, {"queue_size", 16},
         {"critical_cooldown_seconds", 0}, {"warning_cooldown_seconds", 0}, {"summary_interval_seconds", 2},
         {"summary_send_when_empty", false},
         {"channels", {{"critical", Channel(critical)}, {"warning", Channel()}, {"summary", Channel(summary, secret)}}}},
        {{"business_threads", 8}});

  for (int batch = 0; batch < 2; ++batch)
  {
    std::vector<std::future<long>> requests;
    for (int index = 0; index < 16; ++index)
      requests.push_back(std::async(std::launch::async, [&] { return Read("/api/test/error").status; }));
    for (auto &request : requests)
      EXPECT_EQ(request.get(), 500);
  }

  std::optional<Summary> dropped;
  ASSERT_TRUE(Wait([&] {
    for (const auto &report : Requests(summary))
    {
      const auto &payload = report.at("payload");
      auto card = ParseSummary(payload);
      if (card.metrics.dropped > 0)
      {
        ExpectSignature(payload, secret);
        dropped = std::move(card);
        return true;
      }
    }
    return false;
  }, 8s));
  EXPECT_GE(dropped->metrics.dropped, 10) << dropped->markdown;
  EXPECT_GE(dropped->metrics.critical, 1) << dropped->markdown;
  ExpectPrivacy(Requests(), secret);
}

TEST_F(WebhookSummaryTest, HungWebhookLeavesHttpResponsiveAndAllowsCleanSigterm)
{
  constexpr auto path = "/hook/hang";
  FeishuReply(path, {{"status", 200}, {"body", {{"code", 0}, {"msg", "ok"}}}, {"delay", 10}});
  const auto channel = Channel(path);
  Start({{"instance", "hung-webhook-instance"}, {"timeout_ms", 5000}, {"queue_size", 64},
         {"critical_cooldown_seconds", 0}, {"warning_cooldown_seconds", 0}, {"summary_interval_seconds", 60},
         {"summary_send_when_empty", false},
         {"channels", {{"critical", channel}, {"warning", channel}, {"summary", channel}}}},
        {{"worker_threads", 4}, {"business_threads", 4}});

  SummaryChat chat(Port());
  ASSERT_NO_FATAL_FAILURE(chat.Register());
  const auto first = chat.Conversation("nonblock-json-1");
  const auto second = chat.Conversation("nonblock-json-2");
  const auto stream = chat.Conversation("nonblock-sse");
  const auto timed = [](const char *name, auto call) {
    const auto start = std::chrono::steady_clock::now();
    call();
    EXPECT_LT(std::chrono::steady_clock::now() - start, 1500ms) << name;
  };
  for (int count = 0; count < 3; ++count)
    timed("test error", [&] { Error(); });
  std::this_thread::sleep_for(250ms);

  std::vector<std::future<void>> requests;
  for (int count = 0; count < 3; ++count)
    requests.push_back(std::async(std::launch::async, [&] { timed("auth/me", [&] { chat.Me(); }); }));
  requests.push_back(std::async(std::launch::async, [&] { timed("first JSON chat", [&] { chat.GenerateJson(first); }); }));
  requests.push_back(std::async(std::launch::async, [&] { timed("second JSON chat", [&] { chat.GenerateJson(second); }); }));
  requests.push_back(std::async(std::launch::async, [&] { timed("SSE chat", [&] { chat.GenerateSse(stream); }); }));
  for (auto &request : requests)
    request.get();

  Error();
  std::this_thread::sleep_for(200ms);
  const auto stopped = Control({{"action", "stop"}});
  EXPECT_EQ(stopped.at("exit_code"), 0);
  EXPECT_LT(stopped.at("elapsed_seconds").get<double>(), 2.0);
}
} // namespace
