#include "common/BuildInfo.hpp"
#include "notify/Notify.hpp"

#include <gtest/gtest.h>

#include <ctime>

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
  EXPECT_EQ(NormalizeSourcePath("/unrelated/private/test.cc"), "test.cc");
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
} // namespace
