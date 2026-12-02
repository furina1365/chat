#pragma once

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace notify
{
struct SourceLocation
{
  const char *file = "";
  int line = 0;
  const char *function = "";

  constexpr bool Empty() const noexcept { return !file || file[0] == '\0' || line <= 0; }
};

enum class ErrorOrigin
{
  None,
  MySql,
  Redis,
  Turnstile,
  Smtp,
  Upstream,
  Internal
};

enum class Severity
{
  Critical,
  Warning
};

struct Event
{
  Severity severity = Severity::Warning;
  std::string event_code;
  std::string component;
  SourceLocation location{};
  std::string summary;
  std::string http_method;
  std::string http_path;
  int http_status = 0;
  std::string provider;
  std::string model;
  int upstream_status = 0;
  std::string db_code;
  std::string sql_state;
  std::chrono::system_clock::time_point occurred_at{};
};

struct AlertEnvelope
{
  Event event;
  std::string instance;
  std::string version;
  std::string normalized_file;
  std::uint64_t suppressed = 0;
};

struct TopEntry
{
  Severity severity = Severity::Warning;
  std::string event_code;
  std::string normalized_file;
  int line = 0;
  std::string function;
  std::string extra_key;
  std::uint64_t count = 0;
};

struct SummaryEnvelope
{
  std::string instance;
  std::string version;
  std::chrono::system_clock::time_point window_start{};
  std::chrono::system_clock::time_point window_end{};
  std::uint64_t critical_total = 0;
  std::uint64_t warning_total = 0;
  std::uint64_t sent_count = 0;
  std::uint64_t suppressed_count = 0;
  std::uint64_t dropped_count = 0;
  std::uint64_t delivery_failed_count = 0;
  std::vector<TopEntry> top_entries;
  std::uint64_t other_entries_count = 0;
  std::uint64_t other_events_total = 0;
};

std::string NormalizeSourcePath(const char *raw_file);
std::string StripQueryString(std::string_view path);
std::string FormatUtcTime(std::chrono::system_clock::time_point tp);
std::string ResolveInstanceName(const std::string &configured, const std::string &host, std::uint16_t port);
const char *SeverityLabel(Severity severity) noexcept;
const char *SeverityKey(Severity severity) noexcept;
} // namespace notify

#define CHAT_NOTIFY_LOC ::notify::SourceLocation{__FILE__, __LINE__, __func__}
