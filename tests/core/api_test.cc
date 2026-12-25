#include "core/src/AdminPayload.hpp"
#include "core/src/Frontend.hpp"
#include "core/src/HttpSupport.hpp"
#include "core/StartupFailure.hpp"
#include "support/http_response_test_peer.hpp"
#include "support/notification_test_peer.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>

namespace
{
using namespace chat::detail;

std::shared_ptr<HttpResponse> Response()
{
  auto response = std::make_shared<HttpResponse>();
  HttpResponseTestPeer::SetWake(*response);
  return response;
}

class FrontendTest : public testing::Test
{
protected:
  void SetUp() override
  {
    auto pattern = (std::filesystem::temp_directory_path() / "chat-frontend-XXXXXX").string();
    ASSERT_NE(mkdtemp(pattern.data()), nullptr);
    frontend_ = pattern;
  }

  void TearDown() override
  {
    if (!frontend_.empty()) std::filesystem::remove_all(frontend_);
  }

  void Write(const std::string &file, const std::string &content) const
  {
    const auto path = frontend_ / file;
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary);
    output.write(content.data(), content.size());
    ASSERT_TRUE(output);
  }

  std::string Get(const FrontendFiles &files, const std::string &path) const
  {
    const auto response = Response();
    files.Serve({"GET", path, {}, {}}, response);
    return HttpResponseTestPeer::Output(*response);
  }

  std::string Get(const std::string &path) const
  {
    return Get(FrontendFiles(frontend_, FrontendFiles::Mode::OnDemand), path);
  }

  void ExpectNotFound(const std::string &path, const std::string &message) const
  {
    const auto wire = Get(path);
    EXPECT_EQ(wire.find("HTTP/1.1 404 Not Found\r\n"), 0U);
    const auto separator = wire.find("\r\n\r\n");
    ASSERT_NE(separator, wire.npos);
    EXPECT_EQ(Json::parse(wire.substr(separator + 4)).at("error"), message);
  }

  std::filesystem::path frontend_;
};

TEST_F(FrontendTest, ServesOnlyRecognizedAssetsAndNumericConversationPaths)
{
  Write("index.html", "chat home");
  Write("admin.html", "admin page");
  Write("src/app.js", "app script");
  Write("src/admin.js", "admin script");
  Write("src/styles.css", "app styles");
  Write("src/admin.css", "admin styles");
  Write("vendor/markdown.js", "markdown script");
  Write("vendor/katex.css", "katex styles");
  Write("favicon.svg", "<svg/>");
  const std::string webp("RIFF\0WEBP", 9);
  Write("assets/coast-night-sm.webp", webp);
  const std::string font("wOF2\0font", 9);
  Write("vendor/fonts/KaTeX_Main.woff2", font);

  const struct Case
  {
    std::string path;
    std::string mime;
    std::string content;
    std::string cache_control;
  } cases[] = {
      {"/", "text/html; charset=utf-8", "chat home", "no-cache"},
      {"/index.html?lang=zh", "text/html; charset=utf-8", "chat home", "no-cache"},
      {"/c/123456?from=history", "text/html; charset=utf-8", "chat home", "no-cache"},
      {"/admin", "text/html; charset=utf-8", "admin page", "no-cache"},
      {"/admin/", "text/html; charset=utf-8", "admin page", "no-cache"},
      {"/src/app.js", "text/javascript; charset=utf-8", "app script", "no-cache"},
      {"/src/app.js?v=", "text/javascript; charset=utf-8", "app script", "no-cache"},
      {"/src/app.js?v=deadbeef01", "text/javascript; charset=utf-8", "app script", "public, max-age=31536000, immutable"},
      {"/src/app.js?lang=zh&v=deadbeef01", "text/javascript; charset=utf-8", "app script", "public, max-age=31536000, immutable"},
      {"/src/admin.js", "text/javascript; charset=utf-8", "admin script", "no-cache"},
      {"/src/admin.js?v=deadbeef01", "text/javascript; charset=utf-8", "admin script", "public, max-age=31536000, immutable"},
      {"/src/styles.css", "text/css; charset=utf-8", "app styles", "no-cache"},
      {"/src/styles.css?v=deadbeef01", "text/css; charset=utf-8", "app styles", "public, max-age=31536000, immutable"},
      {"/src/admin.css", "text/css; charset=utf-8", "admin styles", "no-cache"},
      {"/vendor/markdown.js", "text/javascript; charset=utf-8", "markdown script", "no-cache"},
      {"/vendor/markdown.js?v=deadbeef01", "text/javascript; charset=utf-8", "markdown script", "public, max-age=31536000, immutable"},
      {"/vendor/katex.css", "text/css; charset=utf-8", "katex styles", "no-cache"},
      {"/assets/coast-night-sm.webp?v=1234", "image/webp", webp, "public, max-age=31536000, immutable"},
      {"/favicon.svg", "image/svg+xml", "<svg/>", "no-cache"},
      {"/favicon.svg?v=deadbeef01", "image/svg+xml", "<svg/>", "public, max-age=31536000, immutable"},
      {"/vendor/fonts/KaTeX_Main.woff2", "font/woff2", font, "public, max-age=604800"},
  };
  const FrontendFiles cached(frontend_, FrontendFiles::Mode::Preload);
  for (const auto &item : cases)
  {
    SCOPED_TRACE(item.path);
    const auto wire = Get(item.path);
    EXPECT_EQ(Get(cached, item.path), wire);
    EXPECT_EQ(wire.find("HTTP/1.1 200 OK\r\n"), 0U);
    EXPECT_NE(wire.find("\r\nContent-Type: " + item.mime + "\r\n"), wire.npos);
    EXPECT_NE(wire.find("\r\nCache-Control: " + item.cache_control + "\r\n"), wire.npos);
    const auto separator = wire.find("\r\n\r\n");
    ASSERT_NE(separator, wire.npos);
    EXPECT_EQ(wire.substr(separator + 4), item.content);
  }
}

