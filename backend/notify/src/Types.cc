#include "notify/Types.hpp"
#include "common/BuildInfo.hpp"

#include <unistd.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <ctime>

namespace notify
{
std::string NormalizeSourcePath(const char *raw_file)
{
  if (!raw_file || raw_file[0] == '\0')
    return "unknown";
  std::string path(raw_file);
  std::replace(path.begin(), path.end(), '\\', '/');

  const auto root_view = build::SourceRoot();
  if (!root_view.empty())
  {
    std::string root(root_view);
    std::replace(root.begin(), root.end(), '\\', '/');
    while (!root.empty() && root.back() == '/')
      root.pop_back();
    if (!root.empty() && path.size() > root.size() + 1 &&
        path.compare(0, root.size(), root) == 0 && path[root.size()] == '/')
      return path.substr(root.size() + 1);
  }

  const auto backend_pos = path.find("/backend/");
  if (backend_pos != std::string::npos)
    return path.substr(backend_pos + 1);
  if (path.rfind("backend/", 0) == 0)
    return path;

  const auto src_pos = path.find("/src/");
  if (src_pos != std::string::npos && src_pos + 5 < path.size())
    return path.substr(src_pos + 5);

  const auto slash = path.find_last_of('/');
  if (slash != std::string::npos && slash + 1 < path.size())
    return path.substr(slash + 1);
  return path;
}

std::string StripQueryString(std::string_view path)
{
  const auto end = path.find_first_of("?#");
  return std::string(end == std::string_view::npos ? path : path.substr(0, end));
}

std::string FormatUtcTime(std::chrono::system_clock::time_point tp)
{
  if (tp == std::chrono::system_clock::time_point{})
    tp = std::chrono::system_clock::now();
  const std::time_t seconds = std::chrono::system_clock::to_time_t(tp);
  std::tm utc{};
  gmtime_r(&seconds, &utc);
  std::array<char, 32> buffer{};
  const auto written = std::snprintf(
      buffer.data(), buffer.size(), "%04d-%02d-%02dT%02d:%02d:%02dZ",
      utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
      utc.tm_hour, utc.tm_min, utc.tm_sec);
  return written > 0 ? std::string(buffer.data(), static_cast<std::size_t>(written)) : "1970-01-01T00:00:00Z";
}

std::string ResolveInstanceName(const std::string &configured, const std::string &host, std::uint16_t port)
{
  if (!configured.empty())
    return configured;
  std::array<char, 256> name{};
  std::string resolved;
  if (gethostname(name.data(), name.size() - 1) == 0)
  {
    name.back() = '\0';
    resolved = name.data();
  }
  if (resolved.empty())
    resolved = host.empty() ? "localhost" : host;
  return resolved + ":" + std::to_string(port);
}

const char *SeverityLabel(Severity severity) noexcept
{
  return severity == Severity::Critical ? "CRITICAL" : "WARNING";
}

const char *SeverityKey(Severity severity) noexcept
{
  return severity == Severity::Critical ? "critical" : "warning";
}
} // namespace notify
