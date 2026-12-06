#include "ServerConfig.hpp"
#include "library/ShareAddress.hpp"
#include <curl/curl.h>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <memory>
#include <regex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace
{
using Json = nlohmann::json;

void CheckFields(const Json &object, const std::string &name,
                 std::initializer_list<const char *> fields)
{
  if (!object.is_object())
    throw std::runtime_error(name + " must be a JSON object");
  for (const auto &entry : object.items())
    if (std::find(fields.begin(), fields.end(), entry.key()) == fields.end())
      throw std::runtime_error("Unknown configuration field: " +
                               (name.empty() ? entry.key() : name + "." + entry.key()));
}

int ReadNumber(const Json &object, const char *key, int fallback, int minimum,
               const std::string &prefix = "", int maximum = std::numeric_limits<int>::max())
{
  if (!object.contains(key))
    return fallback;
  const auto &value = object.at(key);
  if (!value.is_number_integer() || value < minimum || value > maximum)
    throw std::runtime_error(prefix + key + " must be an integer between " + std::to_string(minimum) +
                             " and " + std::to_string(maximum));
  return value.get<int>();
}

std::string ReadString(const Json &object, const char *key, const std::string &fallback,
                       const std::string &prefix, bool allow_empty = false)
{
  if (!object.contains(key))
    return fallback;
  const auto &value = object.at(key);
  if (!value.is_string() || (!allow_empty && value.get_ref<const std::string &>().empty()))
    throw std::runtime_error(prefix + key + (allow_empty ? " must be a string" : " must be a non-empty string"));
  return value.get<std::string>();
}

bool ReadBool(const Json &object, const char *key, bool fallback, const std::string &prefix)
{
  if (!object.contains(key)) return fallback;
  if (!object.at(key).is_boolean()) throw std::runtime_error(prefix + key + " must be a boolean");
  return object.at(key).get<bool>();
}

void LoadServer(const Json &object, ServerConfig &config)
{
  CheckFields(object, "server", {"host", "port", "enable_test_routes", "io_threads", "worker_threads",
      "business_threads", "business_queue_size", "model_queue_size", "generation_lease_ms",
      "personal_token_quota", "site_token_quota"});
  config.host = ReadString(object, "host", config.host, "server.");
  config.port = static_cast<std::uint16_t>(ReadNumber(object, "port", config.port, 1, "server.", 65535));
  config.enable_test_routes = ReadBool(object, "enable_test_routes", config.enable_test_routes, "server.");
  config.io_threads = ReadNumber(object, "io_threads", config.io_threads, 0, "server.");
  config.worker_threads = ReadNumber(object, "worker_threads", config.worker_threads, 1, "server.");
  config.business_threads = ReadNumber(object, "business_threads", config.business_threads, 1, "server.", 128);
  config.business_queue_size = ReadNumber(object, "business_queue_size", config.business_queue_size, 1, "server.", 4096);
  config.model_queue_size = ReadNumber(object, "model_queue_size", config.model_queue_size, 1, "server.", 4096);
  config.generation_lease = std::chrono::milliseconds(
      ReadNumber(object, "generation_lease_ms", static_cast<int>(config.generation_lease.count()), 1000, "server."));
  config.personal_token_quota = ReadNumber(object, "personal_token_quota", config.personal_token_quota, 1, "server.");
  config.site_token_quota = ReadNumber(object, "site_token_quota", config.site_token_quota, 1, "server.");
}

void LoadLibrary(const Json &object, library::Config &config)
{
  CheckFields(object, "library", {"account_quota_mib", "site_quota_mib", "retention_seconds",
                                  "share_ttl_seconds", "share_base_url", "storage_dir"});
  config.account_quota_mib = ReadNumber(object, "account_quota_mib", config.account_quota_mib, 1, "library.");
  config.site_quota_mib = ReadNumber(object, "site_quota_mib", config.site_quota_mib, 1, "library.");
  if (object.contains("retention_seconds"))
  {
    config.retention = std::chrono::seconds(ReadNumber(object, "retention_seconds", 0, 0, "library."));
    config.legacy_retention = config.retention;
  }
  config.share_ttl = std::chrono::seconds(
      ReadNumber(object, "share_ttl_seconds", config.share_ttl.count(), 1, "library."));
  config.storage_dir = ReadString(object, "storage_dir", config.storage_dir, "library.");
  if (config.storage_dir.find('\0') != std::string::npos)
    throw std::runtime_error("library.storage_dir must be a valid filesystem path");
  config.share_base_url = library::ParseShareBaseUrl(ReadString(object, "share_base_url", "", "library.", true));
}

void LoadTurnstile(const Json &object, auth::TurnstileConfig &config)
{
  const std::string prefix = "auth.turnstile.";
  CheckFields(object, "auth.turnstile", {"enabled", "site_key", "secret_key", "expected_hostnames", "timeout_ms", "chat"});
  if (object.contains("chat"))
  {
    const auto &chat = object.at("chat");
    const auto chat_prefix = prefix + "chat.";
    if (chat.contains("enabled"))
      throw std::runtime_error("Remove auth.turnstile.chat.enabled and set auth.turnstile.enabled to control Turnstile for registration, user login, admin login, and chat generation");
    CheckFields(chat, prefix + "chat", {"credential_ttl_seconds", "credential_max_generations"});
    config.chat.credential_ttl = std::chrono::seconds(
        ReadNumber(chat, "credential_ttl_seconds", config.chat.credential_ttl.count(), 1, chat_prefix));
    config.chat.credential_max_generations =
        ReadNumber(chat, "credential_max_generations", config.chat.credential_max_generations, 1, chat_prefix);
  }
  config.enabled = ReadBool(object, "enabled", config.enabled, prefix);
  config.site_key = ReadString(object, "site_key", config.site_key, prefix, true);
  config.secret_key = ReadString(object, "secret_key", config.secret_key, prefix, true);
  config.timeout = std::chrono::milliseconds(ReadNumber(object, "timeout_ms", config.timeout.count(), 1000, prefix, 30000));

  if (object.contains("expected_hostnames"))
  {
    const auto &hostnames = object.at("expected_hostnames");
    if (!hostnames.is_array()) throw std::runtime_error(prefix + "expected_hostnames must be an array");
    static const std::regex hostname_format(R"(([a-z0-9]([a-z0-9-]{0,61}[a-z0-9])?\.)+[a-z0-9]([a-z0-9-]{0,61}[a-z0-9])?)");
    for (const auto &entry : hostnames)
    {
      if (!entry.is_string()) throw std::runtime_error(prefix + "expected_hostnames must contain domain names");
      auto hostname = entry.get<std::string>();
      if (hostname.size() > 253 || !std::regex_match(hostname, hostname_format) ||
          hostname.find_first_not_of("0123456789.") == hostname.npos ||
          (hostname.size() >= 10 && hostname.compare(hostname.size() - 10, 10, ".localhost") == 0))
        throw std::runtime_error(prefix + "expected_hostnames must contain exact lower-case domain names");
      config.expected_hostnames.push_back(std::move(hostname));
    }
  }

  if (!config.enabled) return;
  constexpr auto key_characters = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
  if (config.site_key.empty() || config.site_key.size() > 2048 || config.site_key.find_first_not_of(key_characters) != config.site_key.npos)
    throw std::runtime_error(prefix + "site_key must be a Turnstile site key");
  if (config.secret_key.empty() || config.secret_key.size() > 2048 || config.secret_key.find_first_not_of(key_characters) != config.secret_key.npos)
    throw std::runtime_error(prefix + "secret_key must be a Turnstile secret key");
  if (config.expected_hostnames.empty()) throw std::runtime_error(prefix + "expected_hostnames must be non-empty when enabled");
}

void LoadAuth(const Json &object, ServerConfig &config)
{
  CheckFields(object, "auth", {"registration_enabled", "admin_password_hash", "min_password_length", "max_password_length",
      "key_namespace", "login_attempts", "login_window_seconds", "operation_attempts", "operation_window_seconds", "password_verification_seconds",
      "session_namespace", "session_idle_seconds", "cookie_name", "secure_cookie", "allowed_origins", "turnstile"});
  auto &auth = config.auth;
  auth.admin_password_hash = ReadString(object, "admin_password_hash", auth.admin_password_hash, "auth.", true);
  auth.registration_enabled = ReadBool(object, "registration_enabled", auth.registration_enabled, "auth.");
  if (object.contains("turnstile")) LoadTurnstile(object.at("turnstile"), auth.turnstile);
  auth.min_password_length = ReadNumber(object, "min_password_length", auth.min_password_length, 8, "auth.", 128);
  auth.max_password_length = ReadNumber(object, "max_password_length", auth.max_password_length, auth.min_password_length, "auth.", 128);
  auth.key_namespace = ReadString(object, "key_namespace", auth.key_namespace, "auth.");
  auth.login_attempts = ReadNumber(object, "login_attempts", auth.login_attempts, 1, "auth.");
  auth.login_window = std::chrono::seconds(ReadNumber(object, "login_window_seconds", auth.login_window.count(), 1, "auth."));
  auth.operation_attempts = ReadNumber(object, "operation_attempts", auth.operation_attempts, 1, "auth.");
  auth.operation_window = std::chrono::seconds(ReadNumber(object, "operation_window_seconds", auth.operation_window.count(), 1, "auth."));
  auth.password_verification_timeout = std::chrono::seconds(ReadNumber(object, "password_verification_seconds", auth.password_verification_timeout.count(), 1, "auth.", 3600));
  auth.session_namespace = ReadString(object, "session_namespace", auth.session_namespace, "auth.");
  auth.session_idle_timeout = std::chrono::seconds(ReadNumber(object, "session_idle_seconds", auth.session_idle_timeout.count(), 1, "auth."));
  config.cookie_name = ReadString(object, "cookie_name", config.cookie_name, "auth.");
  if (config.cookie_name.size() > 64 || config.cookie_name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != config.cookie_name.npos)
    throw std::runtime_error("Invalid auth.cookie_name");
  config.secure_cookie = ReadBool(object, "secure_cookie", config.secure_cookie, "auth.");
  if (object.contains("allowed_origins"))
  {
    if (!object["allowed_origins"].is_array()) throw std::runtime_error("auth.allowed_origins must be an array");
    for (const auto &entry : object["allowed_origins"])
    {
      if (!entry.is_string()) throw std::runtime_error("auth.allowed_origins must be an array of origin strings");
      auto value = entry.get<std::string>();
      auto prefix = value.rfind("https://", 0) == 0 ? 8 : value.rfind("http://", 0) == 0 ? 7 : 0;
      if (!prefix || value.size() <= static_cast<std::size_t>(prefix) || value.find_first_of("/\r\n*?#@ ", prefix) != value.npos)
        throw std::runtime_error("auth.allowed_origins must contain full HTTP(S) origins without paths");
      config.allowed_origins.push_back(value);
    }
  }
}

void LoadEmail(const Json &object, auth::Config &config)
{
  CheckFields(object, "email", {"key_namespace", "code_timeout_seconds", "resend_interval_seconds", "max_code_attempts", "smtp"});
  config.email_namespace = ReadString(object, "key_namespace", config.email_namespace, "email.");
  config.code_timeout = std::chrono::seconds(ReadNumber(object, "code_timeout_seconds", config.code_timeout.count(), 1, "email."));
  config.resend_interval = std::chrono::seconds(ReadNumber(object, "resend_interval_seconds", config.resend_interval.count(), 1, "email."));
  config.max_code_attempts = ReadNumber(object, "max_code_attempts", config.max_code_attempts, 1, "email.", 20);
  if (!object.contains("smtp")) return;
  const auto &smtp = object["smtp"];
  CheckFields(smtp, "email.smtp", {"host", "port", "security", "username", "password", "from_address", "from_name", "ca_file", "timeout_ms"});
  config.smtp.host = ReadString(smtp, "host", config.smtp.host, "email.smtp.", true);
  config.smtp.port = ReadNumber(smtp, "port", config.smtp.port, 1, "email.smtp.", 65535);
  auto security = ReadString(smtp, "security", "tls", "email.smtp.");
  if (security != "tls" && security != "starttls") throw std::runtime_error("email.smtp.security must be tls or starttls");
  config.smtp.security = security == "tls" ? auth::SmtpSecurity::Tls : auth::SmtpSecurity::StartTls;
  config.smtp.username = ReadString(smtp, "username", config.smtp.username, "email.smtp.", true);
  config.smtp.password = ReadString(smtp, "password", config.smtp.password, "email.smtp.", true);
  config.smtp.from_address = ReadString(smtp, "from_address", config.smtp.from_address, "email.smtp.", true);
  config.smtp.from_name = ReadString(smtp, "from_name", config.smtp.from_name, "email.smtp.", true);
  config.smtp.ca_file = ReadString(smtp, "ca_file", config.smtp.ca_file, "email.smtp.", true);
  config.smtp.timeout = std::chrono::milliseconds(ReadNumber(smtp, "timeout_ms", config.smtp.timeout.count(), 1, "email.smtp.", 60000));
}

void LoadMySql(const Json &object, db::MySqlConfig &config)
{
  CheckFields(object, "mysql", {"host", "port", "database", "username", "password",
                               "pool_size", "acquire_timeout_ms", "connect_timeout_seconds",
                               "io_timeout_seconds", "idle_timeout_seconds"});
  config.host = ReadString(object, "host", config.host, "mysql.");
  config.port = static_cast<std::uint16_t>(ReadNumber(object, "port", config.port, 1, "mysql.", 65535));
  config.database = ReadString(object, "database", config.database, "mysql.");
  config.username = ReadString(object, "username", config.username, "mysql.");
  config.password = ReadString(object, "password", config.password, "mysql.", true);
  config.pool_size = ReadNumber(object, "pool_size", static_cast<int>(config.pool_size), 1, "mysql.");
  config.acquire_timeout = std::chrono::milliseconds(ReadNumber(
      object, "acquire_timeout_ms", static_cast<int>(config.acquire_timeout.count()), 1, "mysql."));
  config.connect_timeout = std::chrono::seconds(ReadNumber(
      object, "connect_timeout_seconds", static_cast<int>(config.connect_timeout.count()), 1, "mysql."));
  config.io_timeout = std::chrono::seconds(ReadNumber(
      object, "io_timeout_seconds", static_cast<int>(config.io_timeout.count()), 1, "mysql."));
  config.idle_timeout = std::chrono::seconds(ReadNumber(
      object, "idle_timeout_seconds", static_cast<int>(config.idle_timeout.count()), 0, "mysql."));
}

void LoadRedis(const Json &object, db::RedisConfig &config)
{
  CheckFields(object, "redis", {"host", "port", "username", "password", "database",
                               "pool_size", "acquire_timeout_ms", "connect_timeout_ms", "io_timeout_ms"});
  config.host = ReadString(object, "host", config.host, "redis.");
  config.port = static_cast<std::uint16_t>(ReadNumber(object, "port", config.port, 1, "redis.", 65535));
  config.username = ReadString(object, "username", config.username, "redis.", true);
  config.password = ReadString(object, "password", config.password, "redis.", true);
  config.database = ReadNumber(object, "database", config.database, 0, "redis.");
  config.pool_size = ReadNumber(object, "pool_size", static_cast<int>(config.pool_size), 1, "redis.");
  config.acquire_timeout = std::chrono::milliseconds(ReadNumber(
      object, "acquire_timeout_ms", static_cast<int>(config.acquire_timeout.count()), 1, "redis."));
  config.connect_timeout = std::chrono::milliseconds(ReadNumber(
      object, "connect_timeout_ms", static_cast<int>(config.connect_timeout.count()), 1, "redis."));
  config.io_timeout = std::chrono::milliseconds(ReadNumber(
      object, "io_timeout_ms", static_cast<int>(config.io_timeout.count()), 1, "redis."));
}

bool HasControlChars(const std::string &value)
{
  for (unsigned char ch : value)
    if (ch < 0x20 || ch == 0x7f)
      return true;
  return false;
}

void ValidateWebhookUrl(const std::string &url, const std::string &field)
{
  if (HasControlChars(url))
    throw std::runtime_error(field + " must not contain control characters");
  auto handle = std::unique_ptr<CURLU, decltype(&curl_url_cleanup)>(curl_url(), curl_url_cleanup);
  if (!handle || curl_url_set(handle.get(), CURLUPART_URL, url.c_str(), 0) != CURLUE_OK)
    throw std::runtime_error(field + " must be a valid HTTP(S) URL");
  char *scheme = nullptr;
  if (curl_url_get(handle.get(), CURLUPART_SCHEME, &scheme, 0) != CURLUE_OK)
    throw std::runtime_error(field + " is missing a URL scheme");
  std::string protocol(scheme);
  curl_free(scheme);
  if (protocol != "http" && protocol != "https")
    throw std::runtime_error(field + " only supports http and https URLs");
  char *host = nullptr;
  auto host_code = curl_url_get(handle.get(), CURLUPART_HOST, &host, 0);
  const bool empty_host = host_code != CURLUE_OK || !host || host[0] == '\0';
  curl_free(host);
  if (empty_host)
    throw std::runtime_error(field + " must include a host");
  for (auto part : {CURLUPART_USER, CURLUPART_PASSWORD, CURLUPART_FRAGMENT})
  {
    char *text = nullptr;
    auto code = curl_url_get(handle.get(), part, &text, 0);
    curl_free(text);
    if (code == CURLUE_OK)
      throw std::runtime_error(field + " must not contain embedded credentials or a fragment");
  }
}

void LoadNotificationChannel(const Json &object, notify::ChannelConfig &config, const std::string &name)
{
  const std::string prefix = name + ".";
  CheckFields(object, name, {"type", "webhook_url", "secret"});
  config.type = ReadString(object, "type", config.type, prefix);
  if (config.type != "feishu")
    throw std::runtime_error(prefix + "type must be feishu");
  config.webhook_url = ReadString(object, "webhook_url", config.webhook_url, prefix, true);
  if (!config.webhook_url.empty())
    ValidateWebhookUrl(config.webhook_url, prefix + "webhook_url");
  config.secret = ReadString(object, "secret", config.secret, prefix, true);
  if (HasControlChars(config.secret))
    throw std::runtime_error(prefix + "secret must not contain control characters");
}

void LoadNotifications(const Json &object, notify::Config &config)
{
  const std::string prefix = "notifications.";
  CheckFields(object, "notifications", {"instance", "timeout_ms", "queue_size",
      "critical_cooldown_seconds", "warning_cooldown_seconds", "summary_interval_seconds",
      "summary_send_when_empty", "channels"});
  config.instance = ReadString(object, "instance", config.instance, prefix, true);
  if (config.instance.size() > 128 || HasControlChars(config.instance))
    throw std::runtime_error(prefix + "instance must be at most 128 printable characters");
  config.timeout = std::chrono::milliseconds(
      ReadNumber(object, "timeout_ms", static_cast<int>(config.timeout.count()), 500, prefix, 30000));
  config.queue_size = ReadNumber(object, "queue_size", config.queue_size, 16, prefix, 4096);
  config.critical_cooldown = std::chrono::seconds(
      ReadNumber(object, "critical_cooldown_seconds", static_cast<int>(config.critical_cooldown.count()), 0, prefix, 86400));
  config.warning_cooldown = std::chrono::seconds(
      ReadNumber(object, "warning_cooldown_seconds", static_cast<int>(config.warning_cooldown.count()), 0, prefix, 86400));
  config.summary_interval = std::chrono::seconds(
      ReadNumber(object, "summary_interval_seconds", static_cast<int>(config.summary_interval.count()), 1, prefix, 86400));
  config.summary_send_when_empty = ReadBool(object, "summary_send_when_empty", config.summary_send_when_empty, prefix);
  if (object.contains("channels"))
  {
    const auto &channels = object.at("channels");
    CheckFields(channels, "notifications.channels", {"critical", "warning", "summary"});
    if (channels.contains("critical"))
      LoadNotificationChannel(channels.at("critical"), config.channels.critical, "notifications.channels.critical");
    if (channels.contains("warning"))
      LoadNotificationChannel(channels.at("warning"), config.channels.warning, "notifications.channels.warning");
    if (channels.contains("summary"))
      LoadNotificationChannel(channels.at("summary"), config.channels.summary, "notifications.channels.summary");
  }
}
} // namespace

