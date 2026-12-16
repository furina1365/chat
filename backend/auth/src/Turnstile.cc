#include "Turnstile.hpp"
#include "Siteverify.hpp"
#include "ChatGrant.hpp"
#include "auth/Config.hpp"
#include "auth/Types.hpp"
#include "common/Crypto.hpp"
#include "common/Curl.hpp"
#include "db/Redis.hpp"
#include "db/Support.hpp"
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
      local time=redis.call('TIME')
      local now=tonumber(time[1])*1000+math.floor(tonumber(time[2])/1000)
    )";

    Error Failed()
    {
      return {ErrorCode::TurnstileFailed, "人机验证无效或已过期，请重新验证。"};
    }

    Error Unavailable(notify::SourceLocation location)
    {
      return {ErrorCode::TurnstileUnavailable, "人机验证服务暂不可用，请稍后重试。",
              std::nullopt, location, notify::ErrorOrigin::Turnstile};
    }

    Error UnavailableFromDb(const db::Error &error, notify::SourceLocation fallback)
    {
      return {ErrorCode::TurnstileUnavailable, "人机验证服务暂不可用，请稍后重试。",
              std::nullopt, error.location.Empty() ? fallback : error.location,
              error.origin == notify::ErrorOrigin::None ? notify::ErrorOrigin::Redis : error.origin,
              db::FormatDbCode(error), error.sql_state};
    }

    Error UnavailableRedis(notify::SourceLocation location)
    {
      return {ErrorCode::TurnstileUnavailable, "人机验证服务暂不可用，请稍后重试。",
              std::nullopt, location, notify::ErrorOrigin::Redis};
    }

    Error LoggedOut()
    {
      return {ErrorCode::Unauthenticated, "登录已过期，请重新登录。"};
    }

    Error CredentialRequired()
    {
      return {ErrorCode::ChatCredentialRequired, "请完成人机验证后再生成回复。"};
    }

    Error CredentialUnavailable(notify::SourceLocation location)
    {
      return {ErrorCode::ChatCredentialUnavailable, "聊天人机验证暂不可用，请稍后重试。",
              std::nullopt, location, notify::ErrorOrigin::Redis};
    }

    Error CredentialUnavailableFromDb(const db::Error &error, notify::SourceLocation fallback)
    {
      return {ErrorCode::ChatCredentialUnavailable, "聊天人机验证暂不可用，请稍后重试。",
              std::nullopt, error.location.Empty() ? fallback : error.location,
              error.origin == notify::ErrorOrigin::None ? notify::ErrorOrigin::Redis : error.origin,
              db::FormatDbCode(error), error.sql_state};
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
      if (!encoded) throw Unavailable(CHAT_NOTIFY_LOC);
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
  }

  std::string Siteverify(const std::string &url, const TurnstileConfig &config, const std::string &token)
  {
    transport::InitCurl();
    std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> curl(curl_easy_init(), curl_easy_cleanup);
    if (!curl) throw Unavailable(CHAT_NOTIFY_LOC);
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
    if (curl_easy_perform(curl.get()) != CURLE_OK) throw Unavailable(CHAT_NOTIFY_LOC);
    long status = 0;
    curl_easy_getinfo(curl.get(), CURLINFO_RESPONSE_CODE, &status);
    if (status < 200 || status >= 300) throw Unavailable(CHAT_NOTIFY_LOC);
    return body;
  }

  Turnstile::Turnstile(db::Redis &redis, const Config &config)
      : redis_(redis), config_(config), challenge_prefix_(config.key_namespace + ":turnstile:"),
        admission_prefix_(config.key_namespace + ":chat-admission:"), url_(VerificationUrl()) {}

  void ValidateSiteverifyToken(const std::string &token)
  {
    if (token.empty() || token.size() > max_token_size) throw Failed();
  }

  void ValidateSiteverifyResponse(const std::string &body, const std::string &action,
                                  const std::vector<std::string> &hostnames)
  {
    auto reply = Json::parse(body, nullptr, false);
    if (!reply.is_object() || !reply.contains("success") || !reply["success"].is_boolean()) throw Unavailable(CHAT_NOTIFY_LOC);
    if (!reply["success"].get<bool>())
    {
      if (const auto errors = reply.find("error-codes"); errors != reply.end())
      {
        if (!errors->is_array()) throw Unavailable(CHAT_NOTIFY_LOC);
        for (const auto &error : *errors)
        {
          if (!error.is_string() || error == "internal-error" || error == "invalid-input-secret" ||
              error == "missing-input-secret" || error == "bad-request") throw Unavailable(CHAT_NOTIFY_LOC);
        }
      }
      throw Failed();
    }
    if (!reply.contains("hostname") || !reply["hostname"].is_string() ||
        !reply.contains("action") || !reply["action"].is_string()) throw Unavailable(CHAT_NOTIFY_LOC);
    const auto &hostname = reply["hostname"].get_ref<const std::string &>();
    if (reply["action"] != action || std::find(hostnames.begin(), hostnames.end(), hostname) == hostnames.end())
      throw Failed();
  }

  std::string Turnstile::VerifyToken(const std::string &token, const std::string &action) const
  {
    ValidateSiteverifyToken(token);
    const auto &config = config_.turnstile;
    ValidateSiteverifyResponse(Siteverify(url_, config, token), action, config.expected_hostnames);
    return challenge_prefix_ + crypto::Hash(token);
  }

  void ValidateChallengeConsumption(const db::RedisReply &reply, notify::SourceLocation location)
  {
    if (reply.type == db::RedisReply::Type::Nil) throw Failed();
    if (reply.type != db::RedisReply::Type::String || reply.text != "OK") throw UnavailableRedis(location);
  }

  void Turnstile::Verify(const std::string &token, const std::string &action) const
  {
    const auto challenge = VerifyToken(token, action);
    // 与 Turnstile 令牌有效期一致，从本次核销起保留 300 秒。
    db::RedisReply consumed;
    try { consumed = db::Command(redis_, {"SET", challenge, "1", "NX", "EX", std::to_string(challenge_lifetime_seconds)}); }
    catch (const db::Error &error) { throw UnavailableFromDb(error, CHAT_NOTIFY_LOC); }
    ValidateChallengeConsumption(consumed, CHAT_NOTIFY_LOC);
  }

  ChatCredential DecodeIssuedCredential(const db::RedisReply &issued)
  {
    if (issued.type == db::RedisReply::Type::Integer)
    {
      if (issued.integer == -1) throw LoggedOut();
      if (issued.integer == 0) throw Failed();
    }
    using Type = db::RedisReply::Type;
    if (issued.type != Type::Array || issued.elements.size() != 2 ||
        issued.elements[0].type != Type::Integer || issued.elements[1].type != Type::Integer) throw UnavailableRedis(CHAT_NOTIFY_LOC);
    return {std::chrono::seconds(issued.elements[0].integer), static_cast<int>(issued.elements[1].integer)};
  }

  void CheckChatAuthorization(const db::RedisReply &authorized)
  {
    if (authorized.type != db::RedisReply::Type::Integer) throw CredentialUnavailable(CHAT_NOTIFY_LOC);
    if (authorized.integer == -1) throw LoggedOut();
    if (authorized.integer == -2) throw Error{ErrorCode::Conflict, "同一请求标识不能用于不同的生成操作。"};
    if (authorized.integer == 0) throw CredentialRequired();
    if (authorized.integer != 1) throw CredentialUnavailable(CHAT_NOTIFY_LOC);
  }

  ChatCredentialStatus Turnstile::CredentialStatus(const AuthContext &context) const
  {
    static const std::string script = check_session + R"(
      local grant,expires,remaining=unpack(redis.call('HMGET',KEYS[1],'chat_grant','chat_expires','chat_remaining'))
      if not grant then return {0,0} end
      expires,remaining=tonumber(expires),tonumber(remaining)
      if not expires then return -3 end
      if expires<=now then return {0,0} end
      if not remaining or remaining<0 then return -3 end
      if remaining==0 then return {0,0} end
      return {expires-now,remaining}
    )";
    db::RedisReply reply;
    const auto user = std::to_string(context.user_id);
    try {
      reply = db::Command(redis_, {"EVAL", script, "2", config_.session_namespace + ":" + context.session_id,
          config_.session_namespace + ":user:" + user, user});
    }
    catch (const db::Error &error) { throw CredentialUnavailableFromDb(error, CHAT_NOTIFY_LOC); }
    using Type = db::RedisReply::Type;
    if (reply.type == Type::Integer && reply.integer == -1) throw LoggedOut();
    if (reply.type != Type::Array || reply.elements.size() != 2 ||
        reply.elements[0].type != Type::Integer || reply.elements[1].type != Type::Integer)
      throw CredentialUnavailable(CHAT_NOTIFY_LOC);
    return {true, std::chrono::milliseconds(reply.elements[0].integer), static_cast<int>(reply.elements[1].integer)};
  }

  ChatCredential Turnstile::Issue(const AuthContext &context, const std::string &turnstile_token) const
  {
    const auto challenge = VerifyToken(turnstile_token, "chat_credential");
    const auto &chat = config_.turnstile.chat;
    static const std::string script = check_session + write_chat_grant + R"(
      if not redis.call('SET',KEYS[3],'1','NX','EX',ARGV[2]) then return 0 end
      local expires,remaining,maximum=unpack(redis.call('HMGET',KEYS[1],'chat_expires','chat_remaining','chat_max_generations'))
      expires,remaining=tonumber(expires),tonumber(remaining)
      if expires and expires>now and remaining and remaining>0 then
        return {math.ceil((expires-now)/1000),tonumber(maximum)}
      end
      write_chat_grant(KEYS[1],ARGV[3],now+tonumber(ARGV[4])*1000,ARGV[5])
      return {tonumber(ARGV[4]),tonumber(ARGV[5])}
    )";
    db::RedisReply issued;
    const auto user = std::to_string(context.user_id);
    try {
      issued = db::Command(redis_, {"EVAL", script, "3", config_.session_namespace + ":" + context.session_id,
          config_.session_namespace + ":user:" + user, challenge, user, std::to_string(challenge_lifetime_seconds),
          crypto::Random(), std::to_string(chat.credential_ttl.count()), std::to_string(chat.credential_max_generations)});
    }
    catch (const db::Error &error) { throw UnavailableFromDb(error, CHAT_NOTIFY_LOC); }
    return DecodeIssuedCredential(issued);
  }

  void Turnstile::Authorize(const AuthContext &context, const ChatAdmission &admission, bool debit) const
  {
    static const std::string script = check_session + R"(
      local grant,expires,remaining=unpack(redis.call('HMGET',KEYS[1],'chat_grant','chat_expires','chat_remaining'))
      if not grant then return 0 end
      expires,remaining=tonumber(expires),tonumber(remaining)
      if not expires then return -3 end
      if expires<=now then return 0 end
      if not remaining or remaining<0 then return -3 end
      local previous=redis.call('GET',KEYS[3])
      if previous then
        if string.sub(previous,1,64)~=ARGV[2] then return -2 end
        if remaining>0 or string.sub(previous,66)==grant then return 1 end
        return 0
      end
      if remaining==0 then return 0 end
      if ARGV[3]=='1' then
        redis.call('SET',KEYS[3],ARGV[2]..':'..grant,'EX',ARGV[4])
        redis.call('HINCRBY',KEYS[1],'chat_remaining',-1)
      end
      return 1
    )";
    const auto user = std::to_string(context.user_id);
    // The SQL rollback records a paid continuation. The receipt also identifies its original grant.
    const auto receipt_lifetime = std::max<std::int64_t>(config_.turnstile.chat.credential_ttl.count(), 2 * 24 * 60 * 60);
    const std::vector<std::string> args{"EVAL", script, "3", config_.session_namespace + ":" + context.session_id,
        config_.session_namespace + ":user:" + user, AdmissionKey(context.user_id, admission), user, admission.action_digest,
        debit && !admission.already_admitted ? "1" : "0", std::to_string(receipt_lifetime)};
    db::RedisReply authorized;
    try {
      try { authorized = db::Command(redis_, args); }
      catch (const db::Error &error)
      {
        if (!debit || admission.already_admitted || error.code != db::ErrorCode::OutcomeUnknown) throw;
        authorized = db::Command(redis_, args);
      }
    }
    catch (const db::Error &error) { throw CredentialUnavailableFromDb(error, CHAT_NOTIFY_LOC); }
    CheckChatAuthorization(authorized);
  }

  std::string Turnstile::AdmissionKey(UserId user, const ChatAdmission &admission) const
  {
    return admission_prefix_ + std::to_string(user) + ":" + std::to_string(admission.conversation_id) + ":" + admission.request_id;
  }

}
