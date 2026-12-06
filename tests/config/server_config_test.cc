#include "ServerConfig.hpp"
#include "support/curl_call_fault.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>

namespace
{
class ServerConfigTest : public testing::Test
{
protected:
  void SetUp() override
  {
    auto location = (std::filesystem::temp_directory_path() / "chat-config-XXXXXX").string();
    ASSERT_NE(mkdtemp(location.data()), nullptr);
    directory_ = location;
  }

  void TearDown() override
  {
    if (!directory_.empty())
    {
      std::error_code error;
      std::filesystem::remove_all(directory_, error);
      EXPECT_FALSE(error) << error.message();
    }
  }

  ServerConfig Read(std::string_view text)
  {
    const auto path = directory_ / "config.json";
    std::ofstream file(path);
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file << text;
    file.close();
    return LoadServerConfig(path.c_str());
  }

  void ExpectRejected(std::string_view text, std::string_view hint, std::string_view secret = {})
  {
    SCOPED_TRACE(hint);
    try
    {
      Read(text);
      ADD_FAILURE() << "accepted invalid configuration";
    }
    catch (const std::runtime_error &error)
    {
      const std::string_view diagnostic(error.what());
      EXPECT_NE(diagnostic.find("config.json"), std::string_view::npos) << diagnostic;
      EXPECT_NE(diagnostic.find(hint), std::string_view::npos) << diagnostic;
      if (!secret.empty())
      {
        EXPECT_EQ(diagnostic.find(secret), std::string_view::npos);
      }
    }
  }

  std::filesystem::path directory_;
};

TEST_F(ServerConfigTest, UsesLocalAndSecureDefaultsWithoutConfigurationOverrides)
{
  const auto config = Read("{}");
  EXPECT_EQ(config.host, "127.0.0.1");
  EXPECT_EQ(config.port, 53411);
  EXPECT_FALSE(config.enable_test_routes);
  EXPECT_EQ(config.io_threads, 0);
  EXPECT_EQ(config.worker_threads, 2);
  EXPECT_EQ(config.business_threads, 4);
  EXPECT_EQ(config.business_queue_size, 64);
  EXPECT_EQ(config.model_queue_size, 8);
  EXPECT_EQ(config.generation_lease.count(), 300000);
  EXPECT_EQ(config.personal_token_quota, 1000000);
  EXPECT_EQ(config.site_token_quota, 2000000);
  EXPECT_EQ(config.library.account_quota_mib, 256);
  EXPECT_EQ(config.library.site_quota_mib, 2048);
  EXPECT_EQ(config.library.retention.count(), 600);
  EXPECT_EQ(config.library.share_ttl.count(), 600);
  EXPECT_TRUE(config.secure_cookie);
  EXPECT_EQ(config.cookie_name, "session");
  EXPECT_TRUE(config.allowed_origins.empty());
  EXPECT_TRUE(config.auth.registration_enabled);
  EXPECT_FALSE(config.auth.turnstile.enabled);
  EXPECT_FALSE(config.notifications.Enabled());
  EXPECT_EQ(config.mysql.port, 3306);
  EXPECT_EQ(config.mysql.idle_timeout.count(), 600);
  EXPECT_EQ(config.redis.port, 6379);

  const auto empty_sections = Read(R"({
    "server":{},"mysql":{},"redis":{},"auth":{"turnstile":{"expected_hostnames":["a.in"]}},
    "email":{},"docker":{},"notifications":{}
  })");
  EXPECT_EQ(empty_sections.mysql.pool_size, 8U);
  EXPECT_EQ(empty_sections.redis.pool_size, 8U);
  EXPECT_FALSE(empty_sections.auth.turnstile.enabled);
  EXPECT_EQ(empty_sections.auth.turnstile.expected_hostnames,
            (std::vector<std::string>{"a.in"}));
  EXPECT_FALSE(empty_sections.notifications.Enabled());
}

