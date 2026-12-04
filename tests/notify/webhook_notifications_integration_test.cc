#include "webhook_test.hpp"

#include "common/Crypto.hpp"

#include <future>

namespace
{
using namespace chat::test;
using namespace chat::test::webhook;
using namespace std::chrono_literals;

class WebhookNotificationsTest : public WebhookTest
{
protected:
  void TriggerBusy() const
  {
    constexpr auto callers = 12;
    const auto run = crypto::Random(6);
    std::vector<std::future<Response>> pending;
    for (int index = 0; index < callers; ++index)
    {
      auto body = json{{"username", "busyuser_" + run + "_" + std::to_string(index)},
                       {"password", "NeverLeakThisPassword123!"}};
      pending.push_back(std::async(std::launch::async, [this, body] {
        return RequestUrl("POST", ServerUrl() + "/api/auth/register", body.dump(),
                          {"Content-Type: application/json", "X-Chat-Request: 1"}, 15000);
      }));
    }

    std::vector<long> statuses;
    std::vector<std::string> transport_errors;
    std::size_t hits = 0;
    for (auto &call : pending)
    {
      try
      {
        const auto response = call.get();
        statuses.push_back(response.status);
        if (response.status == 503 && response.body.find("\"busy\"") != std::string::npos)
          ++hits;
      }
      catch (const std::runtime_error &error)
      {
        transport_errors.emplace_back(error.what());
      }
    }
    EXPECT_GT(hits, 0u) << testing::PrintToString(statuses) << testing::PrintToString(transport_errors);
  }
};

TEST_F(WebhookNotificationsTest, VersionAndBackendFlags)
{
  const auto backend = Control({{"action", "backend"}});
  ASSERT_EQ(backend.at("exit_code"), 0);
  EXPECT_EQ(backend.at("stdout"), Required("CHAT_TEST_NOTIFY_BACKEND"));
  Version();
}

TEST_F(WebhookNotificationsTest, RejectsInvalidNotificationConfiguration)
{
  const auto sample = [](const char *channel, const char *field, const char *value) {
    return json{{"channels", {{channel, {{field, value}}}}}};
  };
  const std::pair<json, const char *> cases[] = {
      {{{"unknown_field", 1}}, "notifications.unknown_field"},
      {sample("info", "webhook_url", ""), "notifications.channels.info"},
      {sample("critical", "type", "slack"), "type must be feishu"},
      {sample("critical", "webhook_url", "ftp://127.0.0.1/hook"), "http and https"},
      {sample("warning", "webhook_url", "not-a-url"), "valid HTTP(S) URL"},
      {sample("summary", "webhook_url", "https://user:pass@127.0.0.1/hook"), "credentials"},
      {sample("critical", "webhook_url", "https://127.0.0.1/hook#frag"), "fragment"},
      {{{"timeout_ms", 100}}, "notifications.timeout_ms"},
      {{{"queue_size", 4}}, "notifications.queue_size"},
      {{{"summary_interval_seconds", 0}}, "notifications.summary_interval_seconds"},
      {{{"summary_send_when_empty", "true"}}, "notifications.summary_send_when_empty"},
  };
  for (const auto &[config, error] : cases)
  {
    SCOPED_TRACE(config.dump());
    const auto result = Control({{"action", "exit"}, {"notifications", config}});
    EXPECT_EQ(result.at("exit_code"), 1);
    Contains(result.at("stderr").get<std::string>(), error);
  }
}

TEST_F(WebhookNotificationsTest, DisabledByDefaultAndWithEmptyChannels)
{
  const json empty_channels{
      {"instance", ""}, {"summary_interval_seconds", 1}, {"summary_send_when_empty", true},
      {"channels", {{"critical", Channel("", "unused-secret")}, {"warning", Channel()}, {"summary", Channel()}}}};
  for (const auto &config : {json(nullptr), empty_channels})
  {
    SCOPED_TRACE(config.dump());
    Start(config);
    EXPECT_EQ(Read("/api/test/error").status, 404);
    std::this_thread::sleep_for(300ms);
    Stop();
    EXPECT_TRUE(Requests().empty());
  }
}

TEST_F(WebhookNotificationsTest, StartupFailureIsSignedAndDeliveryFailureLogsAreRedacted)
{
  constexpr auto secret = "super-secret-feishu-signing-key";
  constexpr auto path = "/hook/startup-critical";
  json config{
      {"instance", "test-instance-startup"}, {"timeout_ms", 3000},
      {"channels", {{"critical", Channel(path, secret)}, {"warning", Channel("/hook/unused-warning")},
                    {"summary", Channel()}}}};
  const auto startup = [&](const json &notifications) {
    return Control({{"action", "exit"}, {"notifications", notifications}, {"database_unavailable", true}});
  };
  auto result = startup(config);
  EXPECT_EQ(result.at("exit_code"), 1) << result.at("stderr");
  const auto reports = Requests(path);
  ASSERT_EQ(reports.size(), 1u);
  EXPECT_TRUE(Requests("/hook/unused-warning").empty());

  const auto &payload = reports.front().at("payload");
  ExpectSignature(payload, secret);
  EXPECT_EQ(Header(payload).at("template"), "red");
  Contains(Title(payload), "[CRITICAL]");
  Contains(Title(payload), "startup_failed");
  const auto markdown = CardMarkdown(payload);
  Contains(markdown, Version());
  Contains(markdown, "test-instance-startup");
  Contains(markdown, "core / startup_failed");
  const auto file = SourceFile(markdown);
  EXPECT_TRUE(file.rfind("backend/db/src/MySql.cc:", 0) == 0 || file.rfind("backend/db/src/Redis.cc:", 0) == 0)
      << file;
  Contains(markdown, "db_code=");
  const auto raw_card = payload.dump();
  const auto database_password = Required("CHAT_TEST_NOTIFY_MYSQL_PASSWORD");
  if (!database_password.empty())
  {
    EXPECT_TRUE(raw_card.find(database_password) == raw_card.npos) << "database password leaked into the webhook";
  }
  EXPECT_TRUE(raw_card.find(secret) == raw_card.npos) << "signing secret leaked into the webhook";
  EXPECT_TRUE(raw_card.find(Channel(path).at("webhook_url").get<std::string>()) == raw_card.npos)
      << "webhook URL leaked into the webhook";

  Control({{"action", "clear"}});
  constexpr auto failed_path = "/hook/secret-token-path-do-not-log";
  FeishuReply(failed_path, {{"status", 200}, {"body", {{"code", 19021}, {"msg", "sign match fail"}}}});
  config["channels"]["critical"] = Channel(failed_path, secret);
  result = startup(config);
  EXPECT_EQ(result.at("exit_code"), 1);
  EXPECT_EQ(Requests(failed_path).size(), 1u);
  const auto stderr_output = result.at("stderr").get<std::string>();
  EXPECT_TRUE(stderr_output.find(failed_path) == stderr_output.npos) << "webhook path leaked into stderr";
  EXPECT_TRUE(stderr_output.find(secret) == stderr_output.npos) << "signing secret leaked into stderr";
  EXPECT_TRUE(stderr_output.find("19021") != stderr_output.npos ||
              stderr_output.find("delivery failed") != stderr_output.npos) << "missing sanitized delivery error";
}

TEST_F(WebhookNotificationsTest, RoutesLiveEventsAndReportsCooldownAndSummary)
{
  constexpr auto critical = "/hook/critical";
  constexpr auto warning = "/hook/warning";
  constexpr auto summary = "/hook/summary";
  constexpr auto critical_secret = "secret-critical-channel";
  constexpr auto warning_secret = "secret-warning-channel";
  constexpr auto summary_secret = "secret-summary-channel";
  const auto version = Version();
  Start({{"instance", "test-instance-live"}, {"timeout_ms", 3000}, {"queue_size", 64},
         {"critical_cooldown_seconds", 1}, {"warning_cooldown_seconds", 60},
         {"summary_interval_seconds", 2}, {"summary_send_when_empty", false},
         {"channels", {{"critical", Channel(critical, critical_secret)},
                       {"warning", Channel(warning, warning_secret)},
                       {"summary", Channel(summary, summary_secret)}}}},
        {{"enable_test_routes", true}, {"business_threads", 1}, {"business_queue_size", 1}});

  constexpr auto error = "/api/test/error?token=SECRET_QUERY_TOKEN";
  const auto initial = Read(error);
  ASSERT_EQ(initial.status, 500);
  Contains(initial.body, "\"internal\"");
  ASSERT_TRUE(Wait([&] { return !Requests(critical).empty(); }, 5s));
  for (int count = 0; count < 3; ++count)
    EXPECT_EQ(Read(error).status, 500);
  std::this_thread::sleep_for(250ms);
  EXPECT_EQ(Requests(critical).size(), 1u);

  std::this_thread::sleep_for(1s);
  EXPECT_EQ(Read(error).status, 500);
  ASSERT_TRUE(Wait([&] { return Requests(critical).size() >= 2; }, 5s));
  const auto critical_reports = Requests(critical);
  ASSERT_EQ(critical_reports.size(), 2u);
  for (const auto &report : critical_reports)
  {
    const auto &payload = report.at("payload");
    ExpectSignature(payload, critical_secret);
    EXPECT_EQ(Header(payload).at("template"), "red");
    const auto serialized = payload.dump();
    EXPECT_TRUE(serialized.find("SECRET_QUERY_TOKEN") == serialized.npos) << "query string leaked into webhook";
    EXPECT_TRUE(serialized.find(critical_secret) == serialized.npos) << "signing secret leaked into webhook";
  }

  const auto critical_markdown = CardMarkdown(critical_reports.front().at("payload"));
  for (const auto &required : {version, std::string("test-instance-live"), std::string("http / unhandled_internal_error"),
                               std::string("route=GET /api/test/error"), std::string("http_status=500")})
    Contains(critical_markdown, required);
  SourceFile(critical_markdown);
  Contains(CardMarkdown(critical_reports.back().at("payload")), "已折叠 3 次");

  TriggerBusy();
  ASSERT_TRUE(Wait([&] { return !Requests(warning).empty(); }, 5s));
  const auto warning_reports = Requests(warning);
  ASSERT_EQ(warning_reports.size(), 1u);
  const auto &payload = warning_reports.front().at("payload");
  ExpectSignature(payload, warning_secret);
  EXPECT_EQ(Header(payload).at("template"), "orange");
  Contains(Title(payload), "[WARNING]");
  Contains(Title(payload), "worker_queue_full");
  const auto warning_markdown = CardMarkdown(payload);
  for (const auto &required : {version, std::string("http / worker_queue_full"),
                               std::string("route=POST /api/auth/register"), std::string("http_status=503")})
    Contains(warning_markdown, required);
  Contains(SourceFile(warning_markdown), "backend/core/src/Api.cc:");
  EXPECT_TRUE(payload.dump().find("NeverLeakThisPassword123!") == std::string::npos)
      << "account password leaked into the webhook";

  bool includes_critical = false, includes_warning = false;
  ASSERT_TRUE(Wait([&] {
    for (const auto &report : Requests(summary))
    {
      const auto &payload = report.at("payload");
      const auto markdown = CardMarkdown(payload);
      includes_critical |= markdown.find("unhandled_internal_error") != markdown.npos;
      includes_warning |= markdown.find("worker_queue_full") != markdown.npos;
    }
    return includes_critical && includes_warning;
  }, 6s));
  for (const auto &report : Requests(summary))
  {
    const auto &payload = report.at("payload");
    ExpectSignature(payload, summary_secret);
    const auto markdown = CardMarkdown(payload);
    Contains(markdown, version);
    Contains(markdown, "test-instance-live");
  }
}

TEST_F(WebhookNotificationsTest, SharesOneWebhookAcrossCriticalWarningAndSummaryChannels)
{
  constexpr auto secret = "shared-bot-secret";
  constexpr auto path = "/hook/shared";
  const auto channel = Channel(path, secret);
  Start({{"instance", "shared-bot-instance"}, {"timeout_ms", 3000}, {"critical_cooldown_seconds", 60},
         {"warning_cooldown_seconds", 60}, {"summary_interval_seconds", 1}, {"summary_send_when_empty", false},
         {"channels", {{"critical", channel}, {"warning", channel}, {"summary", channel}}}},
        {{"enable_test_routes", true}, {"business_threads", 1}, {"business_queue_size", 1}});

  EXPECT_EQ(Read("/api/test/error").status, 500);
  TriggerBusy();
  ASSERT_TRUE(Wait([&] {
    bool critical = false, warning = false, summary = false;
    for (const auto &report : Requests(path))
    {
      const auto title = Title(report.at("payload"));
      critical |= title.find("[CRITICAL]") != title.npos;
      warning |= title.find("[WARNING]") != title.npos;
      summary |= title.find("[SUMMARY]") != title.npos;
    }
    return critical && warning && summary;
  }, 6s));
  for (const auto &report : Requests(path))
    ExpectSignature(report.at("payload"), secret);
}

TEST_F(WebhookNotificationsTest, DoesNotBlockHttpOrShutdownOnASlowWebhook)
{
  constexpr auto path = "/hook/slow";
  FeishuReply(path, {{"status", 200}, {"body", {{"code", 0}}}, {"delay", 8}});
  Start({{"instance", "slow-hook-instance"}, {"timeout_ms", 10000},
         {"channels", {{"critical", Channel(path)}, {"warning", Channel()}, {"summary", Channel()}}}},
        {{"enable_test_routes", true}});
  const auto start = std::chrono::steady_clock::now();
  EXPECT_EQ(Read("/api/test/error").status, 500);
  EXPECT_LT(std::chrono::steady_clock::now() - start, 2s);

  std::this_thread::sleep_for(300ms);
  EXPECT_LT(Stop(), 2.5);
}
} // namespace