TEST_F(FrontendTest, PreloadsByFilenameAndKeepsRequestHeadersIndependent)
{
  Write("index.html", "chat <!-- CHAT_BUILD_TAG -->");
  Write("src/app.js", "original");
  Write("vendor/fonts/KaTeX_Main.woff2", "font");
  const FrontendFiles cached(frontend_, FrontendFiles::Mode::Preload);
  const auto home = Get("/");
  const auto versioned = Get("/src/app.js?v=1");
  const auto plain = Get("/src/app.js");
  const auto font = Get("/vendor/fonts/KaTeX_Main.woff2");
  std::filesystem::remove_all(frontend_);
  EXPECT_EQ(Get(cached, "/c/42"), home);
  EXPECT_EQ(Get(cached, "/index.html"), home);
  EXPECT_EQ(Get(cached, "/src/app.js?v=2"), versioned);
  EXPECT_EQ(Get(cached, "/src/app.js"), plain);
  EXPECT_EQ(Get(cached, "/vendor/fonts/KaTeX_Main.woff2"), font);

  Write("src/app.js", "updated");
  EXPECT_NE(Get("/src/app.js"), plain);
  EXPECT_EQ(Get(cached, "/src/app.js"), plain);
  EXPECT_EQ(Get(cached, "/admin"), Get("/admin"));
  Write("admin.html", "newly installed");
  EXPECT_EQ(Get(cached, "/admin/"), Get("/admin/"));
}

TEST_F(FrontendTest, ServesOversizedAssetsOnDemand)
{
  Write("src/app.js", "");
  std::filesystem::resize_file(frontend_ / "src/app.js", 8 * 1024 * 1024 + 1);
  const FrontendFiles cached(frontend_, FrontendFiles::Mode::Preload);
  Write("src/app.js", "replacement");
  EXPECT_EQ(Get(cached, "/src/app.js"), Get("/src/app.js"));
}

TEST_F(FrontendTest, DistinguishesUnrecognizedPathsFromMissingAssets)
{
  for (const auto *path : {"/c/", "/c/123x", "/unknown", "/vendor/fonts/fontfile.woff2",
                           "/vendor/fonts/KaTeX_", "/vendor/fonts/KaTeX_Main.ttf",
                           "/vendor/fonts/KaTeX_Main..woff2", "/vendor/fonts/KaTeX_@Main.woff2"})
  {
    SCOPED_TRACE(path);
    ExpectNotFound(path, "页面不存在。");
  }
  ExpectNotFound("/index.html", "前端文件不存在，请从项目根目录启动。");
}

