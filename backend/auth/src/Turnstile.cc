#include "Turnstile.hpp"
#include "auth/Config.hpp"
#include "auth/Types.hpp"
#include "common/Crypto.hpp"
#include "common/Curl.hpp"
#include "db/src/Support.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace auth::detail
{
  namespace
  {
    using Json = nlohmann::json;
    constexpr std::size_t max_token_size = 2048;
    constexpr std::size_t max_response_size = 16 * 1024;

    Error Failed()
    {
      return {ErrorCode::TurnstileFailed, "人机验证无效或已过期，请重新验证。"};
    }

    Error Unavailable()
    {
      return {ErrorCode::TurnstileUnavailable, "人机验证服务暂不可用，请稍后重试。"};
    }

    std::string VerificationUrl()
    {
#ifdef CHAT_ENABLE_SITEVERIFY_TEST_ENDPOINT
      if (const auto *value = std::getenv("CHAT_TEST_SITEVERIFY_PORT"))
      {
        const auto *end = value + std::strlen(value);
        int port = 0;
        const auto parsed = std::from_chars(value, end, port);
        if (parsed.ec != std::errc() || parsed.ptr != end || port < 1 || port > 65535)
          throw std::invalid_argument("Invalid CHAT_TEST_SITEVERIFY_PORT");
        return "http://127.0.0.1:" + std::to_string(port) + "/turnstile/v0/siteverify";
      }
#endif
      return "https://challenges.cloudflare.com/turnstile/v0/siteverify";
    }

    std::string Escape(CURL *curl, const std::string &value)
    {
      std::unique_ptr<char, decltype(&curl_free)> encoded(curl_easy_escape(curl, value.data(), value.size()), curl_free);
      if (!encoded) throw Unavailable();
      return encoded.get();
    }

    std::size_t ReadResponse(char *data, std::size_t size, std::size_t count, void *opaque) noexcept
    {
      auto &body = *static_cast<std::string *>(opaque);
      if (size == 0 || count > (max_response_size - body.size()) / size) return 0;
      try { body.append(data, size * count); }
      catch (...) { return 0; }
      return size * count;
    }

    Json Siteverify(const std::string &url, const TurnstileConfig &config, const std::string &token)
    {
      transport::InitCurl();
      std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
      if (!curl) throw Unavailable();
      const auto form = "secret=" + Escape(curl.get(), config.secret_key) + "&response=" + Escape(curl.get(), token);
      std::string body;
      const long timeout = config.timeout.count();
      curl_easy_setopt(curl.get(), CURLOPT_URL, url.c_str());
      curl_easy_setopt(curl.get(), CURLOPT_NOSIGNAL, 1L);
      curl_easy_setopt(curl.get(), CURLOPT_TIMEOUT_MS, timeout);
      curl_easy_setopt(curl.get(), CURLOPT_CONNECTTIMEOUT_MS, timeout);
      curl_easy_setopt(curl.get(), CURLOPT_POSTFIELDS, form.c_str());
      curl_easy_setopt(curl.get(), CURLOPT_WRITEFUNCTION, ReadResponse);
      curl_easy_setopt(curl.get(), CURLOPT_WRITEDATA, &body);
#ifdef CHAT_ENABLE_SITEVERIFY_TEST_ENDPOINT
      curl_easy_setopt(curl.get(), CURLOPT_NOPROXY, "127.0.0.1");
#endif
      if (curl_easy_perform(curl.get()) != CURLE_OK) throw Unavailable();
      long status = 0;
      curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
      if (status < 200 || status >= 300) throw Unavailable();
      auto reply = Json::parse(body, nullptr, false);
      if (!reply.is_object() || !reply.contains("success") || !reply["success"].is_boolean()) throw Unavailable();
      return reply;
    }
  }

  Turnstile::Turnstile(db::Redis &redis, const TurnstileConfig &config, const std::string &key_namespace)
      : redis_(redis), config_(config), key_prefix_(key_namespace + ":turnstile:"), url_(VerificationUrl()) {}

  void Turnstile::Verify(const std::string &token, const std::string &action) const
  {
    if (token.empty() || token.size() > max_token_size) throw Failed();
    const auto reply = Siteverify(url_, config_, token);
    if (!reply["success"].get<bool>())
    {
      if (const auto errors = reply.find("error-codes"); errors != reply.end())
      {
        if (!errors->is_array()) throw Unavailable();
        for (const auto &error : *errors)
        {
          if (!error.is_string() || error == "internal-error" || error == "invalid-input-secret" ||
              error == "missing-input-secret" || error == "bad-request") throw Unavailable();
        }
      }
      throw Failed();
    }
    if (!reply.contains("hostname") || !reply["hostname"].is_string() ||
        !reply.contains("action") || !reply["action"].is_string()) throw Unavailable();
    const auto &hostname = reply["hostname"].get_ref<const std::string &>();
    const auto &hostnames = config_.expected_hostnames;
    if (reply["action"] != action || std::find(hostnames.begin(), hostnames.end(), hostname) == hostnames.end())
      throw Failed();

    // 与 Turnstile 令牌有效期一致，从本次核销起保留 300 秒。
    db::RedisReply consumed;
    try { consumed = db::Command(redis_, {"SET", key_prefix_ + crypto::Hash(token), "1", "NX", "EX", "300"}); }
    catch (const db::Error &) { throw Unavailable(); }
    if (consumed.type == db::RedisReply::Type::Nil) throw Failed();
    if (consumed.type != db::RedisReply::Type::String || consumed.text != "OK") throw Unavailable();
  }
}
