#include "Chat.hpp"
#include "ai/ModelManager.hpp"
#include "http/HttpRouter.hpp"
#include "src/AuthRoutes.hpp"
#include "src/AdminRoutes.hpp"
#include "src/ChatAttachmentRoutes.hpp"
#include "src/ChatRoutes.hpp"
#include "src/ChatWorkers.hpp"
#include "src/Frontend.hpp"
#include "src/HttpSupport.hpp"
#include "src/LibraryRoutes.hpp"
#include "auth/Auth.hpp"
#include "attachments/Store.hpp"
#include "common/BuildInfo.hpp"
#include "db/src/Support.hpp"
#include "history/History.hpp"
#include "library/Library.hpp"
#include "notify/Notify.hpp"
#include "quota/Ledger.hpp"

#include <nlohmann/json.hpp>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string_view>

namespace
{
  using Json = nlohmann::json;

  void Reject(const std::shared_ptr<HttpResponse> &response,
              const std::string &status, const std::string &message)
  {
    response->Reply(status, Json{{"error", message}}.dump());
  }

  bool HasVersionQuery(const std::string &full_path, std::size_t query_pos)
  {
    if (query_pos == std::string::npos)
      return false;
    std::size_t pos = query_pos + 1;
    while (pos < full_path.size())
    {
      const auto amp = full_path.find('&', pos);
      const auto end = amp == std::string::npos ? full_path.size() : amp;
      if (end - pos > 2 && full_path.compare(pos, 2, "v=") == 0)
        return true;
      if (amp == std::string::npos)
        break;
      pos = amp + 1;
    }
    return false;
  }

  void InsertBuildTag(std::string &html)
  {
    constexpr std::string_view marker = "<!-- CHAT_BUILD_TAG -->";
    static const std::string tag = []
    {
      std::string escaped;
      for (const char ch : build::Tag())
      {
        switch (ch)
        {
          case '&': escaped += "&amp;"; break;
          case '<': escaped += "&lt;"; break;
          case '>': escaped += "&gt;"; break;
          default: escaped += ch; break;
        }
      }
      return escaped;
    }();

    for (auto pos = html.find(marker); pos != std::string::npos; pos = html.find(marker, pos + tag.size()))
      html.replace(pos, marker.size(), tag);
  }
}

