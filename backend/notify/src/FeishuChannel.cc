#include "notify/Channel.hpp"
#include "FeishuPayload.hpp"
#include "common/Curl.hpp"

#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <utility>

namespace notify
{
namespace
{
using Json = nlohmann::json;

constexpr std::size_t kMaxResponseBytes = 16 * 1024;

struct ResponseBuffer
{
  std::string data;
};

std::size_t WriteResponse(char *ptr, std::size_t size, std::size_t nmemb, void *userdata)
{
  const auto total = size * nmemb;
  auto *buffer = static_cast<ResponseBuffer *>(userdata);
  if (buffer->data.size() < kMaxResponseBytes)
  {
    const auto remaining = kMaxResponseBytes - buffer->data.size();
    buffer->data.append(ptr, std::min(total, remaining));
  }
  return total;
}

int ProgressCheck(void *clientp, curl_off_t, curl_off_t, curl_off_t, curl_off_t)
{
  const auto *cancel = static_cast<const std::atomic<bool> *>(clientp);
  return (cancel && cancel->load(std::memory_order_relaxed)) ? 1 : 0;
}

class FeishuChannel final : public Channel
{
public:
  FeishuChannel(ChannelConfig config, std::chrono::milliseconds timeout, std::string level_label)
      : config_(std::move(config)), timeout_(timeout), level_label_(std::move(level_label))
  {}

  bool SendAlert(const AlertEnvelope &alert, const std::atomic<bool> &cancel) override
  {
    return PostJson(detail::BuildAlertCardPayload(alert), cancel);
  }

  bool SendSummary(const SummaryEnvelope &summary, const std::atomic<bool> &cancel) override
  {
    return PostJson(detail::BuildSummaryCardPayload(summary), cancel);
  }

private:
  bool PostJson(Json payload, const std::atomic<bool> &cancel)
  {
    if (cancel.load(std::memory_order_relaxed))
      return false;

    try
    {
      transport::InitCurl();
      if (!config_.secret.empty())
      {
        const auto now_sec = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const std::string timestamp = std::to_string(now_sec);
        payload["timestamp"] = timestamp;
        payload["sign"] = detail::ComputeFeishuSignature(timestamp, config_.secret);
      }

      const std::string body = payload.dump();

      auto curl = std::unique_ptr<CURL, decltype(&curl_easy_cleanup)>(curl_easy_init(), curl_easy_cleanup);
      if (!curl)
      {
        LogFailure("curl_init_failed", 0, 0, -1);
        return false;
      }

      curl_slist *raw_headers = nullptr;
      raw_headers = curl_slist_append(raw_headers, "Content-Type: application/json; charset=utf-8");
      auto headers = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>(raw_headers, curl_slist_free_all);

      ResponseBuffer response;
      const long total_timeout_ms = static_cast<long>(timeout_.count());
      const long connect_timeout_ms = static_cast<long>(std::min<std::int64_t>(timeout_.count(), 3000));

      curl_easy_setopt(curl.get(), CURLOPT_URL, config_.webhook_url.c_str());
      curl_easy_setopt(curl.get(), CURLOPT_POST, 1L);
      curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, body.data());
      curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDSIZE_LARGE, static_cast<curl_off_t>(body.size()));
      curl_easy_setopt(curl.get(), CURLOPT_HTTPHEADER, headers.get());
      curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
      curl_easy_setopt(curl.get(), CURLOPT_FOLLOWLOCATION, 0L);
      curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, total_timeout_ms);
      curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, connect_timeout_ms);
      curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, &WriteResponse);
      curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &response);
      curl_easy_setopt(curl.get(), CURLOPT_NOPROGRESS, 0L);
      curl_easy_setopt(curl.get(), CURLOPT_XFERINFOFUNCTION, &ProgressCheck);
      curl_easy_setopt(curl.get(), CURLOPT_XFERINFODATA, const_cast<std::atomic<bool> *>(&cancel));

      const CURLcode rc = curl_easy_perform(curl.get());
      if (cancel.load(std::memory_order_relaxed))
        return false;

      long http_status = 0;
      curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &http_status);

      if (rc != CURLE_OK)
      {
        LogFailure("curl_error", static_cast<int>(rc), http_status, -1);
        return false;
      }
      if (http_status < 200 || http_status >= 300)
      {
        LogFailure("http_status", 0, http_status, -1);
        return false;
      }

      const auto parsed = Json::parse(response.data, nullptr, false);
      if (parsed.is_discarded() || !parsed.is_object())
      {
        LogFailure("invalid_json_response", 0, http_status, -1);
        return false;
      }

      const auto api_code = detail::ExtractFeishuApiCode(parsed);
      if (!api_code)
      {
        LogFailure("missing_api_code", 0, http_status, -1);
        return false;
      }
      if (*api_code == 0)
        return true;
      LogFailure("feishu_api_error", 0, http_status, *api_code);
      return false;
    }
    catch (...)
    {
      if (!cancel.load(std::memory_order_relaxed))
        LogFailure("unexpected_error", 0, 0, -1);
      return false;
    }
  }

  void LogFailure(const char *reason, int curl_code, long http_status, int api_code) const noexcept
  {
    try
    {
      std::cerr << "[notify] feishu delivery failed (channel=" << level_label_
                << ", reason=" << reason
                << ", curl_code=" << curl_code
                << ", http_status=" << http_status
                << ", api_code=" << api_code << ")\n";
    }
    catch (...)
    {}
  }

  ChannelConfig config_;
  std::chrono::milliseconds timeout_;
  std::string level_label_;
};
} // namespace

std::unique_ptr<Channel> MakeChannel(const ChannelConfig &config,
                                     std::chrono::milliseconds timeout,
                                     std::string level_label)
{
  if (!config.Enabled())
    return nullptr;
  return std::make_unique<FeishuChannel>(config, timeout, std::move(level_label));
}
} // namespace notify