TEST(AdminPayload, DecodesSearchTextAndValidatesEachEscapeDigit)
{
  EXPECT_EQ(DecodeSearch(""), "");
  EXPECT_EQ(DecodeSearch("new+user%2B%E8%81%8A%20name%25"), "new user+聊 name%");
  EXPECT_EQ(DecodeSearch("%2b"), "+");
  for (const auto *invalid : {"%", "name%c", "%Z1", "%1z"})
    EXPECT_THROW(DecodeSearch(invalid), std::invalid_argument) << invalid;
}

TEST(AdminPayload, ProjectsAccountStateAndTimestamps)
{
  using namespace std::chrono_literals;
  auth::User user{42, "account", "account@example.test", auth::TimePoint(1234ms), auth::TimePoint(2345ms), true};
  EXPECT_EQ(AdminUser(user), Json({{"id", "42"}, {"username", "account"}, {"email", "account@example.test"},
                                  {"disabled", true}, {"created_at", 1234}, {"updated_at", 2345}}));
  user.email.reset();
  user.disabled = false;
  const auto active = AdminUser(user);
  EXPECT_TRUE(active.at("email").is_null());
  EXPECT_EQ(active.at("disabled"), false);
}

TEST(StartupFailure, PreservesOnlyRecognizedConfigurationAndSchemaMessages)
{
  for (const auto *message : {
          "Database schema is not ready; import backend/db/schema.sql first",
          "Import backend/db/migrations/20261114-admin.sql before starting",
          "Failed to read model configuration",
          "Model configuration must be an object",
          "Invalid model base_url",
          "base_url must use HTTPS or loopback HTTP",
          "Unknown model API type",
          "Messages requires setting only one of temperature and top_p",
          "Duplicate model provider/model"})
    EXPECT_EQ(SanitizeStartupFailureSummary(message), message);
  EXPECT_EQ(SanitizeStartupFailureSummary(""), "Server startup failed.");
  EXPECT_EQ(SanitizeStartupFailureSummary("driver detail before Database schema is not ready"),
            "Server startup failed.");
}

void ExpectError(const HttpResponse &response, const std::string &status, const std::string &code,
                 const char *retry_after = nullptr)
{
  const auto wire = HttpResponseTestPeer::Output(response);
  EXPECT_EQ(wire.find("HTTP/1.1 " + status + "\r\n"), 0U);
  const auto separator = wire.find("\r\n\r\n");
  ASSERT_NE(separator, wire.npos);
  const auto headers = wire.substr(0, separator);
  EXPECT_EQ(headers.find("\r\nRetry-After: ") != headers.npos, retry_after != nullptr);
  if (retry_after)
  {
    EXPECT_NE(headers.find(std::string("\r\nRetry-After: ") + retry_after), headers.npos);
  }
  EXPECT_EQ(Json::parse(wire.substr(separator + 4)).at("code"), code);
}

TEST(ApiInput, ParsesOnlyDeclaredJsonAndQueryFields)
{
  HttpRequest request;
  request.body = R"({"title":"value","message_id":"18446744073709551615"})";
  const auto body = Body(request, {"title", "message_id"});
  EXPECT_EQ(String(body, "title"), "value");
  EXPECT_EQ(Id(body, "message_id"), std::numeric_limits<std::uint64_t>::max());
  EXPECT_THROW(Body(request, {"title"}), std::invalid_argument);
  EXPECT_THROW(String(body, "missing"), Json::out_of_range);

  for (const auto &wire : {"[]", "\"a\"", "null", "123"})
  {
    request.body = wire;
    EXPECT_THROW(Body(request, {}), std::invalid_argument) << wire;
  }
  request.body = "{";
  EXPECT_THROW(Body(request, {}), Json::parse_error);
  EXPECT_EQ(String(Json{{"title", std::string(80000, 'x')}}, "title").size(), 80000U);
  EXPECT_THROW(String(Json{{"title", std::string(80001, 'x')}}, "title"), std::invalid_argument);
  EXPECT_THROW(String(Json{{"title", 27}}, "title"), Json::type_error);

  request.path = "/path";
  EXPECT_EQ(Query(request, {"limit"}), Json::object());
  request.path = "/path?";
  EXPECT_EQ(Query(request, {"limit"}), Json::object());
  request.path = "/path?limit=2&";
  EXPECT_EQ(Query(request, {"limit"}), Json({{"limit", "2"}}));
  request.path = "/path?limit=2&cursor=0";
  EXPECT_EQ(Query(request, {"limit", "cursor"}), Json({{"limit", "2"}, {"cursor", "0"}}));
  for (const auto &path : {"/path?limit", "/path?limit=1&limit=2", "/path?extra=2"})
  {
    request.path = path;
    EXPECT_THROW(Query(request, {"limit"}), std::invalid_argument) << path;
  }
}