TEST_F(ServerConfigTest, LoadsServerAndDatabaseOverridesAtBoundaryValues)
{
  const auto config = Read(R"({
    "server":{"host":"::1","port":65535,"enable_test_routes":true,"io_threads":2,
              "worker_threads":1,"business_threads":128,"business_queue_size":4096,
              "model_queue_size":1,"generation_lease_ms":1000,
              "personal_token_quota":19,"site_token_quota":29},
    "mysql":{"host":"sql.local","port":1,"database":"regression","username":"tester",
             "password":"","pool_size":1,"acquire_timeout_ms":10,
             "connect_timeout_seconds":2,"io_timeout_seconds":3,"idle_timeout_seconds":0},
    "redis":{"host":"cache.local","port":65535,"username":"","password":"test-secret",
             "database":1,"pool_size":2,"acquire_timeout_ms":11,
             "connect_timeout_ms":22,"io_timeout_ms":33},
    "docker":{"mysql_root_password":""},
    "models":[]
  })");
  EXPECT_EQ(config.host, "::1");
  EXPECT_EQ(config.port, 65535);
  EXPECT_TRUE(config.enable_test_routes);
  EXPECT_EQ(config.io_threads, 2);
  EXPECT_EQ(config.worker_threads, 1);
  EXPECT_EQ(config.business_threads, 128);
  EXPECT_EQ(config.business_queue_size, 4096);
  EXPECT_EQ(config.model_queue_size, 1);
  EXPECT_EQ(config.generation_lease.count(), 1000);
  EXPECT_EQ(config.personal_token_quota, 19);
  EXPECT_EQ(config.site_token_quota, 29);
  EXPECT_EQ(config.mysql.host, "sql.local");
  EXPECT_EQ(config.mysql.port, 1);
  EXPECT_EQ(config.mysql.database, "regression");
  EXPECT_EQ(config.mysql.username, "tester");
  EXPECT_TRUE(config.mysql.password.empty());
  EXPECT_EQ(config.mysql.pool_size, 1U);
  EXPECT_EQ(config.mysql.acquire_timeout.count(), 10);
  EXPECT_EQ(config.mysql.connect_timeout.count(), 2);
  EXPECT_EQ(config.mysql.io_timeout.count(), 3);
  EXPECT_EQ(config.mysql.idle_timeout.count(), 0);
  EXPECT_EQ(config.redis.host, "cache.local");
  EXPECT_EQ(config.redis.port, 65535);
  EXPECT_TRUE(config.redis.username.empty());
  EXPECT_EQ(config.redis.password, "test-secret");
  EXPECT_EQ(config.redis.database, 1);
  EXPECT_EQ(config.redis.pool_size, 2U);
  EXPECT_EQ(config.redis.acquire_timeout.count(), 11);
  EXPECT_EQ(config.redis.connect_timeout.count(), 22);
  EXPECT_EQ(config.redis.io_timeout.count(), 33);
}

TEST_F(ServerConfigTest, LoadsLibraryLimitsAndRejectsInvalidOverrides)
{
  const auto defaults = Read("{}");
  EXPECT_EQ(defaults.library.retention.count(), 600);
  EXPECT_EQ(defaults.library.legacy_retention.count(), 0);
  EXPECT_EQ(defaults.library.storage_dir, "data/library");
  const auto config = Read(R"({"library":{
    "account_quota_mib":12,"site_quota_mib":50,"retention_seconds":1800,"share_ttl_seconds":45,
    "storage_dir":"/srv/chat/library"
  }})");
  EXPECT_EQ(config.library.account_quota_mib, 12);
  EXPECT_EQ(config.library.site_quota_mib, 50);
  EXPECT_EQ(config.library.retention.count(), 1800);
  EXPECT_EQ(config.library.legacy_retention.count(), 1800);
  EXPECT_EQ(Read(R"({"library":{"retention_seconds":0}})").library.retention.count(), 0);
  EXPECT_EQ(config.library.share_ttl.count(), 45);
  EXPECT_EQ(config.library.storage_dir, "/srv/chat/library");
  EXPECT_THROW(Read(R"({"library":{"account_quota_mib":0}})"), std::runtime_error);
  EXPECT_THROW(Read(R"({"library":{"site_quota_mib":0}})"), std::runtime_error);
  EXPECT_THROW(Read(R"({"library":{"retention_seconds":-1}})"), std::runtime_error);
  EXPECT_THROW(Read(R"({"library":{"share_ttl_seconds":0}})"), std::runtime_error);
  EXPECT_THROW(Read(R"({"library":{"storage_dir":""}})"), std::runtime_error);
  EXPECT_THROW(Read(R"({"library":{"storage_dir":"bad\u0000path"}})"), std::runtime_error);
}

