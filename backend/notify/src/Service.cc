#include "notify/Notify.hpp"
#include "common/BuildInfo.hpp"

#include <algorithm>
#include <tuple>
#include <utility>
#include <vector>

namespace notify
{
namespace
{
constexpr std::size_t kMaxTrackedEntries = 1024;
constexpr std::size_t kTopSummaryEntries = 10;

std::string MakeExtraKey(const Event &event)
{
  if (!event.provider.empty() || !event.model.empty())
  {
    if (event.provider.empty())
      return event.model;
    if (event.model.empty())
      return event.provider;
    return event.provider + "/" + event.model;
  }
  if (!event.http_method.empty() || !event.http_path.empty())
  {
    const auto path = StripQueryString(event.http_path);
    if (event.http_method.empty())
      return path;
    if (path.empty())
      return event.http_method;
    return event.http_method + " " + path;
  }
  return {};
}
} // namespace

bool Service::Fingerprint::operator<(const Fingerprint &other) const noexcept
{
  return std::tie(severity, event_code, normalized_file, line, extra_key) <
         std::tie(other.severity, other.event_code, other.normalized_file, other.line, other.extra_key);
}

Service::Service(const Config &config, const std::string &server_host, std::uint16_t server_port)
    : instance_(ResolveInstanceName(config.instance, server_host, server_port)),
      version_(build::VersionString()),
      queue_capacity_(static_cast<std::size_t>(std::max(16, config.queue_size))),
      critical_cooldown_(config.critical_cooldown),
      warning_cooldown_(config.warning_cooldown),
      summary_interval_(config.summary_interval),
      summary_send_when_empty_(config.summary_send_when_empty),
      critical_channel_(MakeChannel(config.channels.critical, config.timeout, "critical")),
      warning_channel_(MakeChannel(config.channels.warning, config.timeout, "warning")),
      summary_channel_(MakeChannel(config.channels.summary, config.timeout, "summary")),
      active_(critical_channel_ || warning_channel_ || summary_channel_)
{
  if (active_)
  {
    window_start_ = std::chrono::system_clock::now();
    next_summary_at_ = std::chrono::steady_clock::now() + summary_interval_;
    worker_ = std::thread([this] { Run(); });
  }
}

Service::~Service()
{
  Stop();
}

void Service::Report(Event event) noexcept
{
  if (!active_)
    return;
  try
  {
    if (event.occurred_at == std::chrono::system_clock::time_point{})
      event.occurred_at = std::chrono::system_clock::now();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stopping_)
        return;
      if (queue_.size() >= queue_capacity_)
      {
        ++dropped_count_;
        return;
      }
      queue_.push_back(std::move(event));
    }
    cv_.notify_one();
  }
  catch (...)
  {}
}

void Service::Stop() noexcept
{
  if (!active_)
    return;
  cancel_.store(true, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
    queue_.clear();
  }
  cv_.notify_all();
  if (worker_.joinable())
    worker_.join();
}

void Service::Run()
{
  for (;;)
  {
    Event event;
    bool has_event = false;
    bool summary_due = false;
    {
      std::unique_lock<std::mutex> lock(mutex_);
      if (summary_channel_)
      {
        cv_.wait_until(lock, next_summary_at_, [this] { return stopping_ || !queue_.empty(); });
      }
      else
      {
        cv_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      }
      if (stopping_)
        return;
      if (!queue_.empty())
      {
        event = std::move(queue_.front());
        queue_.pop_front();
        has_event = true;
      }
      else if (summary_channel_ && std::chrono::steady_clock::now() >= next_summary_at_)
      {
        summary_due = true;
      }
    }

    if (has_event)
      ProcessEvent(std::move(event));

    if (summary_channel_ && !cancel_.load(std::memory_order_relaxed))
    {
      if (summary_due || std::chrono::steady_clock::now() >= next_summary_at_)
      {
        FlushSummaryIfDue();
      }
    }
  }
}

void Service::ProcessEvent(Event event)
{
  const auto now = std::chrono::steady_clock::now();
  const std::string normalized_file = NormalizeSourcePath(event.location.file);
  const std::string extra_key = MakeExtraKey(event);

  Fingerprint fp{event.severity, event.event_code, normalized_file, event.location.line, extra_key};

  if (event.severity == Severity::Critical)
    ++window_critical_total_;
  else
    ++window_warning_total_;

  auto bucket_it = summary_buckets_.find(fp);
  if (bucket_it != summary_buckets_.end())
  {
    ++bucket_it->second.count;
  }
  else if (summary_buckets_.size() < kMaxTrackedEntries)
  {
    TopEntry entry;
    entry.severity = event.severity;
    entry.event_code = event.event_code;
    entry.normalized_file = normalized_file;
    entry.line = event.location.line;
    entry.function = event.location.function ? event.location.function : "";
    entry.extra_key = extra_key;
    entry.count = 1;
    summary_buckets_.emplace(fp, std::move(entry));
  }
  else
  {
    ++window_overflow_events_;
  }

  Channel *channel = event.severity == Severity::Critical ? critical_channel_.get() : warning_channel_.get();
  if (!channel)
    return;

  const auto cooldown = event.severity == Severity::Critical ? critical_cooldown_ : warning_cooldown_;
  std::uint64_t suppressed_to_report = 0;

  if (cooldown.count() > 0)
  {
    auto it = cooldowns_.find(fp);
    if (it == cooldowns_.end())
    {
      if (cooldowns_.size() >= kMaxTrackedEntries)
      {
        for (auto cur = cooldowns_.begin(); cur != cooldowns_.end();)
        {
          if (now >= cur->second.next_allowed_at && cur->second.suppressed == 0)
            cur = cooldowns_.erase(cur);
          else
            ++cur;
        }
        if (cooldowns_.size() >= kMaxTrackedEntries)
        {
          auto oldest = std::min_element(cooldowns_.begin(), cooldowns_.end(),
                                         [](const auto &lhs, const auto &rhs) {
                                           return lhs.second.next_allowed_at < rhs.second.next_allowed_at;
                                         });
          if (oldest != cooldowns_.end())
            cooldowns_.erase(oldest);
        }
      }
      cooldowns_.emplace(fp, CooldownEntry{now + cooldown, 0});
    }
    else if (now < it->second.next_allowed_at)
    {
      ++it->second.suppressed;
      ++window_suppressed_count_;
      return;
    }
    else
    {
      suppressed_to_report = it->second.suppressed;
      it->second.suppressed = 0;
      it->second.next_allowed_at = now + cooldown;
    }
  }

  AlertEnvelope envelope;
  envelope.event = std::move(event);
  envelope.instance = instance_;
  envelope.version = version_;
  envelope.normalized_file = normalized_file;
  envelope.suppressed = suppressed_to_report;

  if (channel->SendAlert(envelope, cancel_))
    ++window_sent_count_;
  else if (!cancel_.load(std::memory_order_relaxed))
    ++window_delivery_failed_count_;
}

