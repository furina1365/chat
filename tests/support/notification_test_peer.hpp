#pragma once

#include "notify/Notify.hpp"

#include <utility>

namespace notify
{
class ServiceTestPeer
{
public:
  // Begin with a disabled service so the tests can drive the queue without starting a worker.
  static void UseChannels(Service &service, std::unique_ptr<Channel> critical,
                          std::unique_ptr<Channel> warning, std::unique_ptr<Channel> summary)
  {
    service.critical_channel_ = std::move(critical);
    service.warning_channel_ = std::move(warning);
    service.summary_channel_ = std::move(summary);
    service.active_ = service.critical_channel_ || service.warning_channel_ || service.summary_channel_;
    service.window_start_ = std::chrono::system_clock::now();
    service.next_summary_at_ = std::chrono::steady_clock::time_point::max();
  }

  static void ProcessPending(Service &service)
  {
    while (!service.queue_.empty())
    {
      Event event = std::move(service.queue_.front());
      service.queue_.pop_front();
      service.ProcessEvent(std::move(event));
    }
  }

  static void FlushIfDue(Service &service)
  {
    service.FlushSummaryIfDue();
  }

  static void AdvanceSummary(Service &service)
  {
    service.next_summary_at_ = {};
    service.FlushSummaryIfDue();
  }

  static void ExpireCooldowns(Service &service)
  {
    for (auto &entry : service.cooldowns_)
      entry.second.next_allowed_at = {};
  }

  static void ExpireCooldown(Service &service, const std::string &event_code)
  {
    for (auto &entry : service.cooldowns_)
      if (entry.first.event_code == event_code)
        entry.second.next_allowed_at = {};
  }

  static std::size_t CooldownCount(const Service &service)
  {
    return service.cooldowns_.size();
  }
};

class RecordingChannel : public Channel
{
public:
  bool SendAlert(const AlertEnvelope &alert, const std::atomic<bool> &) override
  {
    alerts.push_back(alert);
    return succeed;
  }

  bool SendSummary(const SummaryEnvelope &summary, const std::atomic<bool> &) override
  {
    summaries.push_back(summary);
    return succeed;
  }

  bool succeed = true;
  std::vector<AlertEnvelope> alerts;
  std::vector<SummaryEnvelope> summaries;
};
} // namespace notify
