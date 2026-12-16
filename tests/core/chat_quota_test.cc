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
  const auto check = [&] { return quota::Check([&](bool) { return usage; }); };
  EXPECT_FALSE(check());
  ++usage.personal.confirmed_tokens;
  ASSERT_TRUE(check());
  EXPECT_EQ(check()->reason, quota::Rejection::Reason::PersonalLimit);
  EXPECT_EQ(check()->recover_at, 1234);
  ++usage.site.confirmed_tokens;
  ASSERT_TRUE(check());
  EXPECT_EQ(check()->reason, quota::Rejection::Reason::SiteLimit);
  EXPECT_EQ(check()->recover_at, 5678);
  --usage.personal.confirmed_tokens;
  EXPECT_EQ(check()->reason, quota::Rejection::Reason::SiteLimit);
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
  EXPECT_FALSE(quota::Check(read));
  EXPECT_EQ(reads, (std::vector<bool>{false}));
  reads.clear();

  usage.personal.confirmed_tokens = 10;
  auto personal = quota::Check(read);
  ASSERT_TRUE(personal);
  EXPECT_EQ(personal->reason, quota::Rejection::Reason::PersonalLimit);
  EXPECT_EQ(personal->recover_at, 1234);
  EXPECT_EQ(reads, (std::vector<bool>{false, true}));
  reads.clear();

  usage.site.confirmed_tokens = 20;
  auto site = quota::Check(read);
  ASSERT_TRUE(site);
  EXPECT_EQ(site->reason, quota::Rejection::Reason::SiteLimit);
  EXPECT_EQ(site->recover_at, 5678);
  EXPECT_FALSE(site->location.Empty());
  EXPECT_EQ(reads, (std::vector<bool>{false, true}));
}

TEST(ChatQuota, KeepsAQuotaRejectionIfRecoveryEstimateFails)
{
  const auto rejected = quota::Check([](bool estimate_recovery) {
    if (estimate_recovery) throw db::Error{db::ErrorCode::Timeout, "Estimate timed out"};
    return quota::UsageSnapshot{{11, 10, true, std::nullopt}, {19, 20, false, std::nullopt}};
  });
  ASSERT_TRUE(rejected);
  EXPECT_EQ(rejected->reason, quota::Rejection::Reason::PersonalLimit);
  EXPECT_FALSE(rejected->recover_at);
}

TEST(ChatQuota, MapsUnavailableAdmissionToAServiceErrorAndReportsItWithoutDriverDetails)
{
  notify::Service notifications({}, "127.0.0.1", 0);
  auto critical = std::make_unique<notify::RecordingChannel>();
  auto *recording = critical.get();
  notify::ServiceTestPeer::UseChannels(notifications, std::move(critical), nullptr, nullptr);
  const auto location = CHAT_NOTIFY_LOC;
  const auto rejection = quota::Check([&](bool estimate_recovery) -> quota::UsageSnapshot {
    EXPECT_FALSE(estimate_recovery);
    throw db::Error{db::ErrorCode::Unavailable, "driver-secret", 45, "08000", location};
  });
  ASSERT_TRUE(rejection);
  EXPECT_EQ(rejection->reason, quota::Rejection::Reason::Unavailable);
  const auto response = std::make_shared<HttpResponse>();
  HttpResponseTestPeer::SetWake(*response);
  ReplyQuotaError(response, false, *rejection, &notifications);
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
  const auto rejection = quota::Check([](bool) {
    return quota::UsageSnapshot{{9, 10, false, 1234}, {20, 20, false, 5678}};
  });
  ASSERT_TRUE(rejection);

  const auto response = std::make_shared<HttpResponse>();
  HttpResponseTestPeer::SetWake(*response);
  response->StartStream();
  ReplyQuotaError(response, true, *rejection, &notifications);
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
