#pragma once

#include "notify/Config.hpp"
#include "notify/Types.hpp"

#include <atomic>
#include <chrono>
#include <memory>
#include <string>

namespace notify
{
class Channel
{
public:
  virtual ~Channel() = default;
  virtual bool SendAlert(const AlertEnvelope &alert, const std::atomic<bool> &cancel) = 0;
  virtual bool SendSummary(const SummaryEnvelope &summary, const std::atomic<bool> &cancel) = 0;
};

std::unique_ptr<Channel> MakeChannel(const ChannelConfig &config,
                                     std::chrono::milliseconds timeout,
                                     std::string level_label);
} // namespace notify
