#include "common/BuildInfo.hpp"
#include "notify/Notify.hpp"
#include "notify/src/FeishuPayload.hpp"
#include "support/allocation_fault.hpp"
#include "support/curl_allocation_fault.hpp"
#include "support/notification_test_peer.hpp"
#include "support/syscall_fault.hpp"

#include <gtest/gtest.h>
#include <openssl/evp.h>

#include <array>
#include <cstdlib>
#include <ctime>
#include <iostream>
#include <map>
#include <stdexcept>
#include <string_view>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <utility>

namespace
{
thread_local bool fail_next_base64_encoding = false;
}

extern "C" int __real_EVP_EncodeBlock(unsigned char *out, const unsigned char *in, int length);

extern "C" int __wrap_EVP_EncodeBlock(unsigned char *out, const unsigned char *in, int length)
{
  if (std::exchange(fail_next_base64_encoding, false))
    return -1;
  return __real_EVP_EncodeBlock(out, in, length);
}

namespace
{
using namespace notify;

TEST(NotificationTypesTest, ResolvesLocationsWithoutExposingTheHostPath)
{
  EXPECT_EQ(NormalizeSourcePath(nullptr), "unknown");
  EXPECT_EQ(NormalizeSourcePath(""), "unknown");
  EXPECT_EQ(NormalizeSourcePath("backend/notify/Types.cc"), "backend/notify/Types.cc");
  EXPECT_EQ(NormalizeSourcePath("C:\\work\\chat\\backend\\main.cc"), "backend/main.cc");
  EXPECT_EQ(NormalizeSourcePath("/checkout/src/feature/test.cc"), "feature/test.cc");
  EXPECT_EQ(NormalizeSourcePath("/checkout/src/"), "/checkout/src/");
  EXPECT_EQ(NormalizeSourcePath("/unrelated/private/test.cc"), "test.cc");
  EXPECT_EQ(NormalizeSourcePath("/unrelated/private/"), "/unrelated/private/");
  EXPECT_EQ(NormalizeSourcePath("test.cc"), "test.cc");
  if (!build::SourceRoot().empty())
  {
    const auto file = std::string(build::SourceRoot()) + "/tests/notify/notify_test.cc";
    EXPECT_EQ(NormalizeSourcePath(file.c_str()), "tests/notify/notify_test.cc");
  }

  const SourceLocation missing{};
  const SourceLocation missing_file{nullptr, 42, "f"};
  const SourceLocation empty_file{"", 42, "f"};
  const SourceLocation missing_line{"test.cc", 0, "f"};
  const SourceLocation complete{"test.cc", 42, ""};
  EXPECT_TRUE(missing.Empty());
  EXPECT_TRUE(missing_file.Empty());
  EXPECT_TRUE(empty_file.Empty());
  EXPECT_TRUE(missing_line.Empty());
  EXPECT_FALSE(complete.Empty());
}

TEST(NotificationTypesTest, RemovesQueryParametersAndFragments)
{
  EXPECT_EQ(StripQueryString("/api/chat"), "/api/chat");
  EXPECT_EQ(StripQueryString("/api/chat?q=private#fragment"), "/api/chat");
  EXPECT_EQ(StripQueryString("/api/chat#fragment?other=private"), "/api/chat");
  EXPECT_TRUE(StripQueryString("?private").empty());
  EXPECT_TRUE(StripQueryString("").empty());
}

TEST(NotificationTypesTest, UsesUtcAndFormatsDefaultTimestampAsAnIsoDate)
{
  using Clock = std::chrono::system_clock;
  EXPECT_EQ(FormatUtcTime(Clock::from_time_t(1709215810)), "2024-02-29T14:10:10Z");
  EXPECT_EQ(FormatUtcTime(Clock::from_time_t(-1)), "1969-12-31T23:59:59Z");
  const auto now = FormatUtcTime({});
  EXPECT_EQ(now.size(), 20u);
  EXPECT_EQ(now.substr(10, 1), "T");
  EXPECT_EQ(now.substr(19), "Z");
}

TEST(NotificationTypesTest, PrefersConfiguredNameAndLabelsBothSeverities)
{
  EXPECT_EQ(ResolveInstanceName("instance-a", "127.0.0.1", 8080), "instance-a");
  const auto automatic = ResolveInstanceName("", "127.0.0.1", 65535);
  ASSERT_GT(automatic.size(), 6u);
  EXPECT_EQ(automatic.substr(automatic.size() - 6), ":65535");
  EXPECT_STREQ(SeverityLabel(Severity::Critical), "CRITICAL");
  EXPECT_STREQ(SeverityLabel(Severity::Warning), "WARNING");
}

TEST(NotificationTypesDeathTest, FallsBackToTheConfiguredHostWhenHostnameLookupFails)
{
  EXPECT_EXIT({
    if (!chat::test::DenySyscall(__NR_uname)) std::_Exit(2);
    char hostname[256]{};
    if (gethostname(hostname, sizeof(hostname)) == 0 || errno != EPERM) std::_Exit(2);
    const bool used_fallback = ResolveInstanceName("", "127.0.0.1", 8080) == "127.0.0.1:8080" &&
        ResolveInstanceName("", "", 8080) == "localhost:8080";
    std::exit(used_fallback ? 0 : 1);
  }, ::testing::ExitedWithCode(0), "");
}

TEST(FeishuPayload, FormatsAlertMetadataAndBoundsInlineText)
{
  AlertEnvelope alert;
  alert.version = "release\t1";
  alert.instance = "worker\r\nnode";
  alert.normalized_file = "backend/core/Chat.cc";
  alert.suppressed = 3;
  auto &event = alert.event;
  event.severity = Severity::Critical;
  event.event_code = "upstream_failed";
  event.component = "ai";
  event.location = {"ignored", 42, "Generate"};
  event.summary = std::string("a\x1f" "b\x7f" "c ", 6) + std::string(297, 'x') + "discard";
  event.occurred_at = std::chrono::system_clock::from_time_t(1709215810);
  event.http_method = "POST";
  event.http_path = "/api/chat?private=value";
  event.http_status = 502;
  event.provider = "provider";
  event.model = "model";
  event.upstream_status = 429;
  event.db_code = "unavailable(2013)";
  event.sql_state = "HY000";

  auto payload = detail::BuildAlertCardPayload(alert);
  EXPECT_EQ(payload.at("msg_type"), "interactive");
  const auto &header = payload.at("card").at("header");
  EXPECT_EQ(header.at("template"), "red");
  EXPECT_EQ(header.at("title").at("content"), "[CRITICAL] upstream_failed");
  const auto markdown = payload.at("card").at("elements").at(0).at("content").get<std::string>();
  for (const auto *expected : {"release 1", "worker  node", "2024-02-29T14:10:10Z", "Chat.cc:42",
                               "Generate", "abc ", "route=POST /api/chat", "http_status=502",
                               "model=provider/model", "upstream_status=429", "db_code=unavailable(2013)",
                               "sql_state=HY000", "3 次同类通知"})
    EXPECT_NE(markdown.find(expected), markdown.npos) << expected;
  EXPECT_EQ(markdown.find("private=value"), markdown.npos);
  EXPECT_EQ(markdown.find("discard"), markdown.npos);

  AlertEnvelope defaults;
  defaults.event.occurred_at = event.occurred_at;
  const auto card = detail::BuildAlertCardPayload(defaults).at("card");
  EXPECT_EQ(card.at("header").at("template"), "orange");
  EXPECT_EQ(card.at("header").at("title").at("content"), "[WARNING] service_event");
  const auto fallback = card.at("elements").at(0).at("content").get<std::string>();
  EXPECT_NE(fallback.find("`unknown` (`unknown`)"), fallback.npos);
  EXPECT_NE(fallback.find("Service error occurred"), fallback.npos);

  defaults.event.location.function = "";
  defaults.event.http_method = "POST";
  defaults.event.provider = "provider-only";
  const auto metadata = [&] {
    return detail::BuildAlertCardPayload(defaults).at("card").at("elements").at(0).at("content").get<std::string>();
  };
  const auto method_and_provider = metadata();
  EXPECT_NE(method_and_provider.find("`unknown` (`unknown`)"), method_and_provider.npos);
  EXPECT_NE(method_and_provider.find("`route=POST` | `model=provider-only`"), method_and_provider.npos);
  defaults.event.http_method.clear();
  defaults.event.http_path = "/api/chat?fixture=secret";
  defaults.event.provider.clear();
  defaults.event.model = "model-only";
  const auto path_and_model = metadata();
  EXPECT_NE(path_and_model.find("`route=/api/chat` | `model=model-only`"), path_and_model.npos);
  EXPECT_EQ(path_and_model.find("fixture=secret"), path_and_model.npos);
}

TEST(FeishuPayload, SelectsTheSummaryColorAndReportsOverflow)
{
  SummaryEnvelope summary;
  summary.window_start = std::chrono::system_clock::from_time_t(1709215810);
  summary.window_end = summary.window_start + std::chrono::minutes(10);
  const auto card = [&] { return detail::BuildSummaryCardPayload(summary).at("card"); };
  const auto color = [&] { return card().at("header").at("template"); };
  const auto lines = [&] { return card().at("elements").at(0).at("content").get<std::string>(); };
  EXPECT_EQ(color(), "green");
  EXPECT_NE(lines().find("**统计窗口 (UTC)**: 2024-02-29T14:10:10Z ~ 2024-02-29T14:20:10Z"), std::string::npos);
  EXPECT_NE(lines().find("未发生影响用户体验的服务异常"), std::string::npos);
  summary.dropped_count = 3;
  EXPECT_EQ(color(), "orange");
  EXPECT_NE(lines().find("3 条通知因队列满被丢弃"), std::string::npos);
  summary.critical_total = 6;
  summary.warning_total = 2;
  summary.top_entries = {{Severity::Critical, "quota", "backend/quota/Ledger.cc", 10, "Read", "POST /api/chat", 5},
                         {Severity::Warning, "socket", {}, 0, {}, {}, 2}};
  summary.other_entries_count = 2;
  summary.other_events_total = 5;
  EXPECT_EQ(color(), "red");
  EXPECT_NE(lines().find("[CRITICAL] quota ×5"), std::string::npos);
  EXPECT_NE(lines().find("POST /api/chat"), std::string::npos);
  EXPECT_NE(lines().find("[WARNING] socket ×2"), std::string::npos);
  EXPECT_NE(lines().find("其余 2 项合计 5 次"), std::string::npos);
  summary.overflow_truncated = true;
  EXPECT_NE(lines().find("其余至少 3 项合计 5 次"), std::string::npos);
  summary.other_entries_count = 0;
  EXPECT_NE(lines().find("其余至少 1 项合计 5 次"), std::string::npos);
}

TEST(FeishuPayload, SignsWithTheTimestampAndAcceptsBothResponseCodeFields)
{
  using Json = nlohmann::json;
  EXPECT_EQ(detail::ComputeFeishuSignature("1709215810", "fixture-secret"),
            "QQs0O4s158LAPWx+ivLwqIDmQRvG1lfdyS1Ol/zKaTw=");
  EXPECT_EQ(detail::ExtractFeishuApiCode(Json{{"code", 7}, {"StatusCode", 0}}), 7);
  EXPECT_EQ(detail::ExtractFeishuApiCode(Json{{"StatusCode", 0}}), 0);
  EXPECT_EQ(detail::ExtractFeishuApiCode(Json{{"code", "10"}, {"StatusCode", 4}}), 4);
  EXPECT_FALSE(detail::ExtractFeishuApiCode(Json{{"code", 3.5}}));
  EXPECT_FALSE(detail::ExtractFeishuApiCode(Json{{"irrelevant", 0}}));
}

TEST(FeishuPayload, ReportsBase64FailureAndStopsNotificationDelivery)
{
  fail_next_base64_encoding = true;
  try
  {
    detail::ComputeFeishuSignature("1709215810", "fixture-secret");
    ADD_FAILURE() << "signing accepted an encoding error";
  }
  catch (const std::runtime_error &error)
  {
    EXPECT_STREQ(error.what(), "Feishu Base64 encoding failed");
  }
  EXPECT_FALSE(std::exchange(fail_next_base64_encoding, false));

  ChannelConfig config;
  config.webhook_url = "http://127.0.0.1:1/fixture";
  config.secret = "fixture-secret";
  const auto channel = MakeChannel(config, std::chrono::milliseconds(200), "warning");
  ASSERT_NE(channel, nullptr);
  const std::atomic<bool> cancel{false};
  fail_next_base64_encoding = true;
  EXPECT_FALSE(channel->SendAlert({}, cancel));
  EXPECT_FALSE(std::exchange(fail_next_base64_encoding, false));
  EXPECT_EQ(detail::ComputeFeishuSignature("1709215810", "fixture-secret"),
            "QQs0O4s158LAPWx+ivLwqIDmQRvG1lfdyS1Ol/zKaTw=");
}

#if defined(OPENSSL_VERSION_MAJOR) && OPENSSL_VERSION_MAJOR >= 3
TEST(FeishuPayloadDeathTest, FailsSigningWhenOpenSslCannotProvideTheAlgorithm)
{
  EXPECT_EXIT({
    if (EVP_set_default_properties(nullptr, "provider=missing_chat_test_provider") != 1)
      std::_Exit(2);
    try
    {
      detail::ComputeFeishuSignature("1709215810", "fixture-secret");
    }
    catch (const std::runtime_error &error)
    {
      std::exit(std::string_view(error.what()) == "Feishu HMAC-SHA256 computation failed" ? 0 : 1);
    }
    std::exit(1);
  }, ::testing::ExitedWithCode(0), "");
}
#endif

TEST(NotificationServiceTest, RunsWithoutAWorkerWhenAllChannelsAreDisabled)
{
  Config config;
  EXPECT_FALSE(config.Enabled());
  EXPECT_EQ(MakeChannel(config.channels.critical, config.timeout, "critical"), nullptr);
  EXPECT_FALSE(SendStartupFailure(config, "localhost", 8080, {}, ""));

  Service service(config, "localhost", 8080);
  EXPECT_FALSE(service.Enabled());
  service.Report(Event{});
  service.Stop();
  service.Stop();
}

TEST(NotificationServiceTest, ReturnsFailureWhenTheStartupChannelCannotBeAllocated)
{
  Config config;
  config.channels.critical.webhook_url = "http://127.0.0.1:1/startup-fixture";
  const std::string server_host = "localhost";
  const std::string summary = "Startup failed";

  bool sent, allocation_failed;
  {
    chat::test::AllocationFault fault;
    sent = SendStartupFailure(config, server_host, 8080, {}, summary);
    allocation_failed = fault.Triggered();
  }
  EXPECT_TRUE(allocation_failed);
  EXPECT_FALSE(sent);
}

TEST(NotificationServiceTest, CanDeliverNewEventsAfterFailingToAllocateAQueueEntry)
{
  Config config;
  config.queue_size = 16;
  config.critical_cooldown = std::chrono::seconds(0);
  Service service(config, "localhost", 8080);
  auto channel = std::make_unique<RecordingChannel>();
  auto *recorded = channel.get();
  ServiceTestPeer::UseChannels(service, std::move(channel), nullptr, nullptr);
  std::array<Event, 16> events;
  for (auto &event : events)
  {
    event.severity = Severity::Critical;
    event.event_code = "queued";
  }

  std::size_t attempts = 0;
  bool allocation_failed;
  {
    chat::test::AllocationFault fault;
    while (!fault.Triggered() && attempts < events.size())
      service.Report(std::move(events[attempts++]));
    allocation_failed = fault.Triggered();
  }
  ASSERT_TRUE(allocation_failed);
  ServiceTestPeer::ProcessPending(service);
  EXPECT_EQ(recorded->alerts.size(), attempts - 1);

  Event recovered;
  recovered.severity = Severity::Critical;
  recovered.event_code = "recovered";
  service.Report(std::move(recovered));
  ServiceTestPeer::ProcessPending(service);
  ASSERT_EQ(recorded->alerts.size(), attempts);
  EXPECT_EQ(recorded->alerts.back().event.event_code, "recovered");
}

TEST(NotificationDeliveryDeathTest, LoggingFailureDoesNotAbortAFailedDelivery)
{
  EXPECT_EXIT({
    ChannelConfig config;
    config.webhook_url = "http://";
    const auto channel = MakeChannel(config, std::chrono::milliseconds(200), "warning");
    if (!channel) std::_Exit(2);
    std::cerr.setstate(std::ios::badbit);
    try { std::cerr.exceptions(std::ios::badbit); }
    catch (const std::ios_base::failure &) {}
    const bool delivered = channel->SendAlert({}, std::atomic<bool>{false});
    std::cerr.exceptions(std::ios::goodbit);
    std::cerr.clear();
    std::exit(delivered ? 1 : 0);
  }, ::testing::ExitedWithCode(0), "");
}

TEST(NotificationDeliveryDeathTest, ReportsFailureWhenCurlCannotAllocateARequest)
{
  EXPECT_EXIT({
    using chat::test::CurlAllocationFault;
    if (!CurlAllocationFault::Install()) std::_Exit(2);
    ChannelConfig config;
    config.webhook_url = "http://";
    const auto channel = MakeChannel(config, std::chrono::milliseconds(200), "warning");
    if (!channel) std::_Exit(2);
    CurlAllocationFault::fail = true;
    const bool delivered = channel->SendAlert({}, std::atomic<bool>{false});
    CurlAllocationFault::fail = false;
    curl_global_cleanup();
    std::exit(delivered ? 1 : 0);
  }, ::testing::ExitedWithCode(0), "reason=curl_init_failed");
}

TEST(NotificationServiceTest, SupportsIndependentChannelsAndIdempotentShutdown)
{
  for (auto channel : {&ChannelsConfig::critical, &ChannelsConfig::warning, &ChannelsConfig::summary})
  {
    Config config;
    auto &selected = config.channels.*channel;
    selected.webhook_url = "http://127.0.0.1:1/local-notify-fixture";
    EXPECT_TRUE(selected.Enabled());
    EXPECT_TRUE(config.Enabled());

    Service service(config, "localhost", 8080);
    EXPECT_TRUE(service.Enabled());
    service.Stop();
    service.Report(Event{});
    service.Stop();
  }
}

TEST(NotificationServiceTest, GroupsRepeatedAlertsAndRollsSummaryCountersForward)
{
  Config config;
  Service service(config, "localhost", 8080);
  auto critical = std::make_unique<RecordingChannel>();
  auto warning = std::make_unique<RecordingChannel>();
  auto summary = std::make_unique<RecordingChannel>();
  auto *critical_out = critical.get();
  auto *warning_out = warning.get();
  auto *summary_out = summary.get();
  warning_out->succeed = false;
  ServiceTestPeer::UseChannels(service, std::move(critical), std::move(warning), std::move(summary));

  Event model;
  model.severity = Severity::Critical;
  model.event_code = "upstream_failed";
  model.location = {"backend/core/Chat.cc", 10, "Call"};
  model.provider = "provider";
  model.model = "model";
  model.http_path = "/api/chat?fixture=1";
  service.Report(model);
  model.http_path = "/another-path?fixture=2";
  service.Report(model);
  ServiceTestPeer::ProcessPending(service);
  ASSERT_EQ(critical_out->alerts.size(), 1U);
  EXPECT_FALSE(critical_out->alerts[0].event.occurred_at == std::chrono::system_clock::time_point{});

  ServiceTestPeer::ExpireCooldowns(service);
  service.Report(model);
  Event database;
  database.event_code = "redis";
  const auto observed_at = std::chrono::system_clock::time_point{std::chrono::seconds(1709215810)};
  database.occurred_at = observed_at;
  database.location = {"backend/db/src/Redis.cc", 17, nullptr};
  database.http_method = "GET";
  database.http_path = "/api/me?private=fixture";
  service.Report(database);
  ServiceTestPeer::ProcessPending(service);
  ASSERT_EQ(critical_out->alerts.size(), 2U);
  EXPECT_EQ(critical_out->alerts.back().suppressed, 1U);
  ASSERT_EQ(warning_out->alerts.size(), 1U);
  EXPECT_EQ(warning_out->alerts.front().event.occurred_at, observed_at);
  ServiceTestPeer::FlushIfDue(service);
  EXPECT_TRUE(summary_out->summaries.empty());

  ServiceTestPeer::AdvanceSummary(service);
  ASSERT_EQ(summary_out->summaries.size(), 1U);
  const auto &window = summary_out->summaries[0];
  EXPECT_EQ(window.critical_total, 3U);
  EXPECT_EQ(window.warning_total, 1U);
  EXPECT_EQ(window.sent_count, 2U);
  EXPECT_EQ(window.suppressed_count, 1U);
  EXPECT_EQ(window.delivery_failed_count, 1U);
  ASSERT_EQ(window.top_entries.size(), 2U);
  EXPECT_EQ(window.top_entries[0].count, 3U);
  EXPECT_EQ(window.top_entries[0].extra_key, "provider/model");
  EXPECT_EQ(window.top_entries[1].extra_key, "GET /api/me");
  EXPECT_TRUE(window.top_entries[1].function.empty());
  ServiceTestPeer::AdvanceSummary(service);
  EXPECT_EQ(summary_out->summaries.size(), 1U);
}

TEST(NotificationServiceTest, SummarizesPartiallyAnnotatedEventsWithoutQueryStrings)
{
  Service service(Config{}, "localhost", 8080);
  auto summary = std::make_unique<RecordingChannel>();
  auto *output = summary.get();
  ServiceTestPeer::UseChannels(service, nullptr, nullptr, std::move(summary));

  Event provider;
  provider.severity = Severity::Critical;
  provider.event_code = "provider_only";
  provider.provider = "provider";
  service.Report(provider);

  Event model;
  model.event_code = "model_only";
  model.model = "model";
  service.Report(model);

  Event route;
  route.event_code = "path_only";
  route.http_path = "/api/chat?detail=first";
  service.Report(route);
  route.http_path = "/api/chat?detail=second";
  service.Report(route);

  Event method;
  method.event_code = "method_only";
  method.http_method = "POST";
  service.Report(method);

  Event unannotated;
  unannotated.event_code = "no_annotation";
  service.Report(unannotated);
  ServiceTestPeer::ProcessPending(service);
  ServiceTestPeer::AdvanceSummary(service);

  ASSERT_EQ(output->summaries.size(), 1U);
  const auto &entries = output->summaries.front().top_entries;
  ASSERT_EQ(entries.size(), 5U);
  EXPECT_EQ(entries[0].event_code, "path_only");
  EXPECT_EQ(entries[0].count, 2U);
  EXPECT_EQ(entries[1].event_code, "provider_only");
  std::map<std::string, std::string> keys;
  for (const auto &entry : entries)
    keys.emplace(entry.event_code, entry.extra_key);
  EXPECT_EQ(keys, (std::map<std::string, std::string>{{"provider_only", "provider"}, {"model_only", "model"},
      {"path_only", "/api/chat"}, {"method_only", "POST"}, {"no_annotation", ""}}));
}

TEST(NotificationServiceTest, KeepsOnlyTheTopBucketsAndReportsQueueAndTrackingOverflow)
{
  Config config;
  config.queue_size = 16;
  config.summary_send_when_empty = true;
  Service service(config, "localhost", 8080);
  auto summary = std::make_unique<RecordingChannel>();
  auto *summary_out = summary.get();
  ServiceTestPeer::UseChannels(service, nullptr, nullptr, std::move(summary));

  for (int group = 0; group < 65; ++group)
  {
    for (int index = 0; index < 16; ++index)
    {
      Event event;
      event.event_code = "event-" + std::to_string(group * 16 + index);
      service.Report(std::move(event));
    }
    service.Report(Event{});
    ServiceTestPeer::ProcessPending(service);
  }
  ServiceTestPeer::AdvanceSummary(service);
  ASSERT_EQ(summary_out->summaries.size(), 1U);
  const auto &window = summary_out->summaries[0];
  EXPECT_EQ(window.warning_total, 1040U);
  EXPECT_EQ(window.dropped_count, 65U);
  EXPECT_EQ(window.top_entries.size(), 10U);
  EXPECT_EQ(window.other_entries_count, 1014U);
  EXPECT_EQ(window.other_events_total, 1030U);
  EXPECT_TRUE(window.overflow_truncated);
  ServiceTestPeer::AdvanceSummary(service);
  ASSERT_EQ(summary_out->summaries.size(), 2U);
  EXPECT_TRUE(summary_out->summaries.back().top_entries.empty());
  EXPECT_EQ(summary_out->summaries.back().dropped_count, 0U);
}

TEST(NotificationServiceTest, ReclaimsExpiredAndFullCooldownTables)
{
  Service service(Config{}, "localhost", 8080);
  auto warning = std::make_unique<RecordingChannel>();
  auto *out = warning.get();
  ServiceTestPeer::UseChannels(service, nullptr, std::move(warning), nullptr);
  const auto report = [&](const std::string &code) {
    Event event;
    event.event_code = code;
    service.Report(std::move(event));
    ServiceTestPeer::ProcessPending(service);
  };
  for (int index = 0; index < 1024; ++index)
    report("first-" + std::to_string(index));
  EXPECT_EQ(ServiceTestPeer::CooldownCount(service), 1024U);
  ServiceTestPeer::ExpireCooldowns(service);
  report("reclaimed");
  EXPECT_EQ(ServiceTestPeer::CooldownCount(service), 1U);

  report("reclaimed");
  EXPECT_EQ(out->alerts.size(), 1025U);
  for (int index = 0; index < 1023; ++index)
    report("active-" + std::to_string(index));
  ServiceTestPeer::ExpireCooldown(service, "reclaimed");
  report("new entry");
  EXPECT_EQ(ServiceTestPeer::CooldownCount(service), 1024U);
  report("reclaimed");
  EXPECT_EQ(out->alerts.back().event.event_code, "reclaimed");
  EXPECT_EQ(out->alerts.back().suppressed, 0U);
}

TEST(NotificationServiceTest, AccountsForSummaryDeliveryFailureInTheNextWindow)
{
  Config config;
  config.summary_send_when_empty = true;
  Service service(config, "localhost", 8080);
  auto summary = std::make_unique<RecordingChannel>();
  auto *out = summary.get();
  out->succeed = false;
  ServiceTestPeer::UseChannels(service, nullptr, nullptr, std::move(summary));
  ServiceTestPeer::AdvanceSummary(service);
  out->succeed = true;
  ServiceTestPeer::AdvanceSummary(service);
  ASSERT_EQ(out->summaries.size(), 2U);
  EXPECT_EQ(out->summaries[0].delivery_failed_count, 0U);
  EXPECT_EQ(out->summaries[1].delivery_failed_count, 1U);
}

TEST(NotificationServiceTest, DoesNotSendAnotherSummaryImmediatelyAfterSlowDelivery)
{
  using namespace std::chrono_literals;
  class SlowSummary final : public RecordingChannel
  {
    bool SendSummary(const SummaryEnvelope &summary, const std::atomic<bool> &cancel) override
    {
      if (summaries.empty())
        std::this_thread::sleep_for(1100ms);
      return RecordingChannel::SendSummary(summary, cancel);
    }
  };

  Config config;
  config.summary_interval = 1s;
  config.summary_send_when_empty = true;
  Service service(config, "localhost", 8080);
  auto summary = std::make_unique<SlowSummary>();
  auto *out = summary.get();
  ServiceTestPeer::UseChannels(service, nullptr, nullptr, std::move(summary));
  ServiceTestPeer::AdvanceSummary(service);
  ASSERT_EQ(out->summaries.size(), 1u);
  ServiceTestPeer::FlushIfDue(service);
  EXPECT_EQ(out->summaries.size(), 1u);
}
} // namespace
