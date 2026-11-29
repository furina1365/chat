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
    constexpr int challenge_lifetime_seconds = 300;
    const std::string check_session = R"(
      local stamp=redis.call('GET',KEYS[2])
      if not stamp or redis.call('HGET',KEYS[1],'uid')~=ARGV[1] or
          redis.call('HGET',KEYS[1],'security_stamp')~=stamp then return -1 end
    )";

    Error Failed()
    {
      return {ErrorCode::TurnstileFailed, "人机验证无效或已过期，请重新验证。"};
    }

    Error Unavailable()
    {
      return {ErrorCode::TurnstileUnavailable, "人机验证服务暂不可用，请稍后重试。"};
    }

    Error LoggedOut()
    {
      return {ErrorCode::Unauthenticated, "登录已过期，请重新登录。"};
    }

    Error CredentialRequired()
    {
      return {ErrorCode::ChatCredentialRequired, "请完成人机验证后再生成回复。"};
    }

    Error CredentialUnavailable()
    {
      return {ErrorCode::ChatCredentialUnavailable, "聊天人机验证暂不可用，请稍后重试。"};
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

  Turnstile::Turnstile(db::Redis &redis, const Config &config)
      : redis_(redis), config_(config), challenge_prefix_(config.key_namespace + ":turnstile:"),
        credential_prefix_(config.key_namespace + ":chat-credential:"),
        admission_prefix_(config.key_namespace + ":chat-admission:"), url_(VerificationUrl()) {}

  std::string Turnstile::VerifyToken(const std::string &token, const std::string &action) const
  {
    if (token.empty() || token.size() > max_token_size) throw Failed();
    const auto reply = Siteverify(url_, config_.turnstile, token);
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
    const auto &hostnames = config_.turnstile.expected_hostnames;
    if (reply["action"] != action || std::find(hostnames.begin(), hostnames.end(), hostname) == hostnames.end())
      throw Failed();
    return challenge_prefix_ + crypto::Hash(token);
  }

  void Turnstile::Verify(const std::string &token, const std::string &action) const
  {
    const auto challenge = VerifyToken(token, action);
    // 与 Turnstile 令牌有效期一致，从本次核销起保留 300 秒。
    db::RedisReply consumed;
    try { consumed = db::Command(redis_, {"SET", challenge, "1", "NX", "EX", std::to_string(challenge_lifetime_seconds)}); }
    catch (const db::Error &) { throw Unavailable(); }
    if (consumed.type == db::RedisReply::Type::Nil) throw Failed();
    if (consumed.type != db::RedisReply::Type::String || consumed.text != "OK") throw Unavailable();
  }

  ChatCredential Turnstile::Issue(const AuthContext &context, const std::string &turnstile_token) const
  {
    const auto challenge = VerifyToken(turnstile_token, "chat_credential");
    const auto &chat = config_.turnstile.chat;
    ChatCredential credential{crypto::Random(), chat.credential_ttl, chat.credential_max_generations};
    static const std::string script = check_session + R"(
      if redis.call('EXISTS',KEYS[4])==1 then return -2 end
      if not redis.call('SET',KEYS[3],'1','NX','EX',ARGV[2]) then return 0 end
      redis.call('SET',KEYS[4],ARGV[3],'EX',ARGV[4])
      return 1
    )";
    db::RedisReply issued;
    const auto user = std::to_string(context.user_id);
    try {
      issued = db::Command(redis_, {"EVAL", script, "4", config_.session_namespace + ":" + context.session_id,
          config_.session_namespace + ":user:" + user, challenge, credential_prefix_ + crypto::Hash(credential.token),
          user, std::to_string(challenge_lifetime_seconds), context.session_id + ":" + std::to_string(credential.max_generations),
          std::to_string(credential.lifetime.count())});
    }
    catch (const db::Error &) { throw Unavailable(); }
    if (issued.type != db::RedisReply::Type::Integer) throw Unavailable();
    if (issued.integer == -1) throw LoggedOut();
    if (issued.integer == 0) throw Failed();
    if (issued.integer != 1) throw Unavailable();
    return credential;
  }

  void Turnstile::Authorize(const AuthContext &context, const std::string &token, const ChatAdmission &admission, bool debit) const
  {
    if (token.size() != 64 || token.find_first_not_of("0123456789abcdef") != token.npos) throw CredentialRequired();
    const auto digest = crypto::Hash(token);
    static const std::string script = check_session + R"(
      local value=redis.call('GET',KEYS[3])
      local prefix=ARGV[2]..':'
      if not value or string.sub(value,1,#prefix)~=prefix then return 0 end
      local remaining=tonumber(string.sub(value,#prefix+1))
      if not remaining or remaining<0 then return -3 end
      local previous=redis.call('GET',KEYS[4])
      if previous then
        if string.sub(previous,1,64)~=ARGV[3] then return -2 end
        if remaining>0 or string.sub(previous,66)==ARGV[4] then return 1 end
        return 0
      end
      if remaining==0 then return 0 end
      if ARGV[5]=='1' then
        redis.call('SET',KEYS[4],ARGV[3]..':'..ARGV[4],'EX',ARGV[6])
        redis.call('SET',KEYS[3],prefix..tostring(remaining-1),'KEEPTTL')
      end
      return 1
    )";
    const auto user = std::to_string(context.user_id);
    // Keep the receipt through the rolling quota recovery window and any longer credential lifetime.
    const auto receipt_lifetime = std::max<std::int64_t>(config_.turnstile.chat.credential_ttl.count(), 2 * 24 * 60 * 60);
    const std::vector<std::string> args{"EVAL", script, "4", config_.session_namespace + ":" + context.session_id,
        config_.session_namespace + ":user:" + user, credential_prefix_ + digest,
        AdmissionKey(context.user_id, admission),
        user, context.session_id, admission.action_digest, digest, debit ? "1" : "0", std::to_string(receipt_lifetime)};
    db::RedisReply authorized;
    try {
      try { authorized = db::Command(redis_, args); }
      catch (const db::Error &error)
      {
        if (!debit || error.code != db::ErrorCode::OutcomeUnknown) throw;
        authorized = db::Command(redis_, args);
      }
    }
    catch (const db::Error &) { throw CredentialUnavailable(); }
    if (authorized.type != db::RedisReply::Type::Integer) throw CredentialUnavailable();
    if (authorized.integer == -1) throw LoggedOut();
    if (authorized.integer == -2) throw Error{ErrorCode::Conflict, "同一请求标识不能用于不同的生成操作。"};
    if (authorized.integer == 0) throw CredentialRequired();
    if (authorized.integer != 1) throw CredentialUnavailable();
  }

  std::string Turnstile::AdmissionKey(UserId user, const ChatAdmission &admission) const
  {
    return admission_prefix_ + std::to_string(user) + ":" + std::to_string(admission.conversation_id) + ":" + admission.request_id;
  }

  void Turnstile::RetainAdmission(UserId user, const ChatAdmission &admission, bool retryable) const
  {
    static const std::string script = R"(
      local previous=redis.call('GET',KEYS[1])
      if not previous or string.sub(previous,1,64)~=ARGV[1] then return 0 end
      if ARGV[2]=='1' then redis.call('PERSIST',KEYS[1])
      elseif redis.call('TTL',KEYS[1])==-1 then redis.call('DEL',KEYS[1]) end
      return 1
    )";
    const auto reply = db::Command(redis_, {"EVAL", script, "1", AdmissionKey(user, admission),
        admission.action_digest, retryable ? "1" : "0"});
    if (retryable && (reply.type != db::RedisReply::Type::Integer || reply.integer != 1))
      throw CredentialUnavailable();
  }
}
