#pragma once
#include "Api.hpp"
#include "auth/Types.hpp"
#include "db/Types.hpp"
#include "history/Types.hpp"
#include "storage/FileStore.hpp"
#include "notify/Notify.hpp"
#include <nlohmann/json.hpp>
#include <algorithm>
#include <stdexcept>

namespace chat::detail
{
inline constexpr char renewal_suffix[] = "_renewal";
std::string SessionToken(const HttpRequest &request, const AuthHttpConfig &config, bool allow_renewal = true);
inline void Cookie(const std::shared_ptr<HttpResponse> &response, const AuthHttpConfig &config,
                   const std::string &token, std::int64_t seconds, const char *suffix = "")
{
  response->SetHeader("Set-Cookie", config.cookie_name + suffix + "=" + token + "; Path=/; HttpOnly; SameSite=Lax; Max-Age=" +
                      std::to_string(std::max<std::int64_t>(0, seconds)) + (config.secure_cookie ? "; Secure" : ""));
}
inline void OrdinarySessionCookie(const std::shared_ptr<HttpResponse> &response, const AuthHttpConfig &config,
                                  const std::string &token)
{
  // 普通 Cookie 仅在建立会话时设置。Redis 按请求续期并强制执行会话闲置到期。
  constexpr auto retention = std::chrono::hours(24 * 400);
  Cookie(response, config, token, std::chrono::duration_cast<std::chrono::seconds>(retention).count());
}
using Json = nlohmann::json;
inline void ReplyError(const std::shared_ptr<HttpResponse> &response, const std::string &status,
                       const std::string &code, const std::string &message, const char *reason = nullptr)
{
  Json body{{"code", code}, {"error", message}};
  if (reason) body["reason"] = reason;
  response->Reply(status, body.dump());
}
inline void AttachmentError(const std::shared_ptr<HttpResponse> &response, const attachments::Error &error)
{
  switch (error.code)
  {
    case attachments::ErrorCode::NotFound:
      return ReplyError(response, "404 Not Found", "attachment_not_found", error.message);
    case attachments::ErrorCode::Conflict:
      return ReplyError(response, "409 Conflict", "attachment_conflict", error.message);
    case attachments::ErrorCode::UnsupportedFormat:
      return ReplyError(response, "415 Unsupported Media Type", "attachment_format_unsupported", error.message);
    case attachments::ErrorCode::TooLarge:
      return ReplyError(response, "413 Payload Too Large", "attachment_too_large", error.message);
    case attachments::ErrorCode::Unreadable:
      return ReplyError(response, "422 Unprocessable Content", "attachment_unreadable", error.message);
    case attachments::ErrorCode::NoText:
      return ReplyError(response, "422 Unprocessable Content", "attachment_no_text", error.message);
    case attachments::ErrorCode::Quota:
      return ReplyError(response, "409 Conflict", "attachment_quota_exceeded", error.message);
    case attachments::ErrorCode::Unavailable:
      return ReplyError(response, "503 Service Unavailable", "attachment_unavailable", error.message);
  }
}
inline bool PopulateServiceErrorEvent(notify::Event &event, const HttpRequest *request,
                                      notify::SourceLocation location, int http_status,
                                      const std::string &db_code, const std::string &sql_state,
                                      notify::ErrorOrigin origin, bool is_internal, const char *domain)
{
  event.location = location;
  event.http_status = http_status;
  event.db_code = db_code;
  event.sql_state = sql_state;
  if (request)
  {
    event.http_method = request->method;
    event.http_path = notify::StripQueryString(request->path);
  }
  if (origin == notify::ErrorOrigin::MySql)
  {
    event.severity = notify::Severity::Critical;
    event.event_code = "mysql_unavailable";
    event.component = "db";
    event.summary = std::string("MySQL operation failed during ") + domain + " request";
    return true;
  }
  if (origin == notify::ErrorOrigin::Redis)
  {
    event.severity = notify::Severity::Critical;
    event.event_code = "redis_unavailable";
    event.component = "db";
    event.summary = std::string("Redis operation failed during ") + domain + " request";
    return true;
  }
  if (is_internal || origin == notify::ErrorOrigin::Internal)
  {
    event.severity = notify::Severity::Critical;
    event.event_code = "unhandled_internal_error";
    event.component = domain;
    event.summary = std::string("Internal error in ") + domain + " service";
    return true;
  }
  return false;
}
inline void ReportAuthError(notify::Service *notifications, const HttpRequest *request,
                            const auth::Error &error, int http_status) noexcept
{
  if (!notifications) return;
  using C = auth::ErrorCode;
  switch (error.code)
  {
    case C::InvalidRequest:
    case C::Unauthenticated:
    case C::Forbidden:
    case C::InvalidCredentials:
    case C::ReauthenticationRequired:
    case C::InvalidCode:
    case C::NotFound:
    case C::Conflict:
    case C::SessionChanged:
    case C::RegistrationClosed:
    case C::TurnstileFailed:
    case C::ChatCredentialDisabled:
    case C::ChatCredentialRequired:
    case C::RateLimited:
      return;
    default:
      break;
  }

  notify::Event event;
  const auto location = error.location.Empty() ? CHAT_NOTIFY_LOC : error.location;
  if (!PopulateServiceErrorEvent(event, request, location, http_status,
                                 error.db_code, error.sql_state,
                                 error.origin, error.code == C::Internal, "auth"))
  {
    if (error.origin == notify::ErrorOrigin::Turnstile ||
        error.code == C::TurnstileUnavailable ||
        error.code == C::ChatCredentialUnavailable)
    {
      event.severity = notify::Severity::Warning;
      event.event_code = "turnstile_unavailable";
      event.component = "auth";
      event.summary = "Cloudflare Turnstile verification service unavailable";
    }
    else if (error.origin == notify::ErrorOrigin::Smtp)
    {
      event.severity = notify::Severity::Warning;
      event.event_code = "email_delivery_failed";
      event.component = "auth";
      event.summary = "SMTP email delivery failed";
    }
    else
    {
      return;
    }
  }

  notifications->Report(std::move(event));
}
inline void ReportHistoryError(notify::Service *notifications, const HttpRequest *request,
                               const history::Error &error, int http_status) noexcept
{
  if (!notifications) return;
  using C = history::ErrorCode;
  switch (error.code)
  {
    case C::InvalidRequest:
    case C::NotFound:
    case C::Conflict:
    case C::AdmissionRejected:
      return;
    default:
      break;
  }

  notify::Event event;
  const auto location = error.location.Empty() ? CHAT_NOTIFY_LOC : error.location;
  if (!PopulateServiceErrorEvent(event, request, location, http_status,
                                 error.db_code, error.sql_state,
                                 error.origin, error.code == C::Internal, "history"))
    return;

  notifications->Report(std::move(event));
}
inline void AuthError(const std::shared_ptr<HttpResponse> &response, const auth::Error &error,
                      notify::Service *notifications = nullptr, const HttpRequest *request = nullptr)
{
  using C = auth::ErrorCode;
  const char *status = "503 Service Unavailable", *code = "unavailable";
  int status_code = 503;
  switch (error.code)
  {
    case C::InvalidRequest: status = "400 Bad Request"; code = "invalid_request"; status_code = 400; break;
    case C::Unauthenticated: status = "401 Unauthorized"; code = "unauthenticated"; status_code = 401; break;
    case C::Forbidden: status = "403 Forbidden"; code = "forbidden"; status_code = 403; break;
    case C::InvalidCredentials: status = "401 Unauthorized"; code = "invalid_credentials"; status_code = 401; break;
    case C::ReauthenticationRequired: status = "403 Forbidden"; code = "reauthentication_required"; status_code = 403; break;
    case C::InvalidCode: status = "400 Bad Request"; code = "invalid_code"; status_code = 400; break;
    case C::NotFound: status = "404 Not Found"; code = "not_found"; status_code = 404; break;
    case C::Conflict: status = "409 Conflict"; code = "conflict"; status_code = 409; break;
    case C::SessionChanged: status = "409 Conflict"; code = "session_changed"; status_code = 409; break;
    case C::RegistrationClosed: status = "403 Forbidden"; code = "registration_closed"; status_code = 403; break;
    case C::TurnstileFailed: status = "403 Forbidden"; code = "turnstile_failed"; status_code = 403; break;
    case C::TurnstileUnavailable: code = "turnstile_unavailable"; response->SetHeader("Retry-After", "1"); break;
    case C::ChatCredentialDisabled: status = "403 Forbidden"; code = "chat_credential_disabled"; status_code = 403; break;
    case C::ChatCredentialRequired: status = "403 Forbidden"; code = "chat_credential_required"; status_code = 403; break;
    case C::ChatCredentialUnavailable: code = "chat_credential_unavailable"; response->SetHeader("Retry-After", "1"); break;
    case C::RateLimited:
      status = "429 Too Many Requests"; code = "rate_limited"; status_code = 429;
      if (error.retry_after) response->SetHeader("Retry-After", std::to_string(error.retry_after->count()));
      break;
    case C::Timeout: status = "504 Gateway Timeout"; code = "timeout"; status_code = 504; break;
    case C::OutcomeUnknown: code = "outcome_unknown"; break;
    case C::Internal: status = "500 Internal Server Error"; code = "internal"; status_code = 500; break;
    case C::Unavailable: break;
  }
  ReportAuthError(notifications, request, error, status_code);
  ReplyError(response, status, code, error.message);
}
inline void HistoryError(const std::shared_ptr<HttpResponse> &response, const history::Error &error,
                         notify::Service *notifications = nullptr, const HttpRequest *request = nullptr)
{
  using C = history::ErrorCode;
  const char *status = "503 Service Unavailable", *code = "unavailable";
  int status_code = 503;
  switch (error.code)
  {
    case C::InvalidRequest: status = "400 Bad Request"; code = "invalid_request"; status_code = 400; break;
    case C::NotFound: status = "404 Not Found"; code = "not_found"; status_code = 404; break;
    case C::Conflict: status = "409 Conflict"; code = "conflict"; status_code = 409; break;
    case C::ReplyChanged:
      return ReplyError(response, "409 Conflict", "conflict", error.message, "reply_changed");
    case C::CannotContinue:
      return ReplyError(response, "400 Bad Request", "invalid_request", error.message, "cannot_continue");
    case C::ModelQueueFull:
      return ReplyError(response, "503 Service Unavailable", "unavailable", error.message, "model_queue_full");
    case C::AdmissionRejected: status = "503 Service Unavailable"; code = "unavailable"; status_code = 503; break;
    case C::Timeout: status = "504 Gateway Timeout"; code = "timeout"; status_code = 504; break;
    case C::OutcomeUnknown: code = "outcome_unknown"; break;
    case C::Internal: status = "500 Internal Server Error"; code = "internal"; status_code = 500; break;
    case C::Unavailable: break;
  }
  ReportHistoryError(notifications, request, error, status_code);
  ReplyError(response, status, code, error.message);
}
inline std::string Header(const HttpRequest &request, const std::string &name)
{
  std::string result;
  for (const auto &entry : request.headers)
    if (entry.first == name) { if (!result.empty()) throw std::invalid_argument("重复请求头"); result = entry.second; }
  return result;
}
inline Json Body(const HttpRequest &request, std::initializer_list<const char *> fields)
{
  auto body = Json::parse(request.body);
  if (!body.is_object()) throw std::invalid_argument("body");
  for (const auto &entry : body.items())
    if (std::find(fields.begin(), fields.end(), entry.key()) == fields.end()) throw std::invalid_argument("field");
  return body;
}
inline std::string String(const Json &body, const char *key)
{
  auto value = body.at(key).get<std::string>();
  if (value.size() > 80000) throw std::invalid_argument("length");
  return value;
}
inline std::string TurnstileToken(const Json &body)
{
  const auto token = body.find("turnstile_token");
  return token != body.end() && token->is_string() ? token->get<std::string>() : "";
}
inline std::uint64_t Number(const std::string &value)
{
  if (value.empty() || value.size() > 20 || value.find_first_not_of("0123456789") != value.npos) throw std::invalid_argument("number");
  auto result = std::stoull(value);
  if (!result) throw std::invalid_argument("number");
  return result;
}
inline std::uint64_t Id(const Json &body, const char *key)
{ return Number(String(body, key)); }
inline int HexDigit(char digit)
{
  if (digit >= '0' && digit <= '9') return digit - '0';
  if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
  if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
  return -1;
}

inline std::string DecodeQuery(const std::string &value)
{
  std::string decoded;
  for (std::size_t i = 0; i < value.size(); ++i)
  {
    if (value[i] == '%')
    {
      if (i + 2 >= value.size()) throw std::invalid_argument("query");
      const auto high = HexDigit(value[i + 1]);
      const auto low = HexDigit(value[i + 2]);
      if (high < 0 || low < 0) throw std::invalid_argument("query");
      decoded.push_back(static_cast<char>(high * 16 + low));
      i += 2;
    }
    else
      decoded.push_back(value[i] == '+' ? ' ' : value[i]);
  }
  return decoded;
}

inline void ValidateUtf8(const std::string &value) { Json(value).dump(); }

inline Json Query(const HttpRequest &request, std::initializer_list<const char *> fields)
{
  Json query = Json::object();
  auto mark = request.path.find('?');
  if (mark == std::string::npos) return query;
  auto text = request.path.substr(mark + 1);
  std::size_t start = 0;
  while (start < text.size())
  {
    auto end = text.find('&', start);
    auto part = text.substr(start, end == text.npos ? end : end - start);
    auto equal = part.find('=');
    auto key = part.substr(0, equal);
    if (equal == part.npos || query.contains(key) || std::find(fields.begin(), fields.end(), key) == fields.end()) throw std::invalid_argument("query");
    query[key] = part.substr(equal + 1);
    if (end == text.npos) break;
    start = end + 1;
  }
  return query;
}
inline std::int64_t Millis(auth::TimePoint value)
{ return std::chrono::duration_cast<std::chrono::milliseconds>(value.time_since_epoch()).count(); }
inline Json User(const auth::User &user)
{ return {{"id", std::to_string(user.id)}, {"username", user.username}, {"email", user.email ? Json(*user.email) : Json(nullptr)}}; }
inline Json Conversation(const history::Conversation &value)
{
  return {{"id", std::to_string(value.id)}, {"title", value.title},
          {"current_message_id", value.current_message_id ? Json(std::to_string(*value.current_message_id)) : Json(nullptr)},
          {"active_message_id", value.active_message_id ? Json(std::to_string(*value.active_message_id)) : Json(nullptr)},
          {"created_at", Millis(value.created_at)}, {"updated_at", Millis(value.updated_at)}};
}
inline Json Attachment(const attachments::Item &file)
{
  return {{"id", std::to_string(file.id)}, {"name", file.name}, {"mime_type", file.mime_type},
          {"size", file.size}, {"text_available", file.text_available}};
}
inline Json Message(const history::Message &value)
{
  auto state = value.state == history::MessageState::Completed ? "completed" : value.state == history::MessageState::Interrupted ? "interrupted" : value.state == history::MessageState::Failed ? "failed" : "generating";
  Json result = {{"id", std::to_string(value.id)}, {"role", value.role == history::Role::User ? "user" : "assistant"},
          {"parent_id", value.parent_id ? Json(std::to_string(*value.parent_id)) : Json(nullptr)},
          {"created_at", Millis(value.created_at)},
          {"state", state}, {"content", value.content}, {"reasoning", value.reasoning}, {"finish_reason", value.finish_reason},
          {"error", value.error}, {"interrupted", value.state != history::MessageState::Completed},
          {"truncated", value.finish_reason == "length"}};
  if (value.role == history::Role::Assistant && !value.generation_model.provider.empty() && !value.generation_model.model.empty())
  {
    result["provider"] = value.generation_model.provider;
    result["model"] = value.generation_model.model;
    if (!value.generation_model.reasoning_effort.empty())
      result["reasoning_effort"] = value.generation_model.reasoning_effort;
  }
  if (value.versions)
    result["versions"] = {{"index", value.versions->index}, {"total", value.versions->total},
        {"previous_id", value.versions->previous_id ? Json(std::to_string(*value.versions->previous_id)) : Json(nullptr)},
        {"next_id", value.versions->next_id ? Json(std::to_string(*value.versions->next_id)) : Json(nullptr)}};
  if (!value.attachments.empty())
  {
    auto files = Json::array();
    for (const auto &entry : value.attachments)
    {
      auto file = Attachment(entry.item);
      file["mode"] = attachments::ModeName(entry.mode);
      files.push_back(std::move(file));
    }
    result["attachments"] = std::move(files);
  }
  return result;
}
inline Json ConversationView(const history::ConversationView &view)
{
  Json messages = Json::array();
  for (const auto &message : view.messages) messages.push_back(Message(message));
  return {{"conversation", Conversation(view.conversation)}, {"messages", messages}};
}
inline bool Prepare(const HttpRequest &request, const std::shared_ptr<HttpResponse> &response, const AuthHttpConfig &config,
                    RequestBody body = RequestBody::Json)
{
  response->SetHeader("Cache-Control", "no-store");
  try
  {
    auto origin = Header(request, "origin");
    auto host = Header(request, "host");
    auto expected = std::string(config.secure_cookie ? "https://" : "http://") + host;
    if (!origin.empty())
    {
      // 浏览器的同源判断基于外部 URL，不受反向代理改写 Host 或终止 TLS 影响。
      // Sec- 请求头由浏览器控制；其他来源及旧客户端继续校验 Origin。
      auto same_origin = Header(request, "sec-fetch-site") == "same-origin";
      if (!same_origin && origin != expected && std::find(config.allowed_origins.begin(), config.allowed_origins.end(), origin) == config.allowed_origins.end())
      { ReplyError(response, "403 Forbidden", "origin_rejected", "请求来源未获允许。"); return false; }
      response->SetHeader("Access-Control-Allow-Origin", origin);
      response->SetHeader("Access-Control-Allow-Credentials", "true");
      response->SetHeader("Vary", "Origin");
    }
    if (request.method == "OPTIONS")
    {
      response->SetHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
      response->SetHeader("Access-Control-Allow-Headers", "Content-Type, X-Chat-Request, X-Chat-Session");
      response->Reply("204 No Content", "");
      return false;
    }
    if (request.method != "GET")
    {
      const auto type = Header(request, "content-type");
      const bool valid_type = body == RequestBody::Binary ? type == "application/octet-stream"
                                                         : type.rfind("application/json", 0) == 0;
      if (Header(request, "x-chat-request") != "1" || !valid_type)
      { ReplyError(response, "403 Forbidden", "csrf_rejected", "请求缺少安全校验信息。"); return false; }
    }
    return true;
  }
  catch (const std::invalid_argument &) { ReplyError(response, "400 Bad Request", "invalid_request", "请求头无效。"); return false; }
}
inline void ReportUnhandledInternalError(notify::Service *notifications, const HttpRequest *request,
                                         notify::SourceLocation location) noexcept
{
  if (!notifications) return;
  notify::Event event;
  event.severity = notify::Severity::Critical;
  event.event_code = "unhandled_internal_error";
  event.component = "http";
  event.location = location;
  event.summary = "Unhandled exception while handling HTTP request";
  if (request)
  {
    event.http_method = request->method;
    event.http_path = notify::StripQueryString(request->path);
  }
  event.http_status = 500;
  notifications->Report(std::move(event));
}
template<class F> void Safely(const std::shared_ptr<HttpResponse> &response, F action,
                              notify::Service *notifications = nullptr, const HttpRequest *request = nullptr)
{
  try { action(); }
  catch (const auth::Error &error) { AuthError(response, error, notifications, request); }
  catch (const history::Error &error) { HistoryError(response, error, notifications, request); }
  catch (const attachments::Error &error) { AttachmentError(response, error); }
  catch (const storage::StorageError &)
  { AttachmentError(response, {attachments::ErrorCode::Unavailable, "暂时无法读取或保存附件。"}); }
  catch (const db::Error &error)
  {
    if (notifications)
    {
      notify::Event event;
      if (PopulateServiceErrorEvent(event, request, error.location, 503, db::FormatDbCode(error), error.sql_state,
                                    error.origin, false, "http"))
        notifications->Report(std::move(event));
    }
    ReplyError(response, "503 Service Unavailable", "unavailable", "数据服务暂不可用，请重试。");
  }
  catch (const Json::exception &) { ReplyError(response, "400 Bad Request", "invalid_request", "请求参数无效。"); }
  catch (const std::invalid_argument &) { ReplyError(response, "400 Bad Request", "invalid_request", "请求参数无效。"); }
  catch (const std::out_of_range &) { ReplyError(response, "400 Bad Request", "invalid_request", "请求参数无效。"); }
  catch (...)
  {
    ReportUnhandledInternalError(notifications, request, CHAT_NOTIFY_LOC);
    ReplyError(response, "500 Internal Server Error", "internal", "处理请求失败，请稍后重试。");
  }
}
template<class T> T Take(auth::Result<T> result)
{
  if (auto *error = std::get_if<auth::Error>(&result)) throw *error;
  return std::get<T>(std::move(result));
}
template<class T> T HistoryTake(history::Result<T> result)
{
  if (auto *error = std::get_if<history::Error>(&result)) throw *error;
  return std::get<T>(std::move(result));
}
} // namespace chat::detail