TEST(ApiInput, EnforcesPositiveIdsAndStringOnlyTurnstileTokens)
{
  EXPECT_EQ(Number("001"), 1U);
  for (const auto &input : {"", "0", "-1", "+1", "1x", " 1", "184467440737095516150"})
    EXPECT_THROW(Number(input), std::invalid_argument) << input;
  EXPECT_THROW(Number("18446744073709551616"), std::out_of_range);
  EXPECT_EQ(TurnstileToken(Json::object()), "");
  EXPECT_EQ(TurnstileToken(Json{{"turnstile_token", 19}}), "");
  EXPECT_EQ(TurnstileToken(Json{{"turnstile_token", "fixture-token"}}), "fixture-token");
}

TEST(ApiSessionToken, PrefersThePrimaryCookieAndRejectsConflictingCopies)
{
  chat::AuthHttpConfig config;
  config.cookie_name = "custom";
  HttpRequest request;
  EXPECT_EQ(SessionToken(request, config), "");
  request.headers = {{"cookie", "other=unused; custom_renewal=fallback"}};
  EXPECT_EQ(SessionToken(request, config), "fallback");
  EXPECT_EQ(SessionToken(request, config, false), "");
  request.headers = {{"cookie", "custom_renewal=fallback; custom=primary"}};
  EXPECT_EQ(SessionToken(request, config), "primary");
  request.headers = {{"cookie", "custom=; custom_renewal=fallback"}};
  EXPECT_EQ(SessionToken(request, config), "");
  request.headers = {{"cookie", "custom=first; custom=second; custom_renewal=fallback"}};
  EXPECT_EQ(SessionToken(request, config), "");
  request.headers = {{"cookie", "custom_renewal=first; custom_renewal=second"}};
  EXPECT_EQ(SessionToken(request, config), "");
  request.headers = {{"cookie", "custom=first"}, {"cookie", "custom=second"}};
  EXPECT_THROW(SessionToken(request, config), std::invalid_argument);
  request.headers = {{"cookie", " ;  custom_renewal=fallback; "}};
  EXPECT_EQ(SessionToken(request, config), "fallback");
}

TEST(ApiRequestPolicy, SetsOriginHeadersOnAcceptedRequestsAndPreflight)
{
  chat::AuthHttpConfig config;
  config.secure_cookie = true;
  config.allowed_origins = {"https://trusted.example"};
  HttpRequest request{"GET", "/api/account", {}, {{"host", "chat.example"}}};
  for (const auto *origin : {"", "https://chat.example", "https://trusted.example"})
  {
    SCOPED_TRACE(origin);
    request.headers.resize(1);
    if (*origin)
      request.headers.emplace_back("origin", origin);
    const auto response = Response();
    EXPECT_TRUE(Prepare(request, response, config));
    response->Reply("200 OK", "{}");
    const auto wire = HttpResponseTestPeer::Output(*response);
    EXPECT_NE(wire.find("\r\nCache-Control: no-store\r\n"), wire.npos);
    if (*origin)
    {
      EXPECT_NE(wire.find(std::string("\r\nAccess-Control-Allow-Origin: ") + origin + "\r\n"), wire.npos);
      EXPECT_NE(wire.find("\r\nAccess-Control-Allow-Credentials: true\r\n"), wire.npos);
      EXPECT_NE(wire.find("\r\nVary: Origin\r\n"), wire.npos);
    }
    else
    {
      EXPECT_EQ(wire.find("Access-Control-Allow-Origin"), wire.npos);
    }
  }

  request.method = "OPTIONS";
  request.headers = {{"host", "nginx-internal"}, {"origin", "https://chat.example"},
                     {"sec-fetch-site", "same-origin"}};
  const auto preflight = Response();
  EXPECT_FALSE(Prepare(request, preflight, config));
  const auto wire = HttpResponseTestPeer::Output(*preflight);
  EXPECT_EQ(wire.find("HTTP/1.1 204 No Content\r\n"), 0U);
  EXPECT_NE(wire.find("\r\nAccess-Control-Allow-Methods: GET, POST, OPTIONS\r\n"), wire.npos);
  EXPECT_NE(wire.find("\r\nAccess-Control-Allow-Headers: Content-Type, X-Chat-Request, X-Chat-Session, X-Chat-Reasoning\r\n"), wire.npos);
}