namespace chat::detail
{
  void ServeFrontendFile(const HttpRequest &request, const std::shared_ptr<HttpResponse> &response,
                         const std::filesystem::path &frontend)
  {
    struct Asset
    {
      std::string filename;
      std::string content_type;
    };
    static const std::map<std::string, Asset> files{
        {"/", {"index.html", "text/html; charset=utf-8"}},
        {"/index.html", {"index.html", "text/html; charset=utf-8"}},
        {"/admin", {"admin.html", "text/html; charset=utf-8"}},
        {"/admin/", {"admin.html", "text/html; charset=utf-8"}},
        {"/src/admin.js", {"src/admin.js", "text/javascript; charset=utf-8"}},
        {"/src/admin.css", {"src/admin.css", "text/css; charset=utf-8"}},
        {"/src/app.js", {"src/app.js", "text/javascript; charset=utf-8"}},
        {"/src/styles.css", {"src/styles.css", "text/css; charset=utf-8"}},
        {"/src/library-tools.css", {"src/library-tools.css", "text/css; charset=utf-8"}},
        {"/vendor/markdown.js", {"vendor/markdown.js", "text/javascript; charset=utf-8"}},
        {"/vendor/library-tools.js", {"vendor/library-tools.js", "text/javascript; charset=utf-8"}},
        {"/vendor/katex.css", {"vendor/katex.css", "text/css; charset=utf-8"}},
        {"/assets/coast-day.webp", {"assets/coast-day.webp", "image/webp"}},
        {"/assets/coast-day-sm.webp", {"assets/coast-day-sm.webp", "image/webp"}},
        {"/assets/coast-night.webp", {"assets/coast-night.webp", "image/webp"}},
        {"/assets/coast-night-sm.webp", {"assets/coast-night-sm.webp", "image/webp"}},
        {"/favicon.svg", {"favicon.svg", "image/svg+xml"}}};
    const auto query_pos = request.path.find('?');
    const auto path = request.path.substr(0, query_pos);
    auto item = files.find(path);
    Asset asset;
    if (item != files.end())
      asset = item->second;
    else if (path.rfind("/c/", 0) == 0 && path.size() > 3 &&
             path.find_first_not_of("0123456789", 3) == path.npos)
      asset = {"index.html", "text/html; charset=utf-8"};
    else if (path.rfind("/vendor/fonts/", 0) == 0)
    {
      const auto name = path.substr(14);
      if (name.rfind("KaTeX_", 0) != 0 || name.size() < 12 ||
          name.substr(name.size() - 6) != ".woff2" || name.find("..") != name.npos ||
          name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.") != name.npos)
      {
        Reject(response, "404 Not Found", "页面不存在。");
        return;
      }
      asset = {"vendor/fonts/" + name, "font/woff2"};
    }
    else
    {
      Reject(response, "404 Not Found", "页面不存在。");
      return;
    }
    std::ifstream file(frontend / asset.filename, std::ios::binary);
    if (!file)
    {
      Reject(response, "404 Not Found", "前端文件不存在，请从项目根目录启动。");
      return;
    }
    std::string body((std::istreambuf_iterator<char>(file)), {});
    if (asset.filename == "index.html")
      InsertBuildTag(body);
    std::string cache_control = "no-cache";
    if (asset.content_type == "font/woff2")
      cache_control = "public, max-age=604800";
    else if (asset.content_type != "text/html; charset=utf-8" && HasVersionQuery(request.path, query_pos))
      cache_control = "public, max-age=31536000, immutable";
    response->SetHeader("Cache-Control", cache_control);
    response->Reply("200 OK", body, asset.content_type);
  }
}

int RunChatServer(const ServerConfig &config)
{
  ai::ModelManager models("config.json");
  db::MySql mysql(config.mysql);
  db::Redis redis(config.redis);
  {
    auto connection = db::Take(mysql.Acquire());
    for (const auto *table : {"users", "conversations", "messages", "turn_requests"})
      if (std::holds_alternative<db::Error>(connection.Query(std::string("SELECT 1 FROM ") + table + " LIMIT 0")))
        throw std::runtime_error("Database schema is not ready; import backend/db/schema.sql first");
  }
  {
    auto connection = db::Take(mysql.Acquire());
    if (std::holds_alternative<db::Error>(connection.Query("SELECT disabled FROM users LIMIT 0")))
      throw std::runtime_error("Import backend/db/migrations/20261114-admin.sql before starting");
    if (std::holds_alternative<db::Error>(connection.Query(
            "SELECT generation_id,model_provider,model_name,reasoning_effort,reasoning_prefix_unsupported FROM messages LIMIT 0")) ||
        std::holds_alternative<db::Error>(connection.Query(
            "SELECT replay_content_bytes,replay_reasoning_bytes,replay_finish_reason FROM turn_requests LIMIT 0")))
      throw std::runtime_error("Import backend/db/migrations/20261128-continue-reply.sql before starting");
    const auto guard = connection.Query("SELECT id FROM library_quota_guard WHERE id=1");
    if (std::holds_alternative<db::Error>(connection.Query("SELECT id FROM library_items LIMIT 0")) ||
        !std::holds_alternative<db::Rows>(guard) || std::get<db::Rows>(guard).values.empty())
      throw std::runtime_error("Import backend/db/migrations/20261206-library.sql before starting");
    if (std::holds_alternative<db::Error>(connection.Query("SELECT share_access FROM library_items LIMIT 0")))
      throw std::runtime_error("Import backend/db/migrations/20261206-share-permissions.sql before starting");
    if (std::holds_alternative<db::Error>(connection.Query("SELECT expires_at FROM library_items LIMIT 0")) ||
        std::holds_alternative<db::Error>(connection.Query("SELECT library_share_access FROM users LIMIT 0")))
      throw std::runtime_error("Import backend/db/migrations/20261206-share-settings.sql before starting");
    if (std::holds_alternative<db::Error>(connection.Query("SELECT storage_key FROM library_items LIMIT 0")) ||
        std::holds_alternative<db::Error>(connection.Query("SELECT storage_id FROM library_quota_guard LIMIT 0")))
      throw std::runtime_error("Import backend/db/migrations/20261206-storage.sql before starting");
    for (const auto *table : {"chat_attachments", "chat_message_attachments"})
      if (std::holds_alternative<db::Error>(connection.Query(std::string("SELECT 1 FROM ") + table + " LIMIT 0")))
        throw std::runtime_error("Import backend/db/migrations/20261206-chat-attachments.sql before starting");
  }
  notify::Service notifications(config.notifications, config.host, config.port);
  auth::Auth auth(mysql, redis, config.auth, &notifications);
  history::History history(mysql, config.generation_lease);
  library::Library library(mysql, config.library, notifications);
  attachments::Store attachment_store(mysql, config.library.storage_dir);
  quota::Ledger quota(redis, config.auth.key_namespace + ":token-quota", config.personal_token_quota,
                      config.site_token_quota, &notifications);
  chat::detail::ChatWorkers business(config.business_threads, config.business_queue_size);
  chat::detail::ChatWorkers turnstile(config.auth.turnstile.enabled ? 2 : 0, 8);
  chat::detail::ChatWorkers attachment_workers(1, 8);
  chat::detail::ChatWorkers workers(config.worker_threads, config.model_queue_size, true);
  chat::SubmitTask business_tasks = [&business](auto task) { return business.Submit(std::move(task)); };
  chat::SubmitTask turnstile_tasks = [&turnstile](auto task) { return turnstile.Submit(std::move(task)); };
  chat::SubmitTask attachment_tasks = [&attachment_workers](auto task) { return attachment_workers.Submit(std::move(task)); };
  chat::SubmitModelTask model_tasks = [&workers](auto task, auto authorize, const auto &response, bool stream)
  { return workers.Submit(std::move(task), authorize, response, stream); };
  chat::AuthHttpConfig http{config.cookie_name, config.secure_cookie, config.allowed_origins,
                            config.auth.session_idle_timeout, &notifications};
  HttpRouter router;
  chat::RegisterAuthRoutes(router, auth, business_tasks, turnstile_tasks, http, config.auth);
  chat::RegisterAdminRoutes(router, auth, business_tasks, turnstile_tasks, http, config.auth.turnstile.enabled);
  chat::RegisterChatRoutes(router, auth, history, models, quota, attachment_store, business_tasks, model_tasks, http);
  chat::RegisterChatAttachmentRoutes(router, auth, attachment_store, business_tasks, attachment_tasks, http);
  chat::RegisterLibraryRoutes(router, auth, library, business_tasks, http, config);
  if (config.enable_test_routes)
  {
    router.Add("GET", "/api/hello", [](const HttpRequest &, const auto &response)
    {
      response->Reply("200 OK", "Hello from C++ HTTP server\n", "text/plain; charset=utf-8");
    });
    router.Add("POST", "/api/echo", [](const HttpRequest &request, const auto &response)
    {
      response->Reply("200 OK", request.body, "text/plain; charset=utf-8");
    });
    router.Add("GET", "/api/test/error", [](const HttpRequest &, const auto &)
    {
      throw std::runtime_error("test internal error");
    });
  }
  router.SetFallback([http](const HttpRequest &request, const auto &response)
  {
    if (request.method == "OPTIONS")
      chat::detail::Prepare(request, response, http);
    else if (request.method == "GET")
      chat::detail::ServeFrontendFile(request, response, "frontend");
    else
      Reject(response, "405 Method Not Allowed", "不支持此请求方法或路径。");
  });

  // Run 返回后 IO 线程已经停止；在 HTTP server 析构前取消并回收所有模型任务。
  HttpServer server(config, [&router, &workers, &notifications](const HttpRequest &request, const auto &response) {
    chat::detail::Safely(response, [&] {
      workers.Track(response->cancelToken());
      router(request, response);
    }, &notifications, &request);
  });
  const auto host = config.host.find(':') == std::string::npos ? config.host : "[" + config.host + "]";
  std::cout << "AI chat: http://" << host << ":" << config.port << " (" << models.List().size()
            << " models, worker threads: " << config.worker_threads << ")" << std::endl;
  int result = server.Run();
  workers.Stop();
  turnstile.Stop();
  business.Stop();
  notifications.Stop();
  return result;
}
