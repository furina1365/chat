#include "Chat.hpp"
#include "ai/ModelManager.hpp"
#include "http/HttpRouter.hpp"
#include "src/AuthRoutes.hpp"
#include "src/AdminRoutes.hpp"
#include "src/ChatAttachmentRoutes.hpp"
#include "src/ChatRoutes.hpp"
#include "runtime/Workers.hpp"
#include "src/Frontend.hpp"
#include "src/HttpSupport.hpp"
#include "src/LibraryRoutes.hpp"
#include "src/ServerShutdown.hpp"
#include "auth/Auth.hpp"
#include "attachments/Store.hpp"
#include "db/Schema.hpp"
#include "generation/Generation.hpp"
#include "history/History.hpp"
#include "library/Library.hpp"
#include "notify/Notify.hpp"
#include "quota/Ledger.hpp"
#include "storage/Root.hpp"

#include <iostream>
#include <stdexcept>

int RunChatServer(const ServerConfig &config)
{
  ai::ModelManager models("config.json");
  db::MySql mysql(config.mysql);
  db::Redis redis(config.redis);
  db::ValidateSchema(mysql);
  notify::Service notifications(config.notifications, config.host, config.port);
  auth::Auth auth(mysql, redis, config.auth, &notifications);
  history::History history(mysql, config.generation_lease);
  const auto files = storage::OpenRoot(mysql, config.library.storage_dir, config.library.legacy_retention);
  library::Library library(mysql, config.library, notifications, files.library);
  attachments::Store attachment_store(mysql, files.attachments);
  quota::Ledger quota(redis, config.auth.key_namespace + ":token-quota", config.personal_token_quota,
                      config.site_token_quota, &notifications);
  runtime::Workers business(config.business_threads, config.business_queue_size);
  runtime::Workers turnstile(config.auth.turnstile.enabled ? 2 : 0, 8);
  runtime::Workers attachment_workers(1, 8);
  runtime::Workers workers(config.worker_threads, config.model_queue_size, true);
  chat::SubmitTask business_tasks = [&business](auto task) { return business.Submit(std::move(task)); };
  chat::SubmitTask turnstile_tasks = [&turnstile](auto task) { return turnstile.Submit(std::move(task)); };
  chat::SubmitTask attachment_tasks = [&attachment_workers](auto task) { return attachment_workers.Submit(std::move(task)); };
  runtime::Submit model_tasks = [&workers](auto task, auto reserved, const auto &cancel)
  { return workers.Submit(std::move(task), reserved, cancel); };
  generation::Generation generation(auth, history, models, quota, attachment_store, std::move(model_tasks));
  chat::AuthHttpConfig http{config.cookie_name, config.secure_cookie, config.allowed_origins,
                            config.auth.session_idle_timeout, &notifications};
  const HttpConfig listener{config.host, config.port, config.io_threads};
  HttpRouter router;
  chat::RegisterAuthRoutes(router, auth, business_tasks, turnstile_tasks, http, config.auth);
  chat::RegisterAdminRoutes(router, auth, business_tasks, turnstile_tasks, http, config.auth.turnstile.enabled);
  chat::RegisterChatRoutes(router, auth, history, models, quota, generation, business_tasks, http);
  chat::RegisterChatAttachmentRoutes(router, auth, attachment_store, business_tasks, attachment_tasks, http);
  chat::RegisterLibraryRoutes(router, auth, library, business_tasks, http, listener, config.library.share_base_url);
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
  using chat::detail::FrontendFiles;
#ifdef NDEBUG
  const FrontendFiles frontend("frontend", FrontendFiles::Mode::Preload);
#else
  const FrontendFiles frontend("frontend", FrontendFiles::Mode::OnDemand);
#endif
  router.SetFallback([http, &frontend](const HttpRequest &request, const auto &response)
  {
    if (request.method == "OPTIONS")
      chat::detail::Prepare(request, response, http);
    else if (request.method == "GET")
      frontend.Serve(request, response);
    else
      response->Reply("405 Method Not Allowed", R"({"error":"不支持此请求方法或路径。"})");
  });

  HttpServer server(listener, router, [&router, &workers, &notifications](const HttpRequest &request, const auto &response) {
    chat::detail::Safely(response, [&] {
      workers.Track(response->cancelToken());
      router(request, response);
    }, &notifications, &request);
  });
  const auto host = config.host.find(':') == std::string::npos ? config.host : "[" + config.host + "]";
  std::cout << "AI chat: http://" << host << ":" << config.port << " (" << models.List().size()
            << " models, worker threads: " << config.worker_threads << ")" << std::endl;
  const chat::detail::ServerShutdown shutdown{workers, turnstile, business, attachment_workers, notifications};
  return server.Run();
}