TEST(ApiRequestPolicy, RejectsInvalidHeadersOriginsAndMutationRequests)
{
  chat::AuthHttpConfig config;
  config.secure_cookie = false;
  HttpRequest request{"POST", "/api/account", {}, {{"host", "chat.example"}}};
  auto response = Response();
  EXPECT_FALSE(Prepare(request, response, config));
  ExpectError(*response, "403 Forbidden", "csrf_rejected");
  request.headers.emplace_back("x-chat-request", "1");
  response = Response();
  EXPECT_FALSE(Prepare(request, response, config));
  ExpectError(*response, "403 Forbidden", "csrf_rejected");
  request.headers.emplace_back("content-type", "application/json; charset=utf-8");
  EXPECT_TRUE(Prepare(request, Response(), config));

  request.headers.emplace_back("origin", "https://unlisted.example");
  response = Response();
  EXPECT_FALSE(Prepare(request, response, config));
  ExpectError(*response, "403 Forbidden", "origin_rejected");
  request.headers.emplace_back("origin", "http://chat.example");
  response = Response();
  EXPECT_FALSE(Prepare(request, response, config));
  ExpectError(*response, "400 Bad Request", "invalid_request");
}

TEST(ApiOutput, SetsSessionCookieRetentionAndSecurityAttributes)
{
  chat::AuthHttpConfig config;
  config.cookie_name = "session";
  config.secure_cookie = true;
  const auto response = Response();
  OrdinarySessionCookie(response, config, "fixture");
  config.secure_cookie = false;
  Cookie(response, config, "", -3, renewal_suffix);
  response->Reply("200 OK", "{}");
  const auto wire = HttpResponseTestPeer::Output(*response);
  EXPECT_NE(wire.find("\r\nSet-Cookie: session=fixture; Path=/; HttpOnly; SameSite=Lax; Max-Age=34560000; Secure\r\n"),
            wire.npos);
  EXPECT_NE(wire.find("\r\nSet-Cookie: session_renewal=; Path=/; HttpOnly; SameSite=Lax; Max-Age=0\r\n"),
            wire.npos);
}

TEST(ApiErrors, MapsAuthenticationOutcomesToStatusCodeAndRetryHeader)
{
  using Code = auth::ErrorCode;
  const struct
  {
    Code input;
    const char *status;
    const char *code;
    const char *retry_after = nullptr;
  } outcomes[] = {
      {Code::InvalidRequest, "400 Bad Request", "invalid_request"},
      {Code::Unauthenticated, "401 Unauthorized", "unauthenticated"},
      {Code::Forbidden, "403 Forbidden", "forbidden"},
      {Code::InvalidCredentials, "401 Unauthorized", "invalid_credentials"},
      {Code::ReauthenticationRequired, "403 Forbidden", "reauthentication_required"},
      {Code::InvalidCode, "400 Bad Request", "invalid_code"},
      {Code::NotFound, "404 Not Found", "not_found"},
      {Code::Conflict, "409 Conflict", "conflict"},
      {Code::SessionChanged, "409 Conflict", "session_changed"},
      {Code::RegistrationClosed, "403 Forbidden", "registration_closed"},
      {Code::TurnstileFailed, "403 Forbidden", "turnstile_failed"},
      {Code::TurnstileUnavailable, "503 Service Unavailable", "turnstile_unavailable", "1"},
      {Code::ChatCredentialDisabled, "403 Forbidden", "chat_credential_disabled"},
      {Code::ChatCredentialRequired, "403 Forbidden", "chat_credential_required"},
      {Code::ChatCredentialUnavailable, "503 Service Unavailable", "chat_credential_unavailable", "1"},
      {Code::RateLimited, "429 Too Many Requests", "rate_limited", "7"},
      {Code::Unavailable, "503 Service Unavailable", "unavailable"},
      {Code::Timeout, "504 Gateway Timeout", "timeout"},
      {Code::OutcomeUnknown, "503 Service Unavailable", "outcome_unknown"},
      {Code::Internal, "500 Internal Server Error", "internal"},
  };
  for (const auto &outcome : outcomes)
  {
    SCOPED_TRACE(outcome.code);
    const auto response = Response();
    const auth::Error error{outcome.input, "public detail", std::chrono::seconds(7)};
    Safely(response, [&] { Take(auth::Result<int>(error)); });
    ExpectError(*response, outcome.status, outcome.code, outcome.retry_after);
  }
  const auto response = Response();
  AuthError(response, {Code::RateLimited, "retry later"});
  ExpectError(*response, "429 Too Many Requests", "rate_limited");
}

