#include "core/src/ChatQuota.hpp"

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
} // namespace
