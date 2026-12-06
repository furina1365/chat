#include "FeishuPayload.hpp"

#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <algorithm>
#include <array>
#include <sstream>
#include <stdexcept>

namespace notify::detail
{
using Json = nlohmann::json;

std::string ComputeFeishuSignature(const std::string &timestamp, const std::string &secret)
{
  const std::string key = timestamp + "\n" + secret;
  std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
  unsigned int digest_len = 0;
  const unsigned char empty = 0;
  if (!HMAC(EVP_sha256(), key.data(), static_cast<int>(key.size()),
            &empty, 0, digest.data(), &digest_len) ||
      digest_len == 0)
    throw std::runtime_error("Feishu HMAC-SHA256 computation failed");

  std::string encoded(4 * ((digest_len + 2) / 3), '\0');
  const int written = EVP_EncodeBlock(
      reinterpret_cast<unsigned char *>(encoded.data()),
      digest.data(),
      static_cast<int>(digest_len));
  if (written < 0)
    throw std::runtime_error("Feishu Base64 encoding failed");
  encoded.resize(static_cast<std::size_t>(written));
  return encoded;
}

namespace
{
std::string SanitizeInline(const std::string &input, std::size_t max_len = 256)
{
  std::string out;
  out.reserve(std::min(input.size(), max_len));
  for (unsigned char ch : input)
  {
    if (out.size() >= max_len)
      break;
    if (ch == '\r' || ch == '\n' || ch == '\t')
      out.push_back(' ');
    else if (ch >= 0x20 && ch != 0x7f)
      out.push_back(static_cast<char>(ch));
  }
  return out;
}

std::string FormatCodeLocation(const std::string &normalized_file, int line, const char *function)
{
  const std::string file = normalized_file.empty() ? "unknown" : normalized_file;
  const std::string func = (function && function[0] != '\0') ? function : "unknown";
  if (line > 0)
    return "`" + file + ":" + std::to_string(line) + "` (`" + func + "`)";
  return "`" + file + "` (`" + func + "`)";
}
} // namespace

Json BuildAlertCardPayload(const AlertEnvelope &alert)
{
  const auto &ev = alert.event;
  const char *header_color = ev.severity == Severity::Critical ? "red" : "orange";
  const std::string title = std::string("[") + SeverityLabel(ev.severity) + "] " +
                            (ev.event_code.empty() ? "service_event" : SanitizeInline(ev.event_code, 64));

  std::ostringstream md;
  md << "**版本 Tag**: " << SanitizeInline(alert.version, 128) << "\n"
     << "**实例**: " << SanitizeInline(alert.instance, 128) << "\n"
     << "**时间 (UTC)**: " << FormatUtcTime(ev.occurred_at) << "\n"
     << "**级别**: " << SeverityLabel(ev.severity) << "\n"
     << "**模块 / 事件**: "
     << (ev.component.empty() ? "unknown" : SanitizeInline(ev.component, 64))
     << " / "
     << (ev.event_code.empty() ? "unknown" : SanitizeInline(ev.event_code, 64)) << "\n"
     << "**代码位置**: " << FormatCodeLocation(alert.normalized_file, ev.location.line, ev.location.function) << "\n"
     << "**详情摘要**: " << (ev.summary.empty() ? "Service error occurred" : SanitizeInline(ev.summary, 300));

  std::vector<std::string> meta;
  if (!ev.http_method.empty() || !ev.http_path.empty())
  {
    std::string route = SanitizeInline(ev.http_method, 16);
    if (!ev.http_path.empty())
    {
      if (!route.empty())
        route.push_back(' ');
      route += SanitizeInline(StripQueryString(ev.http_path), 160);
    }
    meta.push_back("route=" + route);
  }
  if (ev.http_status > 0)
    meta.push_back("http_status=" + std::to_string(ev.http_status));
  if (!ev.provider.empty() || !ev.model.empty())
  {
    std::string target = SanitizeInline(ev.provider, 64);
    if (!ev.model.empty())
    {
      if (!target.empty())
        target.push_back('/');
      target += SanitizeInline(ev.model, 96);
    }
    meta.push_back("model=" + target);
  }
  if (ev.upstream_status > 0)
    meta.push_back("upstream_status=" + std::to_string(ev.upstream_status));
  if (!ev.db_code.empty())
    meta.push_back("db_code=" + SanitizeInline(ev.db_code, 48));
  if (!ev.sql_state.empty())
    meta.push_back("sql_state=" + SanitizeInline(ev.sql_state, 16));

  if (!meta.empty())
  {
    md << "\n**元信息**: ";
    for (std::size_t i = 0; i < meta.size(); ++i)
    {
      if (i > 0)
        md << " | ";
      md << "`" << meta[i] << "`";
    }
  }

  if (alert.suppressed > 0)
    md << "\n**折叠计数**: 距上次通知期间已折叠 " << alert.suppressed << " 次同类通知";

  return Json{
      {"msg_type", "interactive"},
      {"card", {
          {"config", {{"wide_screen_mode", true}}},
          {"header", {
              {"template", header_color},
              {"title", {{"tag", "plain_text"}, {"content", title}}}
          }},
          {"elements", Json::array({
              {{"tag", "markdown"}, {"content", md.str()}}
          })}
      }}
  };
}

Json BuildSummaryCardPayload(const SummaryEnvelope &summary)
{
  const char *header_color = summary.critical_total > 0 ? "red"
                             : (summary.warning_total > 0 || summary.dropped_count > 0) ? "orange" : "green";
  std::ostringstream md;
  md << "**统计窗口 (UTC)**: " << FormatUtcTime(summary.window_start)
     << " ~ " << FormatUtcTime(summary.window_end) << "\n"
     << "**版本 Tag**: " << SanitizeInline(summary.version, 128) << "\n"
     << "**实例**: " << SanitizeInline(summary.instance, 128) << "\n"
     << "**总览**: Critical " << summary.critical_total << " 次、Warning " << summary.warning_total << " 次"
     << "（实际推送 " << summary.sent_count
     << " 条、冷却折叠 " << summary.suppressed_count
     << " 次、队列满丢弃 " << summary.dropped_count
     << " 次、Webhook 投递失败 " << summary.delivery_failed_count << " 次）";

  if (summary.top_entries.empty())
  {
    if (summary.dropped_count > 0)
      md << "\n\n本周期内有 " << summary.dropped_count << " 条通知因队列满被丢弃，未计入明细统计。";
    else
      md << "\n\n本周期内未发生影响用户体验的服务异常。";
  }
  else
  {
    md << "\n\n**Top 异常明细**:";
    for (std::size_t i = 0; i < summary.top_entries.size(); ++i)
    {
      const auto &item = summary.top_entries[i];
      md << "\n" << (i + 1) << ". [" << SeverityLabel(item.severity) << "] "
         << SanitizeInline(item.event_code, 64) << " ×" << item.count
         << " | " << FormatCodeLocation(item.normalized_file, item.line, item.function.c_str());
      if (!item.extra_key.empty())
        md << " | `" << SanitizeInline(item.extra_key, 128) << "`";
    }
    if (summary.other_entries_count > 0 || summary.other_events_total > 0)
    {
      if (summary.overflow_truncated)
      {
        md << "\n其余至少 " << (summary.other_entries_count + 1) << " 项合计 "
           << summary.other_events_total << " 次（含超出上限归并事件）。";
      }
      else
      {
        md << "\n其余 " << summary.other_entries_count << " 项合计 "
           << summary.other_events_total << " 次。";
      }
    }
  }

  return Json{
      {"msg_type", "interactive"},
      {"card", {
          {"config", {{"wide_screen_mode", true}}},
          {"header", {
              {"template", header_color},
              {"title", {{"tag", "plain_text"}, {"content", "[SUMMARY] 线上异常周期汇总"}}}
          }},
          {"elements", Json::array({
              {{"tag", "markdown"}, {"content", md.str()}}
          })}
      }}
  };
}

std::optional<int> ExtractFeishuApiCode(const Json &parsed)
{
  for (const char *key : {"code", "StatusCode"})
  {
    const auto it = parsed.find(key);
    if (it != parsed.end() && it->is_number_integer())
      return it->get<int>();
  }
  return std::nullopt;
}

} // namespace notify::detail
