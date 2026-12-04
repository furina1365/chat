#pragma once

#include "notify/Channel.hpp"
#include "notify/Config.hpp"
#include "notify/Types.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace notify
{
class Service
{
public:
  Service(const Config &config, const std::string &server_host, std::uint16_t server_port);
  ~Service();

  Service(const Service &) = delete;
  Service &operator=(const Service &) = delete;

  bool Enabled() const noexcept { return active_; }
  void Report(Event event) noexcept;
  void Stop() noexcept;

private:
  friend class ServiceTestPeer;

  struct Fingerprint
  {
    Severity severity = Severity::Warning;
    std::string event_code;
    std::string normalized_file;
    int line = 0;
    std::string extra_key;

    bool operator<(const Fingerprint &other) const noexcept;
  };

  struct CooldownEntry
  {
    std::chrono::steady_clock::time_point next_allowed_at{};
    std::uint64_t suppressed = 0;
  };

  void Run();
  void ProcessEvent(Event event);
  void FlushSummaryIfDue();

  std::string instance_;
  std::string version_;
  std::size_t queue_capacity_ = 256;
  std::chrono::seconds critical_cooldown_{60};
  std::chrono::seconds warning_cooldown_{300};
  std::chrono::seconds summary_interval_{3600};
  bool summary_send_when_empty_ = false;

  std::unique_ptr<Channel> critical_channel_;
  std::unique_ptr<Channel> warning_channel_;
  std::unique_ptr<Channel> summary_channel_;
  bool active_ = false;

  std::atomic<bool> cancel_{false};
  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<Event> queue_;
  bool stopping_ = false;
  std::uint64_t dropped_count_ = 0;

  // Worker-thread-only state (accessed only on worker_ once started).
  std::map<Fingerprint, CooldownEntry> cooldowns_;
  std::map<Fingerprint, TopEntry> summary_buckets_;
  std::chrono::system_clock::time_point window_start_{};
  std::chrono::steady_clock::time_point next_summary_at_{};
  std::uint64_t window_critical_total_ = 0;
  std::uint64_t window_warning_total_ = 0;
  std::uint64_t window_sent_count_ = 0;
  std::uint64_t window_suppressed_count_ = 0;
  std::uint64_t window_delivery_failed_count_ = 0;
  std::uint64_t window_overflow_events_ = 0;

  std::thread worker_;
};

// Perform a single bounded synchronous critical notification for startup failures.
bool SendStartupFailure(const Config &config, const std::string &server_host, std::uint16_t server_port,
                        SourceLocation location, const std::string &summary,
                        const std::string &db_code = {}, const std::string &sql_state = {}) noexcept;
} // namespace notify
