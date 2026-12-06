#include "../support/loopback_http.hpp"
#include "notify/Notify.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

namespace
{
using namespace notify;
using chat::test::HttpReply;
using chat::test::LoopbackHttp;
using Json = nlohmann::json;
using namespace std::chrono_literals;

ChannelConfig ConfiguredChannel(const LoopbackHttp &receiver)
{
  ChannelConfig config;
  config.webhook_url = receiver.Url("/hook");
  return config;
}

std::string CardText(const Json &payload)
{
  return payload.at("card").at("elements").at(0).at("content").get<std::string>();
}

TEST(NotifyDeliveryTest, FormatsAlertAndStripsPrivateRoutingData)
{
  LoopbackHttp receiver({R"({"StatusCode":0})"});
  auto config = ConfiguredChannel(receiver);
  config.secret = "test-signing-secret";
  const auto channel = MakeChannel(config, 1500ms, "critical");
  ASSERT_NE(channel, nullptr);
  AlertEnvelope alert;
  alert.instance = "test instance";
  alert.version = "test build";
  alert.normalized_file = "backend/main.cc";
  alert.suppressed = 2;
  alert.event.severity = Severity::Critical;
  alert.event.event_code = "model_timeout";
  alert.event.component = "ai";
  alert.event.location = {"backend/main.cc", 81, "Chat"};
  alert.event.summary = "model timed out\r\nnew line";
  alert.event.http_method = "POST";
  alert.event.http_path = "/api/chat?token=private-token#private-anchor";
  alert.event.http_status = 504;
  alert.event.provider = "local-provider";
  alert.event.model = "local-model";
  alert.event.upstream_status = 503;
  alert.event.db_code = "db-error";
  alert.event.sql_state = "s0001";

  EXPECT_TRUE(channel->SendAlert(alert, std::atomic<bool>{false}));
  const auto request = receiver.Request();
  EXPECT_EQ(request.headers.find("POST /hook HTTP/1.1\r\n"), 0u);
  const auto payload = Json::parse(request.body);
  EXPECT_EQ(payload.at("msg_type"), "interactive");
  EXPECT_EQ(payload.at("card").at("header").at("template"), "red");
  EXPECT_EQ(payload.at("card").at("header").at("title").at("content"), "[CRITICAL] model_timeout");
  EXPECT_EQ(payload.at("sign").get<std::string>().size(), 44u);
  EXPECT_FALSE(payload.at("timestamp").get<std::string>().empty());
  EXPECT_EQ(request.body.find("test-signing-secret"), std::string::npos);
  EXPECT_EQ(request.body.find("private-token"), std::string::npos);
  EXPECT_EQ(request.body.find("private-anchor"), std::string::npos);
  const auto text = CardText(payload);
  EXPECT_NE(text.find("backend/main.cc:81"), std::string::npos);
  EXPECT_NE(text.find("route=POST /api/chat"), std::string::npos);
  EXPECT_NE(text.find("model=local-provider/local-model"), std::string::npos);
  EXPECT_NE(text.find("http_status=504"), std::string::npos);
  EXPECT_NE(text.find("upstream_status=503"), std::string::npos);
  EXPECT_NE(text.find("db_code=db-error"), std::string::npos);
  EXPECT_NE(text.find("sql_state=s0001"), std::string::npos);
  EXPECT_NE(text.find("已折叠 2 次"), std::string::npos);
}

TEST(NotifyDeliveryTest, DistinguishesHttpAndApplicationDeliveryErrors)
{
  const struct {
    HttpReply reply;
    bool delivered;
  } cases[] = {
      {{R"({"code":0})"}, true},
      {{R"({"StatusCode":0})"}, true},
      {{R"({"code":17,"message":"rejected"})"}, false},
      {{R"({"code":0})", 429}, false},
      {{R"({"code":"0"})"}, false},
      {{R"([])"}, false},
      {{"malformed"}, false},
      {{std::string(4096, 'x')}, false},
      {{R"({"code":0})" + std::string(48 * 1024, ' ')}, true},
      {{R"({"message":")" + std::string(20 * 1024, 'x') + R"(","code":0})"}, false},
  };
  for (const auto &sample : cases)
  {
    SCOPED_TRACE(sample.reply.status);
    LoopbackHttp receiver(sample.reply);
    const auto channel = MakeChannel(ConfiguredChannel(receiver), 1500ms, "test");
    ASSERT_NE(channel, nullptr);

    EXPECT_EQ(channel->SendAlert({}, std::atomic<bool>{false}), sample.delivered);
    const auto payload = Json::parse(receiver.Request().body);
    EXPECT_FALSE(payload.contains("sign"));
    EXPECT_EQ(payload.at("card").at("header").at("template"), "orange");
    EXPECT_EQ(payload.at("card").at("header").at("title").at("content"), "[WARNING] service_event");
    EXPECT_NE(CardText(payload).find("Service error occurred"), std::string::npos);
  }
}

TEST(NotifyDeliveryTest, CancelledAndUnencodableAlertsDoNotReachTheWebhook)
{
  LoopbackHttp receiver({R"({"code":0})"});
  const auto channel = MakeChannel(ConfiguredChannel(receiver), 1500ms, "warning");
  ASSERT_NE(channel, nullptr);

  AlertEnvelope cancelled;
  cancelled.event.event_code = "cancelled";
  EXPECT_FALSE(channel->SendAlert(cancelled, std::atomic<bool>{true}));

  AlertEnvelope malformed;
  malformed.event.event_code = "invalid_utf8";
  malformed.event.summary = std::string(1, static_cast<char>(0xff));
  EXPECT_FALSE(channel->SendAlert(malformed, std::atomic<bool>{false}));

  AlertEnvelope valid;
  valid.event.event_code = "ready";
  EXPECT_TRUE(channel->SendAlert(valid, std::atomic<bool>{false}));
  const auto request = Json::parse(receiver.Request().body);
  EXPECT_EQ(request.at("card").at("header").at("title").at("content"), "[WARNING] ready");
}

TEST(NotifyDeliveryTest, ReportsTheTransportFailureWhenThePeerClosesWithoutAResponse)
{
  LoopbackHttp receiver(LoopbackHttp::RawResponse{}, "");
  const auto channel = MakeChannel(ConfiguredChannel(receiver), 1500ms, "warning");
  ASSERT_NE(channel, nullptr);
  EXPECT_FALSE(channel->SendAlert({}, std::atomic<bool>{false}));
  EXPECT_EQ(receiver.Request().headers.find("POST /hook HTTP/1.1\r\n"), 0u);
}

TEST(NotifyDeliveryTest, CancellationDuringDeliveryOverridesASuccessfulReply)
{
  std::atomic<bool> cancel{false};
  LoopbackHttp receiver({R"({"code":0})"}, [&] { cancel.store(true); });
  const auto channel = MakeChannel(ConfiguredChannel(receiver), 1500ms, "warning");
  ASSERT_NE(channel, nullptr);
  EXPECT_FALSE(channel->SendAlert({}, cancel));
  EXPECT_TRUE(cancel.load());
  EXPECT_EQ(receiver.Request().headers.find("POST /hook HTTP/1.1\r\n"), 0u);
}

TEST(NotifyDeliveryTest, SynchronouslyReportsStartupFailureWithDefaultSummary)
{
  LoopbackHttp receiver({R"({"code":0})"});
  Config config;
  config.instance = "startup instance";
  config.timeout = 1500ms;
  config.channels.critical = ConfiguredChannel(receiver);

  EXPECT_TRUE(SendStartupFailure(config, "127.0.0.1", 8080,
                                 {"/home/test/chat/backend/main.cc", 42, "Start"},
                                 "", "database_error", "40001"));
  const auto request = receiver.Request();
  const auto payload = Json::parse(request.body);
  EXPECT_EQ(payload.at("card").at("header").at("title").at("content"), "[CRITICAL] startup_failed");
  const auto text = CardText(payload);
  EXPECT_NE(text.find("Server startup failed."), std::string::npos);
  EXPECT_NE(text.find("backend/main.cc:42"), std::string::npos);
  EXPECT_NE(text.find("db_code=database_error"), std::string::npos);
  EXPECT_NE(text.find("sql_state=40001"), std::string::npos);
  EXPECT_EQ(text.find("/home/test/chat"), std::string::npos);
}

TEST(NotifyDeliveryTest, AggregatesSuppressedWarningsAndUnroutedCriticalEvents)
{
  LoopbackHttp warnings({R"({"code":0})"});
  LoopbackHttp summaries({R"({"code":0})"});
  Config config;
  config.summary_interval = 1s;
  config.warning_cooldown = 60s;
  config.timeout = 1500ms;
  config.channels.warning = ConfiguredChannel(warnings);
  config.channels.summary = ConfiguredChannel(summaries);

  Service service(config, "localhost", 8080);
  Event warning;
  warning.severity = Severity::Warning;
  warning.event_code = "model_timeout";
  warning.provider = "provider";
  warning.model = "model";
  service.Report(warning);
  service.Report(warning);
  Event critical;
  critical.severity = Severity::Critical;
  critical.event_code = "database_error";
  service.Report(critical);

  EXPECT_NE(CardText(Json::parse(warnings.Request().body)).find("model_timeout"), std::string::npos);
  const auto summary = Json::parse(summaries.Request().body);
  service.Stop();
  EXPECT_EQ(summary.at("card").at("header").at("template"), "red");
  const auto text = CardText(summary);
  EXPECT_NE(text.find("Critical 1 次、Warning 2 次"), std::string::npos);
  EXPECT_NE(text.find("实际推送 1 条、冷却折叠 1 次"), std::string::npos);
  EXPECT_NE(text.find("model_timeout ×2"), std::string::npos);
  EXPECT_NE(text.find("provider/model"), std::string::npos);
  EXPECT_NE(text.find("database_error ×1"), std::string::npos);
}

TEST(NotifyDeliveryTest, FormatsEmptyDroppedAndOverflowSummaryWindows)
{
  for (const auto color : {"green", "orange"})
  {
    LoopbackHttp receiver({R"({"code":0})"});
    const auto channel = MakeChannel(ConfiguredChannel(receiver), 1500ms, "summary");
    ASSERT_NE(channel, nullptr);
    SummaryEnvelope summary;
    if (std::string_view(color) == "orange")
      summary.dropped_count = 5;
    EXPECT_TRUE(channel->SendSummary(summary, std::atomic<bool>{false}));
    const auto payload = Json::parse(receiver.Request().body);
    EXPECT_EQ(payload.at("card").at("header").at("template"), color);
    const auto text = CardText(payload);
    EXPECT_NE(text.find(summary.dropped_count ? "5 条通知因队列满被丢弃" : "未发生影响用户体验"),
              std::string::npos);
  }

  LoopbackHttp receiver({R"({"code":0})"});
  const auto channel = MakeChannel(ConfiguredChannel(receiver), 1500ms, "summary");
  ASSERT_NE(channel, nullptr);
  SummaryEnvelope summary;
  summary.warning_total = 7;
  summary.other_entries_count = 3;
  summary.other_events_total = 6;
  summary.overflow_truncated = true;
  summary.top_entries.push_back({Severity::Warning, "repeat", "backend/main.cc", 52, "Run", {}, 1});
  EXPECT_TRUE(channel->SendSummary(summary, std::atomic<bool>{false}));
  EXPECT_NE(CardText(Json::parse(receiver.Request().body)).find("其余至少 4 项合计 6 次"), std::string::npos);
}
} // namespace