ServerConfig LoadServerConfig(const char *path)
{
  try
  {
    std::ifstream input(path);
    if (!input)
      throw std::runtime_error("Failed to open configuration file");
    std::vector<std::set<std::string>> keys;
    auto root = Json::parse(input, [&keys](int depth, Json::parse_event_t event, Json &value)
    {
      (void)depth;
      if (event == Json::parse_event_t::object_start)
        keys.emplace_back();
      else if (event == Json::parse_event_t::object_end)
        keys.pop_back();
      else if (event == Json::parse_event_t::key &&
               !keys.back().insert(value.get<std::string>()).second)
        throw std::runtime_error("Duplicate configuration field: " + value.get<std::string>());
      return true;
    });
    CheckFields(root, "", {"server", "mysql", "redis", "auth", "email", "library", "models", "docker", "notifications"});

    if (root.contains("docker"))
    {
      CheckFields(root["docker"], "docker", {"mysql_root_password"});
      ReadString(root["docker"], "mysql_root_password", "", "docker.", true);
    }
    if (root.contains("models") && !root["models"].is_array())
      throw std::runtime_error("models must be an array");

    ServerConfig config;
    if (root.contains("server"))
      LoadServer(root.at("server"), config);
    if (root.contains("mysql"))
      LoadMySql(root.at("mysql"), config.mysql);
    if (root.contains("redis"))
      LoadRedis(root.at("redis"), config.redis);
    if (root.contains("auth")) LoadAuth(root.at("auth"), config);
    if (root.contains("email")) LoadEmail(root.at("email"), config.auth);
    if (root.contains("library")) LoadLibrary(root.at("library"), config.library);
    if (root.contains("notifications")) LoadNotifications(root.at("notifications"), config.notifications);
    return config;
  }
  catch (const Json::parse_error &)
  {
    throw std::runtime_error(std::string(path) + ": configuration is not valid JSON");
  }
  catch (const std::exception &error)
  {
    throw std::runtime_error(std::string(path) + ": " + error.what());
  }
}
