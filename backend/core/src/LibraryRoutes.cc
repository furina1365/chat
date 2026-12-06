#include "LibraryRoutes.hpp"

#include "HttpSupport.hpp"
#include "auth/Auth.hpp"
#include "db/src/Support.hpp"
#include "http/HttpRouter.hpp"
#include "library/Library.hpp"
#include "library/ShareAddress.hpp"

#include <algorithm>
#include <string_view>
#include <utility>

namespace chat
{
namespace
{
using detail::Json;
using Response = std::shared_ptr<HttpResponse>;

int HexDigit(char digit)
{
  if (digit >= '0' && digit <= '9') return digit - '0';
  if (digit >= 'a' && digit <= 'f') return digit - 'a' + 10;
  if (digit >= 'A' && digit <= 'F') return digit - 'A' + 10;
  return -1;
}

std::string DecodeQuery(const std::string &value)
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

void ValidateUtf8(const std::string &value)
{
  Json(value).dump();
}

std::string UploadName(const Json &query)
{
  auto name = DecodeQuery(detail::String(query, "name"));
  if (name.empty() || name.size() > 255 ||
      std::any_of(name.begin(), name.end(), [](unsigned char byte) {
        return byte < 32 || byte == 127 || byte == '/' || byte == '\\';
      }))
    throw std::invalid_argument("name");
  ValidateUtf8(name);
  return name;
}

std::string TextPreview(std::string_view text)
{
  constexpr std::string_view whitespace = " \t\r\n\v\f";
  constexpr std::size_t max_characters = 48;
  const auto start = text.find_first_not_of(whitespace);
  if (start == text.npos) return "文本";
  auto line = text.substr(start);
  line = line.substr(0, line.find_first_of("\r\n"));
  line = line.substr(0, line.find_last_not_of(whitespace) + 1);
  std::string name;
  std::size_t characters = 0;
  for (const unsigned char byte : line)
  {
    if ((byte & 0xc0) != 0x80 && characters++ == max_characters)
    {
      name += "…";
      break;
    }
    name.push_back(byte < 32 || byte == 127 ? ' ' : static_cast<char>(byte));
  }
  return name;
}

Json ItemSummary(const library::Item &item)
{
  return {{"kind", item.kind}, {"name", item.name}, {"size", item.size}};
}

Json OwnerItem(const library::Item &item)
{
  auto value = ItemSummary(item);
  value["id"] = std::to_string(item.id);
  value["created_at"] = item.created_at;
  value["expires_at"] = item.expires_at ? Json(*item.expires_at) : Json(nullptr);
  value["access_override"] = item.access_override ? Json(library::ShareAccessName(*item.access_override)) : Json(nullptr);
  return value;
}

library::ShareAccess RequestedShareAccess(const Json &body, const char *key)
{
  const auto access = detail::String(body, key);
  if (access == "public") return library::ShareAccess::Public;
  if (access == "owner") return library::ShareAccess::Owner;
  throw std::invalid_argument("share access");
}

library::SharedItem ReadShare(library::Library &library, auth::Auth &auth, const AuthHttpConfig &http,
                             const HttpRequest &request, const std::string &token, bool include_content)
{
  try
  {
    return library.ReadShared(token, include_content);
  }
  catch (library::Error error)
  {
    if (error != library::Error::ShareLoginRequired) throw;
    const auto session = detail::SessionToken(request, http);
    if (session.empty()) throw;
    auto reader = auth.Authenticate(session, detail::Header(request, "user-agent"));
    if (const auto *failure = std::get_if<auth::Error>(&reader);
        failure && failure->code == auth::ErrorCode::Unauthenticated)
      throw;
    return library.ReadShared(token, include_content, detail::Take(std::move(reader)).user_id);
  }
}

std::string Attachment(const std::string &name)
{
  constexpr std::string_view digits = "0123456789ABCDEF";
  std::string encoded = "attachment; filename=\"download\"; filename*=UTF-8''";
  for (const unsigned char byte : name)
  {
    if ((byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
        (byte >= '0' && byte <= '9') || byte == '.' || byte == '_' || byte == '-' || byte == '~')
      encoded.push_back(static_cast<char>(byte));
    else
    {
      encoded.push_back('%');
      encoded.push_back(digits[byte >> 4]);
      encoded.push_back(digits[byte & 15]);
    }
  }
  return encoded;
}

void ReplyContent(const Response &response, const library::Content &content)
{
  response->SetHeader("X-Content-Type-Options", "nosniff");
  if (content.item.kind == "file")
  {
    response->SetHeader("Content-Disposition", Attachment(content.item.name));
    response->Reply("200 OK", content.bytes, "application/octet-stream");
  }
  else
    response->Reply("200 OK", content.bytes, "text/plain; charset=utf-8");
}

void ReplyLibraryError(const Response &response, library::Error error)
{
  switch (error)
  {
    case library::Error::NotFound:
      return detail::ReplyError(response, "404 Not Found", "not_found", "条目或分享链接不存在。");
    case library::Error::Conflict:
      return detail::ReplyError(response, "409 Conflict", "conflict", "上传标识已用于另一个条目。");
    case library::Error::AccountQuota:
      return detail::ReplyError(response, "409 Conflict", "library_quota_exceeded", "个人 Library 容量不足。");
    case library::Error::SiteQuota:
      return detail::ReplyError(response, "409 Conflict", "library_site_quota_exceeded", "全站 Library 容量不足。");
    case library::Error::ItemLimit:
      return detail::ReplyError(response, "409 Conflict", "library_item_limit", "已达到 Library 条目数量上限。");
    case library::Error::ShareLoginRequired:
      return detail::ReplyError(response, "401 Unauthorized", "share_login_required", "请登录后查看此分享。");
    case library::Error::ShareAccessDenied:
      return detail::ReplyError(response, "403 Forbidden", "share_access_denied", "当前账号没有访问权限。");
  }
}

void ReplyDatabaseError(const Response &response, const HttpRequest &request,
                        const db::Error &error, notify::Service *notifications)
{
  const bool timeout = error.code == db::ErrorCode::Timeout;
  if (notifications)
  {
    notify::Event event;
    if (detail::PopulateServiceErrorEvent(event, &request, error.location, timeout ? 504 : 503,
          db::FormatDbCode(error), error.sql_state, error.origin, false, "library"))
      notifications->Report(std::move(event));
  }
  if (error.code == db::ErrorCode::OutcomeUnknown)
    return detail::ReplyError(response, "503 Service Unavailable", "outcome_unknown", "操作结果暂未确认，请重新查看 Library。");
  if (timeout)
    return detail::ReplyError(response, "504 Gateway Timeout", "timeout", "Library 请求超时，请重试。");
  detail::ReplyError(response, "503 Service Unavailable", "unavailable", "Library 暂时无法使用，请稍后重试。");
}

void ReplyStorageError(const Response &response, const HttpRequest &request, notify::Service *notifications)
{
  if (notifications)
  {
    notify::Event event;
    event.severity = notify::Severity::Warning;
    event.event_code = "library_storage_unavailable";
    event.component = "library";
    event.summary = "Library file storage is unavailable";
    event.http_status = 503;
    event.http_method = request.method;
    event.http_path = notify::StripQueryString(request.path);
    notifications->Report(std::move(event));
  }
  detail::ReplyError(response, "503 Service Unavailable", "unavailable", "Library 暂时无法使用，请稍后重试。");
}
}

void RegisterLibraryRoutes(HttpRouter &router, auth::Auth &auth, library::Library &library,
                           const SubmitTask &submit, const AuthHttpConfig &http, const ServerConfig &config)
{
  const auto route = [&](Access access, AuthenticatedHandler handler, RequestBody body = RequestBody::Json) {
    return ApiHandler(auth, submit, http, access,
        [handler = std::move(handler), notifications = http.notifications](
            const auto &context, const auto &request, const auto &response) {
          try { handler(context, request, response); }
          catch (library::Error error) { ReplyLibraryError(response, error); }
          catch (const db::Error &error) { ReplyDatabaseError(response, request, error, notifications); }
          catch (const library::StorageError &) { ReplyStorageError(response, request, notifications); }
        }, SessionRenewal::Refresh, body);
  };

  router.Add("GET", "/api/library/items", route(Access::Authenticated,
      [&library](const auto &context, const auto &request, const auto &response) {
        const auto query = detail::Query(request, {"q", "before"});
        const auto search = DecodeQuery(query.value("q", std::string{}));
        if (search.size() > 255) throw std::invalid_argument("search");
        ValidateUtf8(search);
        std::optional<std::uint64_t> before;
        if (query.contains("before")) before = detail::Id(query, "before");
        const auto page = library.List(context.user_id, search, before);
        auto items = Json::array();
        for (const auto &item : page.items) items.push_back(OwnerItem(item));
        response->Reply("200 OK",
            Json{{"items", std::move(items)}, {"next_before", page.next_before ? Json(std::to_string(*page.next_before)) : Json(nullptr)},
                 {"used_bytes", page.used_bytes}, {"quota_bytes", page.quota_bytes},
                 {"max_file_bytes", library::MaxFileBytes}, {"max_text_bytes", library::MaxTextBytes},
                 {"default_access", library::ShareAccessName(page.default_access)},
                 {"retention_seconds", library.Retention().count()},
                 {"server_now", db::NowMs()}}.dump());
      }));

  router.Add("POST", "/api/library/items", route(Access::Authenticated,
      [&library](const auto &context, const auto &request, const auto &response) {
        const auto query = detail::Query(request, {"kind", "name", "request_id"});
        const auto kind = detail::String(query, "kind");
        const auto key = detail::String(query, "request_id");
        if ((kind != "file" && kind != "text") || key.empty() || key.size() > 80 ||
            key.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") != key.npos)
          throw std::invalid_argument("item");
        auto name = kind == "file" || query.contains("name") ? UploadName(query) : std::string{};
        const auto size = request.body.size();
        if (size > (kind == "text" ? library::MaxTextBytes : library::MaxFileBytes))
          return detail::ReplyError(response, "413 Payload Too Large", "payload_too_large", "Library 条目超过大小上限。");
        if (kind == "text")
        {
          if (request.body.empty()) throw std::invalid_argument("text");
          ValidateUtf8(request.body);
          if (name.empty()) name = TextPreview(request.body);
        }
        const auto item = library.Create(context.user_id, kind, name, key, request.body);
        response->Reply("201 Created", Json{{"item", OwnerItem(item)}}.dump());
      }, RequestBody::Binary));

  router.Add("GET", "/api/library/content", route(Access::Authenticated,
      [&library](const auto &context, const auto &request, const auto &response) {
        const auto id = detail::Id(detail::Query(request, {"id"}), "id");
        ReplyContent(response, library.Read(context.user_id, id));
      }));

  router.Add("POST", "/api/library/delete", route(Access::Authenticated,
      [&library](const auto &context, const auto &request, const auto &response) {
        library.Remove(context.user_id, detail::Id(detail::Body(request, {"id"}), "id"));
        response->Reply("200 OK", Json{{"ok", true}}.dump());
      }));

  router.Add("POST", "/api/library/settings", route(Access::Authenticated,
      [&library](const auto &context, const auto &request, const auto &response) {
        const auto access = RequestedShareAccess(detail::Body(request, {"default_access"}), "default_access");
        library.SetDefaultAccess(context.user_id, access);
        response->Reply("200 OK", Json{{"default_access", library::ShareAccessName(access)}}.dump());
      }));

  router.Add("POST", "/api/library/item/access", route(Access::Authenticated,
      [&library](const auto &context, const auto &request, const auto &response) {
        const auto body = detail::Body(request, {"id", "access"});
        const auto id = detail::Id(body, "id");
        if (!body.contains("access")) throw std::invalid_argument("share access");
        const auto access = body.at("access").is_null() ? std::nullopt : std::optional(RequestedShareAccess(body, "access"));
        library.SetItemAccess(context.user_id, id, access);
        response->Reply("200 OK", Json{{"access_override", access ? Json(library::ShareAccessName(*access)) : Json(nullptr)}}.dump());
      }));

  const auto share_json = [base = config.library.share_base_url, host = config.host,
                           port = config.port, direct_http = !http.secure_cookie](
      const library::ShareLink &share, const HttpRequest &request) {
    std::vector<std::string> lan;
    if (base.empty() && direct_http)
    {
      auto browser_origin = detail::Header(request, "origin");
      if (browser_origin.empty() || browser_origin == "null")
        browser_origin = detail::Header(request, "host");
      if (library::IsLocalShareAuthority(browser_origin))
        lan = library::LanShareOrigins(host, port);
    }
    return Json{{"token", share.token}, {"expires_at", share.expires_at}, {"server_now", db::NowMs()},
                {"share_base_url", base.empty() ? Json(nullptr) : Json(base)}, {"lan_origins", std::move(lan)},
                {"access", library::ShareAccessName(share.access)}};
  };

  router.Add("GET", "/api/library/share", route(Access::Authenticated,
      [&library, share_json](const auto &context, const auto &request, const auto &response) {
        const auto id = detail::Id(detail::Query(request, {"id"}), "id");
        const auto share = library.ActiveShare(context.user_id, id);
        response->Reply("200 OK", Json{{"share", share ? share_json(*share, request) : Json(nullptr)}}.dump());
      }));

  router.Add("POST", "/api/library/share", route(Access::Authenticated,
      [&library, share_json](const auto &context, const auto &request, const auto &response) {
        const auto body = detail::Body(request, {"id", "access"});
        const auto access = body.contains("access") ? std::optional(RequestedShareAccess(body, "access")) : std::nullopt;
        const auto share = library.Share(context.user_id, detail::Id(body, "id"), access);
        response->Reply("200 OK", share_json(share, request).dump());
      }));

  router.Add("GET", "/api/library/shared", route(Access::Public,
      [&library, &auth, http](const auto &, const auto &request, const auto &response) {
        const auto query = detail::Query(request, {"token", "download"});
        const auto token = query.value("token", std::string{});
        const bool download = query.contains("download");
        if (download && detail::String(query, "download") != "1") throw std::invalid_argument("download");
        if (token.size() != 64 || token.find_first_not_of("0123456789abcdef") != token.npos)
          throw library::Error::NotFound;
        const auto shared = ReadShare(library, auth, http, request, token, download);
        if (download)
          ReplyContent(response, shared.content);
        else
          response->Reply("200 OK", Json{{"item", ItemSummary(shared.content.item)}, {"expires_at", shared.expires_at},
                                         {"server_now", db::NowMs()}}.dump());
      }));
}
} // namespace chat