TEST(ApiErrors, MapsHistoryOutcomesToStatusAndCode)
{
  using Code = history::ErrorCode;
  const struct
  {
    Code input;
    const char *status;
    const char *code;
  } outcomes[] = {
      {Code::InvalidRequest, "400 Bad Request", "invalid_request"},
      {Code::NotFound, "404 Not Found", "not_found"},
      {Code::Conflict, "409 Conflict", "conflict"},
      {Code::AdmissionRejected, "503 Service Unavailable", "unavailable"},
      {Code::Unavailable, "503 Service Unavailable", "unavailable"},
      {Code::Timeout, "504 Gateway Timeout", "timeout"},
      {Code::OutcomeUnknown, "503 Service Unavailable", "outcome_unknown"},
      {Code::Internal, "500 Internal Server Error", "internal"},
  };
  for (const auto &outcome : outcomes)
  {
    SCOPED_TRACE(outcome.code);
    const auto response = Response();
    Safely(response, [&] { HistoryTake(history::Result<int>(history::Error{outcome.input, "public detail"})); });
    ExpectError(*response, outcome.status, outcome.code);
  }
}

TEST(ApiErrors, KeepsUnexpectedExceptionsOutOfTheResponse)
{
  auto response = Response();
  Safely(response, [] { Body(HttpRequest{"POST", "/", "{", {}}, {}); });
  ExpectError(*response, "400 Bad Request", "invalid_request");
  response = Response();
  Safely(response, [] { Number("xyz"); });
  ExpectError(*response, "400 Bad Request", "invalid_request");
  response = Response();
  Safely(response, [] { Number("18446744073709551616"); });
  ExpectError(*response, "400 Bad Request", "invalid_request");
  response = Response();
  Safely(response, [] { throw std::runtime_error("private detail"); });
  ExpectError(*response, "500 Internal Server Error", "internal");
  const auto wire = HttpResponseTestPeer::Output(*response);
  EXPECT_EQ(wire.find("private detail"), wire.npos);
  EXPECT_EQ(Take(auth::Result<int>(7)), 7);
  EXPECT_EQ(HistoryTake(history::Result<int>(8)), 8);
}

TEST(ApiErrors, ClassifiesInfrastructureFailuresAndKeepsOnlyThePath)
{
  const HttpRequest request{"GET", "/api/account?private=detail", {}, {}};
  const auto location = CHAT_NOTIFY_LOC;
  const struct
  {
    notify::ErrorOrigin origin;
    bool internal;
    const char *code;
    const char *component;
  } outcomes[] = {
      {notify::ErrorOrigin::MySql, false, "mysql_unavailable", "db"},
      {notify::ErrorOrigin::Redis, false, "redis_unavailable", "db"},
      {notify::ErrorOrigin::Internal, false, "unhandled_internal_error", "auth"},
      {notify::ErrorOrigin::None, true, "unhandled_internal_error", "auth"},
  };
  for (const auto &outcome : outcomes)
  {
    notify::Event event;
    ASSERT_TRUE(PopulateServiceErrorEvent(event, &request, location, 503, "2002", "HY000",
                                          outcome.origin, outcome.internal, "auth"));
    EXPECT_EQ(event.event_code, outcome.code);
    EXPECT_EQ(event.component, outcome.component);
    EXPECT_EQ(event.severity, notify::Severity::Critical);
    EXPECT_EQ(event.http_method, "GET");
    EXPECT_EQ(event.http_path, "/api/account");
    EXPECT_EQ(event.http_status, 503);
    EXPECT_EQ(event.db_code, "2002");
    EXPECT_EQ(event.sql_state, "HY000");
    EXPECT_EQ(event.location.line, location.line);
  }
  notify::Event ordinary;
  EXPECT_FALSE(PopulateServiceErrorEvent(ordinary, nullptr, {}, 400, "", "",
                                         notify::ErrorOrigin::None, false, "history"));
  EXPECT_TRUE(ordinary.http_path.empty());
}