TEST_F(ServerConfigTest, AcceptsOnlyOriginsForTheLibraryShareBase)
{
  EXPECT_TRUE(Read("{}").library.share_base_url.empty());
  EXPECT_EQ(Read(R"({"library":{"share_base_url":"https://files.example.test:8443/"}})")
      .library.share_base_url, "https://files.example.test:8443");
  EXPECT_EQ(Read(R"({"library":{"share_base_url":"http://[fd00::1]:53411"}})")
      .library.share_base_url, "http://[fd00::1]:53411");
  for (const auto *url : {
      "file:///tmp/share", "https://files.example.test/app", "https://files.example.test?x=1",
      "https://files.example.test/#share", "https://user@files.example.test", "https://files.example.test:0"})
  {
    EXPECT_THROW(Read(std::string("{\"library\":{\"share_base_url\":\"") + url + "\"}}"), std::runtime_error) << url;
  }
}

TEST_F(ServerConfigTest, LoadsSharedTurnstileAndAuthSettings)
{
  const auto config = Read(R"({
    "auth":{
      "registration_enabled":false,"admin_password_hash":"placeholder","min_password_length":9,
      "max_password_length":32,"key_namespace":"accounts","login_attempts":11,"login_window_seconds":21,
      "operation_attempts":12,"operation_window_seconds":22,"password_verification_seconds":3600,
      "session_namespace":"sessions","session_idle_seconds":60,"cookie_name":"Test_cookie-2",
      "secure_cookie":false,"allowed_origins":["https://frontend.example","http://127.0.0.1:3000"],
      "turnstile":{"enabled":true,"site_key":"public_test-key","secret_key":"private_test-key",
                   "expected_hostnames":["frontend.example","sub.app.example"],
                   "timeout_ms":1000,"chat":{"credential_ttl_seconds":1,"credential_max_generations":2}}
    }
  })");
  EXPECT_FALSE(config.auth.registration_enabled);
  EXPECT_EQ(config.auth.admin_password_hash, "placeholder");
  EXPECT_EQ(config.auth.min_password_length, 9U);
  EXPECT_EQ(config.auth.max_password_length, 32U);
  EXPECT_EQ(config.auth.key_namespace, "accounts");
  EXPECT_EQ(config.auth.login_attempts, 11U);
  EXPECT_EQ(config.auth.login_window.count(), 21);
  EXPECT_EQ(config.auth.operation_attempts, 12U);
  EXPECT_EQ(config.auth.operation_window.count(), 22);
  EXPECT_EQ(config.auth.password_verification_timeout.count(), 3600);
  EXPECT_EQ(config.auth.session_namespace, "sessions");
  EXPECT_EQ(config.auth.session_idle_timeout.count(), 60);
  EXPECT_EQ(config.cookie_name, "Test_cookie-2");
  EXPECT_FALSE(config.secure_cookie);
  EXPECT_EQ(config.allowed_origins, (std::vector<std::string>{"https://frontend.example", "http://127.0.0.1:3000"}));
  EXPECT_TRUE(config.auth.turnstile.enabled);
  EXPECT_EQ(config.auth.turnstile.site_key, "public_test-key");
  EXPECT_EQ(config.auth.turnstile.secret_key, "private_test-key");
  EXPECT_EQ(config.auth.turnstile.expected_hostnames,
            (std::vector<std::string>{"frontend.example", "sub.app.example"}));
  EXPECT_EQ(config.auth.turnstile.timeout.count(), 1000);
  EXPECT_EQ(config.auth.turnstile.chat.credential_ttl.count(), 1);
  EXPECT_EQ(config.auth.turnstile.chat.credential_max_generations, 2);
}

TEST_F(ServerConfigTest, LoadsSmtpAndSeparateNotificationChannels)
{
  const auto config = Read(R"({
    "email":{"key_namespace":"codes","code_timeout_seconds":42,"resend_interval_seconds":7,
             "max_code_attempts":20,"smtp":{"host":"smtp.example","port":587,
             "security":"starttls","username":"smtp-test","password":"dummy","from_address":"test@example.invalid",
             "from_name":"Test sender","ca_file":"lab-ca.pem","timeout_ms":60000}},
    "notifications":{"instance":"test instance","timeout_ms":500,"queue_size":16,
                     "critical_cooldown_seconds":0,"warning_cooldown_seconds":86400,
                     "summary_interval_seconds":1,"summary_send_when_empty":true,
                     "channels":{"critical":{"type":"feishu","webhook_url":"https://example.invalid/critical",
                                            "secret":"test-signing-secret"},
                                 "warning":{"webhook_url":"http://127.0.0.1:1234/warning"},
                                 "summary":{"webhook_url":""}}}
  })");
  const auto &auth = config.auth;
  EXPECT_EQ(auth.email_namespace, "codes");
  EXPECT_EQ(auth.code_timeout.count(), 42);
  EXPECT_EQ(auth.resend_interval.count(), 7);
  EXPECT_EQ(auth.max_code_attempts, 20U);
  EXPECT_EQ(auth.smtp.host, "smtp.example");
  EXPECT_EQ(auth.smtp.port, 587);
  EXPECT_EQ(auth.smtp.security, auth::SmtpSecurity::StartTls);
  EXPECT_EQ(auth.smtp.username, "smtp-test");
  EXPECT_EQ(auth.smtp.password, "dummy");
  EXPECT_EQ(auth.smtp.from_address, "test@example.invalid");
  EXPECT_EQ(auth.smtp.from_name, "Test sender");
  EXPECT_EQ(auth.smtp.ca_file, "lab-ca.pem");
  EXPECT_EQ(auth.smtp.timeout.count(), 60000);

  const auto &notification = config.notifications;
  EXPECT_TRUE(notification.Enabled());
  EXPECT_EQ(notification.instance, "test instance");
  EXPECT_EQ(notification.timeout.count(), 500);
  EXPECT_EQ(notification.queue_size, 16);
  EXPECT_EQ(notification.critical_cooldown.count(), 0);
  EXPECT_EQ(notification.warning_cooldown.count(), 86400);
  EXPECT_EQ(notification.summary_interval.count(), 1);
  EXPECT_TRUE(notification.summary_send_when_empty);
  EXPECT_EQ(notification.channels.critical.type, "feishu");
  EXPECT_EQ(notification.channels.critical.webhook_url, "https://example.invalid/critical");
  EXPECT_EQ(notification.channels.critical.secret, "test-signing-secret");
  EXPECT_TRUE(notification.channels.warning.Enabled());
  EXPECT_FALSE(notification.channels.summary.Enabled());

  EXPECT_EQ(Read(R"({"email":{"smtp":{"security":"tls"}}})").auth.smtp.security, auth::SmtpSecurity::Tls);
  EXPECT_TRUE(Read(R"({"notifications":{"channels":{"warning":{"webhook_url":"http://localhost"}}}})")
                  .notifications.Enabled());
  EXPECT_TRUE(Read(R"({"notifications":{"channels":{"summary":{"webhook_url":"http://localhost"}}}})")
                  .notifications.Enabled());
}

TEST_F(ServerConfigTest, DiagnosesMissingMalformedUnknownAndDuplicateConfiguration)
{
  EXPECT_THROW(LoadServerConfig((directory_ / "missing.json").c_str()), std::runtime_error);
  const std::pair<std::string_view, std::string_view> cases[] = {
      {R"({"auth":{"admin_password_hash":"obscured-secret")", "not valid JSON"},
      {R"([])", "must be a JSON object"},
      {R"({"unknown":"obscured-secret"})", "Unknown configuration field: unknown"},
      {R"({"server":[]})", "server must be a JSON object"},
      {R"({"server":{"port":1},"server":{"port":2}})", "Duplicate configuration field: server"},
      {R"({"mysql":{"password":"obscured-secret","password":"other"}})", "Duplicate configuration field: password"},
      {R"({"server":{"extra":0}})", "Unknown configuration field: server.extra"},
      {R"({"mysql":{"extra":0}})", "Unknown configuration field: mysql.extra"},
      {R"({"redis":{"extra":0}})", "Unknown configuration field: redis.extra"},
      {R"({"auth":{"extra":0}})", "Unknown configuration field: auth.extra"},
      {R"({"auth":{"turnstile":{"chat":{"extra":0}}}})", "Unknown configuration field: auth.turnstile.chat.extra"},
      {R"({"email":{"extra":0}})", "Unknown configuration field: email.extra"},
      {R"({"email":{"smtp":{"extra":0}}})", "Unknown configuration field: email.smtp.extra"},
      {R"({"notifications":{"channels":{"extra":{}}}})", "Unknown configuration field: notifications.channels.extra"},
      {R"({"docker":{"mysql_root_password":123}})", "docker.mysql_root_password"},
      {R"({"models":{}})", "models must be an array"},
  };
  for (const auto &[text, hint] : cases)
    ExpectRejected(text, hint, "obscured-secret");
}

TEST_F(ServerConfigTest, RejectsInvalidTypesAndOutOfRangeValues)
{
  const std::pair<std::string_view, std::string_view> cases[] = {
      {R"({"server":{"host":""}})", "server.host"},
      {R"({"server":{"host":3}})", "server.host"},
      {R"({"server":{"port":0}})", "server.port"},
      {R"({"server":{"port":65536}})", "server.port"},
      {R"({"server":{"port":2.0}})", "server.port"},
      {R"({"server":{"enable_test_routes":1}})", "server.enable_test_routes"},
      {R"({"server":{"io_threads":-1}})", "server.io_threads"},
      {R"({"server":{"worker_threads":0}})", "server.worker_threads"},
      {R"({"server":{"business_threads":129}})", "server.business_threads"},
      {R"({"server":{"business_queue_size":4097}})", "server.business_queue_size"},
      {R"({"server":{"model_queue_size":0}})", "server.model_queue_size"},
      {R"({"server":{"generation_lease_ms":999}})", "server.generation_lease_ms"},
      {R"({"server":{"personal_token_quota":0}})", "server.personal_token_quota"},
      {R"({"server":{"site_token_quota":0}})", "server.site_token_quota"},
      {R"({"mysql":{"pool_size":0}})", "mysql.pool_size"},
      {R"({"mysql":{"idle_timeout_seconds":-1}})", "mysql.idle_timeout_seconds"},
      {R"({"mysql":{"password":null}})", "mysql.password"},
      {R"({"redis":{"database":-1}})", "redis.database"},
      {R"({"redis":{"pool_size":0}})", "redis.pool_size"},
      {R"({"auth":{"min_password_length":7}})", "auth.min_password_length"},
      {R"({"auth":{"min_password_length":12,"max_password_length":11}})", "auth.max_password_length"},
      {R"({"auth":{"max_password_length":129}})", "auth.max_password_length"},
      {R"({"auth":{"password_verification_seconds":3601}})", "auth.password_verification_seconds"},
      {R"({"auth":{"cookie_name":"bad;cookie"}})", "auth.cookie_name"},
      {R"({"auth":{"allowed_origins":"https://example.invalid"}})", "auth.allowed_origins"},
      {R"({"auth":{"allowed_origins":[7]}})", "auth.allowed_origins"},
      {R"({"auth":{"allowed_origins":["https://"]}})", "auth.allowed_origins"},
      {R"({"auth":{"allowed_origins":["ftp://elsewhere.invalid"]}})", "auth.allowed_origins"},
      {R"({"auth":{"allowed_origins":["https://example.invalid/"]}})", "auth.allowed_origins"},
      {R"({"email":{"max_code_attempts":21}})", "email.max_code_attempts"},
      {R"({"email":{"smtp":{"security":"plain"}}})", "email.smtp.security"},
      {R"({"email":{"smtp":{"port":0}}})", "email.smtp.port"},
      {R"({"email":{"smtp":{"timeout_ms":60001}}})", "email.smtp.timeout_ms"},
  };
  for (const auto &[text, hint] : cases)
    ExpectRejected(text, hint);
  ExpectRejected(R"({"auth":{"cookie_name":")" + std::string(65, 'x') + R"("}})", "auth.cookie_name");
}

TEST_F(ServerConfigTest, RejectsInvalidTurnstileKeysHostnamesAndLegacySwitch)
{
  const std::pair<std::string_view, std::string_view> cases[] = {
      {R"({"auth":{"turnstile":{"chat":{"enabled":false}}}})", "Remove auth.turnstile.chat.enabled"},
      {R"({"auth":{"turnstile":{"chat":{"credential_ttl_seconds":0}}}})", "auth.turnstile.chat.credential_ttl_seconds"},
      {R"({"auth":{"turnstile":{"chat":{"credential_max_generations":0}}}})", "auth.turnstile.chat.credential_max_generations"},
      {R"({"auth":{"turnstile":{"timeout_ms":30001}}})", "auth.turnstile.timeout_ms"},
      {R"({"auth":{"turnstile":{"expected_hostnames":"example.invalid"}}})", "must be an array"},
      {R"({"auth":{"turnstile":{"expected_hostnames":[6]}}})", "must contain domain names"},
      {R"({"auth":{"turnstile":{"expected_hostnames":["Upper.example"]}}})", "exact lower-case domain names"},
      {R"({"auth":{"turnstile":{"expected_hostnames":["1.2.3.4"]}}})", "exact lower-case domain names"},
      {R"({"auth":{"turnstile":{"expected_hostnames":["a.localhost"]}}})", "exact lower-case domain names"},
      {R"({"auth":{"turnstile":{"enabled":true}}})", "turnstile.site_key"},
      {R"({"auth":{"turnstile":{"enabled":true,"site_key":"bad key"}}})", "turnstile.site_key"},
      {R"({"auth":{"turnstile":{"enabled":true,"site_key":"good"}}})", "turnstile.secret_key"},
      {R"({"auth":{"turnstile":{"enabled":true,"site_key":"good","secret_key":"bad key"}}})", "turnstile.secret_key"},
      {R"({"auth":{"turnstile":{"enabled":true,"site_key":"good","secret_key":"good"}}})", "non-empty when enabled"},
  };
  for (const auto &[text, hint] : cases)
    ExpectRejected(text, hint);
  ExpectRejected(R"({"auth":{"turnstile":{"expected_hostnames":[")" + std::string(254, 'x') + R"("]}}})",
                 "exact lower-case domain names");
  ExpectRejected(R"({"auth":{"turnstile":{"enabled":true,"site_key":")" + std::string(2049, 'x') + R"("}}})",
                 "turnstile.site_key");
  ExpectRejected(R"({"auth":{"turnstile":{"enabled":true,"site_key":"good","secret_key":")" +
                 std::string(2049, 'x') + R"("}}})", "turnstile.secret_key");
}

TEST_F(ServerConfigTest, ValidatesNotificationBoundsAndWebhookUrls)
{
  const std::pair<std::string_view, std::string_view> cases[] = {
      {R"({"notifications":{"instance":"a\nb"}})", "notifications.instance"},
      {R"({"notifications":{"timeout_ms":499}})", "notifications.timeout_ms"},
      {R"({"notifications":{"queue_size":4097}})", "notifications.queue_size"},
      {R"({"notifications":{"critical_cooldown_seconds":86401}})", "notifications.critical_cooldown_seconds"},
      {R"({"notifications":{"warning_cooldown_seconds":-1}})", "notifications.warning_cooldown_seconds"},
      {R"({"notifications":{"summary_interval_seconds":0}})", "notifications.summary_interval_seconds"},
      {R"({"notifications":{"channels":{"critical":{"type":"other"}}}})", "critical.type must be feishu"},
      {R"({"notifications":{"channels":{"critical":{"secret":"a\u007fb"}}}})", "secret must not contain control characters"},
      {R"({"notifications":{"channels":{"critical":{"webhook_url":"https://example.invalid/a\nb"}}}})", "must not contain control characters"},
      {R"({"notifications":{"channels":{"critical":{"webhook_url":"invalid URL"}}}})", "must be a valid HTTP(S) URL"},
      {R"({"notifications":{"channels":{"critical":{"webhook_url":"//example.invalid"}}}})", "must be a valid HTTP(S) URL"},
      {R"({"notifications":{"channels":{"critical":{"webhook_url":"https://"}}}})", "must be a valid HTTP(S) URL"},
      {R"({"notifications":{"channels":{"critical":{"webhook_url":"ftp://example.invalid"}}}})", "only supports http and https URLs"},
      {R"({"notifications":{"channels":{"critical":{"webhook_url":"https://obscured-secret@example.invalid"}}}})", "must not contain embedded credentials or a fragment"},
      {R"({"notifications":{"channels":{"critical":{"webhook_url":"https://example.invalid#obscured-secret"}}}})", "must not contain embedded credentials or a fragment"},
  };
  for (const auto &[text, hint] : cases)
    ExpectRejected(text, hint, "obscured-secret");
  ExpectRejected(R"({"notifications":{"instance":")" + std::string(129, 'x') + R"("}})", "notifications.instance");
}

TEST_F(ServerConfigTest, RejectsAWebhookWhenCurlCannotCreateOrInspectItsAddress)
{
  using chat::test::CurlCallFault;
  using chat::test::CurlUrlCall;
  constexpr auto config = R"({"notifications":{"channels":{"critical":{"webhook_url":"https://example.invalid/private-path"}}}})";
  const std::pair<CurlCallFault::Call, const char *> cases[] = {
      {CurlUrlCall::Create, "must be a valid HTTP(S) URL"},
      {CURLUPART_SCHEME, "is missing a URL scheme"},
      {CURLUPART_HOST, "must include a host"},
  };
  for (const auto &[call, diagnostic] : cases)
  {
    SCOPED_TRACE(diagnostic);
    const std::string message = std::string("notifications.channels.critical.webhook_url ") + diagnostic;
    CurlCallFault fault(call);
    ExpectRejected(config, message, "private-path");
    EXPECT_TRUE(fault.Triggered());
  }
  EXPECT_TRUE(Read(config).notifications.channels.critical.Enabled());
}
} // namespace