void Service::FlushSummaryIfDue()
{
  if (!summary_channel_)
    return;
  const auto now_steady = std::chrono::steady_clock::now();
  if (now_steady < next_summary_at_)
    return;

  const auto window_end = std::chrono::system_clock::now();
  std::uint64_t dropped = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    dropped = dropped_count_;
    dropped_count_ = 0;
  }

  const bool has_events = (window_critical_total_ + window_warning_total_ + dropped) > 0;
  SummaryEnvelope envelope;
  envelope.instance = instance_;
  envelope.version = version_;
  envelope.window_start = window_start_;
  envelope.window_end = window_end;
  envelope.critical_total = window_critical_total_;
  envelope.warning_total = window_warning_total_;
  envelope.sent_count = window_sent_count_;
  envelope.suppressed_count = window_suppressed_count_;
  envelope.dropped_count = dropped;
  envelope.delivery_failed_count = window_delivery_failed_count_;

  std::vector<TopEntry> sorted;
  sorted.reserve(summary_buckets_.size());
  for (const auto &kv : summary_buckets_)
    sorted.push_back(kv.second);
  std::sort(sorted.begin(), sorted.end(), [](const TopEntry &a, const TopEntry &b) {
    if (a.count != b.count)
      return a.count > b.count;
    if (a.severity != b.severity)
      return a.severity == Severity::Critical;
    return std::tie(a.event_code, a.normalized_file, a.line, a.extra_key) <
           std::tie(b.event_code, b.normalized_file, b.line, b.extra_key);
  });

  if (sorted.size() <= kTopSummaryEntries)
  {
    envelope.top_entries = std::move(sorted);
  }
  else
  {
    envelope.top_entries.assign(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(kTopSummaryEntries));
    envelope.other_entries_count = sorted.size() - kTopSummaryEntries;
    for (std::size_t i = kTopSummaryEntries; i < sorted.size(); ++i)
      envelope.other_events_total += sorted[i].count;
  }
  if (window_overflow_events_ > 0)
  {
    envelope.other_events_total += window_overflow_events_;
    envelope.overflow_truncated = true;
  }

  // Reset window before sending so next window tracks fresh data.
  summary_buckets_.clear();
  window_start_ = window_end;
  next_summary_at_ = now_steady + summary_interval_;
  window_critical_total_ = 0;
  window_warning_total_ = 0;
  window_sent_count_ = 0;
  window_suppressed_count_ = 0;
  window_delivery_failed_count_ = 0;
  window_overflow_events_ = 0;

  if (!has_events && !summary_send_when_empty_)
    return;

  if (!summary_channel_->SendSummary(envelope, cancel_) && !cancel_.load(std::memory_order_relaxed))
    ++window_delivery_failed_count_;

  const auto after_send = std::chrono::steady_clock::now();
  if (after_send >= next_summary_at_)
    next_summary_at_ = after_send + summary_interval_;
}

bool SendStartupFailure(const Config &config, const std::string &server_host, std::uint16_t server_port,
                        SourceLocation location, const std::string &summary,
                        const std::string &db_code, const std::string &sql_state) noexcept
{
  if (!config.channels.critical.Enabled())
    return false;
  try
  {
    auto channel = MakeChannel(config.channels.critical, config.timeout, "critical");
    if (!channel)
      return false;

    AlertEnvelope envelope;
    envelope.event.severity = Severity::Critical;
    envelope.event.event_code = "startup_failed";
    envelope.event.component = "core";
    envelope.event.location = location;
    envelope.event.summary = summary.empty() ? "Server startup failed." : summary;
    envelope.event.db_code = db_code;
    envelope.event.sql_state = sql_state;
    envelope.event.occurred_at = std::chrono::system_clock::now();
    envelope.instance = ResolveInstanceName(config.instance, server_host, server_port);
    envelope.version = build::VersionString();
    envelope.normalized_file = NormalizeSourcePath(location.file);

    std::atomic<bool> cancel{false};
    return channel->SendAlert(envelope, cancel);
  }
  catch (...)
  {
    return false;
  }
}
} // namespace notify