TEST(ApiErrors, ReportsOnlyInfrastructureFailuresAndPreservesTheirSource)
{
  notify::Config config;
  config.critical_cooldown = std::chrono::seconds(0);
  config.warning_cooldown = std::chrono::seconds(0);
  notify::Service notifications(config, "localhost", 8080);
  auto critical = std::make_unique<notify::RecordingChannel>();
  auto warning = std::make_unique<notify::RecordingChannel>();
  auto *critical_out = critical.get();
  auto *warning_out = warning.get();
  notify::ServiceTestPeer::UseChannels(notifications, std::move(critical), std::move(warning), nullptr);
  const HttpRequest request{"POST", "/api/auth/login?private=yes", {}, {}};
  const auto location = CHAT_NOTIFY_LOC;

  using AuthCode = auth::ErrorCode;
  for (auto code : {AuthCode::InvalidRequest, AuthCode::Unauthenticated, AuthCode::Forbidden,
                    AuthCode::InvalidCredentials, AuthCode::ReauthenticationRequired, AuthCode::InvalidCode,
                    AuthCode::NotFound, AuthCode::Conflict, AuthCode::SessionChanged, AuthCode::RegistrationClosed,
                    AuthCode::TurnstileFailed, AuthCode::ChatCredentialDisabled, AuthCode::ChatCredentialRequired,
                    AuthCode::RateLimited, AuthCode::Unavailable})
    ReportAuthError(&notifications, &request, {code, "fixture"}, 400);
  ReportAuthError(&notifications, &request, {AuthCode::Unavailable, "fixture", {}, location,
                   notify::ErrorOrigin::Smtp}, 503);
  ReportAuthError(&notifications, &request, {AuthCode::Unavailable, "fixture", {}, location,
                   notify::ErrorOrigin::Turnstile}, 503);
  ReportAuthError(&notifications, &request, {AuthCode::TurnstileUnavailable, "fixture"}, 503);
  ReportAuthError(&notifications, nullptr, {AuthCode::ChatCredentialUnavailable, "fixture"}, 503);

  using HistoryCode = history::ErrorCode;
  for (auto code : {HistoryCode::InvalidRequest, HistoryCode::NotFound, HistoryCode::Conflict,
                    HistoryCode::AdmissionRejected, HistoryCode::Unavailable})
    ReportHistoryError(&notifications, &request, {code, "fixture"}, 400);
  ReportHistoryError(&notifications, &request, {HistoryCode::Unavailable, "fixture", location,
                     notify::ErrorOrigin::MySql, "unavailable(2013)", "HY000"}, 503);
  ReportUnhandledInternalError(&notifications, nullptr, location);
  ReportUnhandledInternalError(&notifications, &request, location);
  notify::ServiceTestPeer::ProcessPending(notifications);

  ASSERT_EQ(warning_out->alerts.size(), 4U);
  EXPECT_EQ(warning_out->alerts[0].event.event_code, "email_delivery_failed");
  EXPECT_EQ(warning_out->alerts[0].event.location.line, location.line);
  for (std::size_t index = 1; index < warning_out->alerts.size(); ++index)
    EXPECT_EQ(warning_out->alerts[index].event.event_code, "turnstile_unavailable");
  EXPECT_TRUE(warning_out->alerts.back().event.http_path.empty());

  ASSERT_EQ(critical_out->alerts.size(), 3U);
  const auto &database = critical_out->alerts[0].event;
  EXPECT_EQ(database.event_code, "mysql_unavailable");
  EXPECT_EQ(database.db_code, "unavailable(2013)");
  EXPECT_EQ(database.sql_state, "HY000");
  EXPECT_EQ(database.http_status, 503);
  EXPECT_EQ(database.http_path, "/api/auth/login");
  EXPECT_EQ(critical_out->alerts[1].event.event_code, "unhandled_internal_error");
  EXPECT_TRUE(critical_out->alerts[1].event.http_path.empty());
  EXPECT_EQ(critical_out->alerts[2].event.http_path, "/api/auth/login");
}

