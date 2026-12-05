#include "core/src/ChatQuota.hpp"
#include "support/http_response_test_peer.hpp"
#include "support/notification_test_peer.hpp"

#include <gtest/gtest.h>

namespace
{
using namespace chat::detail;
using Json = nlohmann::json;

TEST(ChatQuota, RejectsAtTheLimitAndGivesTheSiteLimitPriority)
{
  auto usage = quota::UsageSnapshot{{9, 10, true, 1234}, {19, 20, false, 5678}};
  EXPECT_FALSE(ExhaustedQuota(usage));
  ++usage.personal.confirmed_tokens;
  EXPECT_EQ(ExhaustedQuota(usage), QuotaScope::Personal);
  EXPECT_EQ(QuotaForScope(usage, QuotaScope::Personal).recover_at, 1234);
  ++usage.site.confirmed_tokens;
  EXPECT_EQ(ExhaustedQuota(usage), QuotaScope::Site);
  EXPECT_EQ(QuotaForScope(usage, QuotaScope::Site).recover_at, 5678);
  --usage.personal.confirmed_tokens;
  EXPECT_EQ(ExhaustedQuota(usage), QuotaScope::Site);
}

TEST(ChatQuota, SerializesCountersAndOptionalRecoveryForPublicResponses)
{
  auto usage = quota::Usage{9, 10, true, 1234};
  EXPECT_EQ(TokenUsage(usage), (Json{{"confirmed_tokens", 9}, {"limit", 10},
                                    {"missing_usage", true}, {"recover_at", 1234}}));
  usage.recover_at.reset();
  EXPECT_TRUE(TokenUsage(usage).at("recover_at").is_null());
  EXPECT_EQ(QuotaErrorBody("personal_token_quota_exceeded", "limit reached", 1234),
            (Json{{"code", "personal_token_quota_exceeded"}, {"error", "limit reached"}, {"recover_at", 1234}}));
  EXPECT_EQ(QuotaErrorBody("token_usage_unavailable", "exhausted", std::nullopt),
            (Json{{"code", "token_usage_unavailable"}, {"error", "exhausted"}}));
}

TEST(ChatQuota, ReadsRecoveryOnlyAfterRejectingAdmission)
{
  std::vector<bool> reads;
  quota::UsageSnapshot usage{{9, 10, false, 1234}, {19, 20, false, 5678}};
  const auto read = [&](bool estimate_recovery) {
    reads.push_back(estimate_recovery);
    if (estimate_recovery) return usage;
    return quota::UsageSnapshot{{usage.personal.confirmed_tokens, 10, false, std::nullopt},
                                {usage.site.confirmed_tokens, 20, false, std::nullopt}};
  };
  EXPECT_FALSE(CheckQuota(read, nullptr));
  EXPECT_EQ(reads, (std::vector<bool>{false}));
  reads.clear();

  usage.personal.confirmed_tokens = 10;
  auto personal = CheckQuota(read, nullptr);
  ASSERT_TRUE(personal);
  EXPECT_STREQ(personal->status, "429 Too Many Requests");
  EXPECT_STREQ(personal->code, "personal_token_quota_exceeded");
  EXPECT_EQ(personal->recover_at, 1234);
  EXPECT_EQ(reads, (std::vector<bool>{false, true}));
  reads.clear();

  usage.site.confirmed_tokens = 20;
  notify::Service notifications({}, "127.0.0.1", 0);
  auto site = CheckQuota(read, &notifications);
  ASSERT_TRUE(site);
  EXPECT_STREQ(site->code, "site_token_quota_exceeded");
  EXPECT_EQ(site->recover_at, 5678);
  EXPECT_EQ(site->notifications, &notifications);
  EXPECT_FALSE(site->location.Empty());
  EXPECT_EQ(reads, (std::vector<bool>{false, true}));
}

TEST(ChatQuota, KeepsAQuotaRejectionIfRecoveryEstimateFails)
{
  const auto rejected = CheckQuota([](bool estimate_recovery) {
    if (estimate_recovery) throw db::Error{db::ErrorCode::Timeout, "Estimate timed out"};
    return quota::UsageSnapshot{{11, 10, true, std::nullopt}, {19, 20, false, std::nullopt}};
  }, nullptr);
  ASSERT_TRUE(rejected);
  EXPECT_STREQ(rejected->code, "personal_token_quota_exceeded");
  EXPECT_FALSE(rejected->recover_at);
}

TEST(ChatQuota, MapsUnavailableAdmissionToAServiceErrorAndReportsItWithoutDriverDetails)
{
  notify::Service notifications({}, "127.0.0.1", 0);
  auto critical = std::make_unique<notify::RecordingChannel>();
  auto *recording = critical.get();
  notify::ServiceTestPeer::UseChannels(notifications, std::move(critical), nullptr, nullptr);
  const auto location = CHAT_NOTIFY_LOC;
  const auto rejection = CheckQuota([&](bool estimate_recovery) -> quota::UsageSnapshot {
    EXPECT_FALSE(estimate_recovery);
    throw db::Error{db::ErrorCode::Unavailable, "driver-secret", 45, "08000", location};
  }, &notifications);
  ASSERT_TRUE(rejection);
  EXPECT_STREQ(rejection->status, "503 Service Unavailable");
  EXPECT_STREQ(rejection->code, "token_usage_unavailable");
  const auto response = std::make_shared<HttpResponse>();
  HttpResponseTestPeer::SetWake(*response);
  ReplyQuotaError(response, false, *rejection);
  const auto wire = HttpResponseTestPeer::Output(*response);
  EXPECT_EQ(wire.find("HTTP/1.1 503 Service Unavailable\r\n"), 0U);
  EXPECT_EQ(wire.find("driver-secret"), wire.npos);
  EXPECT_EQ(wire.find("08000"), wire.npos);
  const auto separator = wire.find("\r\n\r\n");
  ASSERT_NE(separator, wire.npos);
  EXPECT_EQ(Json::parse(wire.substr(separator + 4)).at("code"), "token_usage_unavailable");

  notify::ServiceTestPeer::ProcessPending(notifications);
  ASSERT_EQ(recording->alerts.size(), 1U);
  const auto &event = recording->alerts.front().event;
  EXPECT_EQ(event.event_code, "redis_unavailable");
  EXPECT_EQ(event.component, "db");
  EXPECT_EQ(event.db_code, "unavailable(45)");
  EXPECT_EQ(event.sql_state, "08000");
  EXPECT_EQ(event.location.line, location.line);
  EXPECT_EQ(event.http_method, "POST");
  EXPECT_EQ(event.http_path, "/api/chat");
  EXPECT_EQ(event.http_status, 503);
}

TEST(ChatQuota, ReportsSiteExhaustionAndSendsAStreamErrorWithRecoveryTime)
{
  notify::Service notifications({}, "127.0.0.1", 0);
  auto critical = std::make_unique<notify::RecordingChannel>();
  auto *recording = critical.get();
  notify::ServiceTestPeer::UseChannels(notifications, std::move(critical), nullptr, nullptr);
  const auto rejection = CheckQuota([](bool) {
    return quota::UsageSnapshot{{9, 10, false, 1234}, {20, 20, false, 5678}};
  }, &notifications);
  ASSERT_TRUE(rejection);

  const auto response = std::make_shared<HttpResponse>();
  HttpResponseTestPeer::SetWake(*response);
  response->StartStream();
  ReplyQuotaError(response, true, *rejection);
  const auto wire = HttpResponseTestPeer::Output(*response);
  EXPECT_EQ(wire.find("HTTP/1.1 200 OK\r\n"), 0U);
  constexpr std::string_view marker = "event: error\ndata: ";
  const auto data = wire.find(marker);
  ASSERT_NE(data, wire.npos);
  const auto start = data + marker.size();
  const auto end = wire.find("\n\n", start);
  ASSERT_NE(end, wire.npos);
  const auto body = Json::parse(wire.substr(start, end - start));
  EXPECT_EQ(body.at("code"), "site_token_quota_exceeded");
  EXPECT_EQ(body.at("recover_at"), 5678);
  EXPECT_EQ(wire.substr(end), "\n\n\r\n0\r\n\r\n");

  notify::ServiceTestPeer::ProcessPending(notifications);
  ASSERT_EQ(recording->alerts.size(), 1U);
  const auto &event = recording->alerts.front().event;
  EXPECT_EQ(event.event_code, "site_token_quota_exceeded");
  EXPECT_EQ(event.component, "quota");
  EXPECT_EQ(event.http_status, 429);
}
} // namespace
