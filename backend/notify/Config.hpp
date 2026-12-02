#pragma once

#include <chrono>
#include <string>

namespace notify
{
struct ChannelConfig
{
  std::string type = "feishu";
  std::string webhook_url;
  std::string secret;

  bool Enabled() const noexcept { return !webhook_url.empty(); }
};

struct ChannelsConfig
{
  ChannelConfig critical;
  ChannelConfig warning;
  ChannelConfig summary;
};

struct Config
{
  std::string instance;
  std::chrono::milliseconds timeout{5000};
  int queue_size = 256;
  std::chrono::seconds critical_cooldown{60};
  std::chrono::seconds warning_cooldown{300};
  std::chrono::seconds summary_interval{3600};
  bool summary_send_when_empty = false;
  ChannelsConfig channels;

  bool Enabled() const noexcept
  {
    return channels.critical.Enabled() || channels.warning.Enabled() || channels.summary.Enabled();
  }
};
} // namespace notify