TEST(ApiOutput, UsesStringIdentifiersAndPreservesOnlyPublicMetadata)
{
  auth::User user;
  user.id = 9007199254740993ULL;
  user.username = "visible";
  user.disabled = true;
  EXPECT_EQ(User(user), Json({{"id", "9007199254740993"}, {"username", "visible"}, {"email", nullptr}}));
  user.email = "verified@example.test";
  EXPECT_EQ(User(user).at("email"), "verified@example.test");

  history::ConversationView view;
  view.conversation.id = 12;
  view.conversation.title = "readable title";
  view.conversation.created_at = history::TimePoint(std::chrono::milliseconds(987));
  auto conversation = ConversationView(view);
  EXPECT_EQ(conversation.at("conversation").at("id"), "12");
  EXPECT_EQ(conversation.at("conversation").at("created_at"), 987);
  EXPECT_TRUE(conversation.at("conversation").at("active_message_id").is_null());
  EXPECT_TRUE(conversation.at("messages").empty());
  view.conversation.active_message_id = 43;
  view.conversation.current_message_id = 42;

  history::Message question;
  question.id = 7;
  question.content = "question";
  view.messages.push_back(question);
  history::Message reply;
  reply.id = 43;
  reply.parent_id = 7;
  reply.content = "saved answer";
  reply.reasoning = "displayed reasoning";
  reply.state = history::MessageState::Interrupted;
  reply.role = history::Role::Assistant;
  reply.finish_reason = "length";
  reply.versions = history::ReplyVersions{2, 3, 42, 44};
  reply.generation_model = {"provider", "model", "max"};
  reply.generation_id = "private-generation";
  view.messages.push_back(reply);
  conversation = ConversationView(view);
  const auto header = conversation.at("conversation");
  EXPECT_EQ(header.at("active_message_id"), "43");
  EXPECT_EQ(header.at("current_message_id"), "42");
  const auto messages = conversation.at("messages");
  EXPECT_EQ(messages.at(0).at("role"), "user");
  EXPECT_TRUE(messages.at(0).at("parent_id").is_null());
  EXPECT_FALSE(messages.at(0).contains("provider"));
  const auto answer = messages.at(1);
  EXPECT_EQ(answer.at("parent_id"), "7");
  EXPECT_EQ(answer.at("state"), "interrupted");
  EXPECT_EQ(answer.at("provider"), "provider");
  EXPECT_EQ(answer.at("reasoning_effort"), "max");
  EXPECT_EQ(answer.at("versions"), Json({{"index", 2}, {"total", 3}, {"previous_id", "42"}, {"next_id", "44"}}));
  EXPECT_EQ(answer.at("interrupted"), true);
  EXPECT_EQ(answer.at("truncated"), true);
  EXPECT_FALSE(answer.contains("generation_id"));
  reply.state = history::MessageState::Generating;
  reply.generation_model.reasoning_effort.clear();
  reply.versions = history::ReplyVersions{1, 1, std::nullopt, std::nullopt};
  EXPECT_EQ(Message(reply).at("state"), "generating");
  EXPECT_FALSE(Message(reply).contains("reasoning_effort"));
  EXPECT_TRUE(Message(reply).at("versions").at("previous_id").is_null());
  reply.state = history::MessageState::Failed;
  reply.generation_model.model.clear();
  reply.error = "upstream reply failed";
  EXPECT_EQ(Message(reply).at("state"), "failed");
  EXPECT_FALSE(Message(reply).contains("provider"));
  EXPECT_EQ(Message(reply).at("interrupted"), true);
  EXPECT_EQ(Message(reply).at("error"), "upstream reply failed");

  reply.state = history::MessageState::Completed;
  reply.finish_reason = "stop";
  reply.error.clear();
  const auto complete = Message(reply);
  EXPECT_EQ(complete.at("state"), "completed");
  EXPECT_EQ(complete.at("interrupted"), false);
  EXPECT_EQ(complete.at("truncated"), false);
  EXPECT_EQ(complete.at("error"), "");
}
} // namespace
