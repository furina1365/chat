#include "ChatRoutes.hpp"
#include "ChatOutput.hpp"
#include "ChatQuota.hpp"
#include "ChatRequest.hpp"
#include "HttpSupport.hpp"
#include "ai/ModelManager.hpp"
#include "auth/Auth.hpp"
#include "generation/Generation.hpp"
#include "history/History.hpp"
#include "http/HttpRouter.hpp"
#include "quota/Ledger.hpp"

namespace chat
{
namespace
{
history::ReasoningMode ReasoningModeFor(const HttpRequest &request)
{
  return detail::Header(request, "x-chat-reasoning") == "lazy"
      ? history::ReasoningMode::Lazy : history::ReasoningMode::Full;
}
} // namespace

void RegisterChatRoutes(HttpRouter &router, auth::Auth &auth, history::History &history,
                        const ai::ModelManager &models, const quota::Ledger &quota,
                        generation::Generation &service, SubmitTask business_tasks,
                        const AuthHttpConfig &config)
{
  using detail::Json;
  auto route = [&](const char *method, const char *path, AuthenticatedHandler handler) {
    router.Add(method, path, ApiHandler(auth, business_tasks, config, Access::Authenticated, std::move(handler)));
  };
  route("GET", "/api/token-usage", [&quota](const auto &context, const auto &, const auto &response) {
    try
    {
      const auto usage = quota.Read(context.user_id);
      response->Reply("200 OK", Json{{"personal", detail::TokenUsage(usage.personal)}, {"site", detail::TokenUsage(usage.site)}}.dump());
    }
    catch (const db::Error &error)
    {
      detail::ReplyQuotaError(response, false, quota::Unavailable(error), quota.Notifications(), "GET", "/api/token-usage");
    }
  });
  route("GET", "/api/models", [&models](const auto &, const auto &, const auto &response) {
    Json items = Json::array();
    for (const auto &model : models.List())
    {
      Json item{{"provider", model.provider}, {"model", model.model}};
      if (model.supports_reasoning_effort) item["reasoning_efforts"] = {"high", "max"};
      if (model.supports_image_input) item["supports_image_input"] = true;
      items.push_back(std::move(item));
    }
    response->Reply("200 OK", Json{{"models", items}}.dump());
  });
  route("POST", "/api/conversations", [&history](const auto &context, const auto &request, const auto &response) {
    auto body = detail::Body(request, {"title"});
    auto conversation = detail::HistoryTake(history.Create(context.user_id, detail::String(body, "title")));
    response->Reply("201 Created", Json{{"conversation", detail::Conversation(conversation)}}.dump());
  });
  route("GET", "/api/conversations", [&history](const auto &context, const auto &request, const auto &response) {
    const auto query = detail::Query(request, {"q", "limit", "before_updated_at", "before_id"});
    const auto title_query = detail::DecodeQuery(query.value("q", std::string{}));
    detail::ValidateUtf8(title_query);
    std::optional<history::ConversationCursor> before;
    if (query.contains("before_updated_at") || query.contains("before_id"))
      before = history::ConversationCursor{history::TimePoint(std::chrono::milliseconds(detail::Id(query, "before_updated_at"))), detail::Id(query, "before_id")};
    const auto limit = query.contains("limit") ? detail::Id(query, "limit") : 50;
    auto page = detail::HistoryTake(history.List(context.user_id, limit, before, title_query));
    Json items = Json::array();
    for (const auto &item : page.items) items.push_back(detail::Conversation(item));
    Json next = nullptr;
    if (page.next) next = {{"before_updated_at", std::to_string(detail::Millis(page.next->updated_at))}, {"before_id", std::to_string(page.next->id)}};
    response->Reply("200 OK", Json{{"items", items}, {"next", next}}.dump());
  });
  route("GET", "/api/conversation", [&history, &models](const auto &context, const auto &request, const auto &response) {
    auto query = detail::Query(request, {"id", "sync"});
    const auto sync = query.value("sync", std::string{});
    if (query.contains("sync") && sync.empty()) throw std::invalid_argument("sync");
    auto view = detail::HistoryTake(history.GetView(context.user_id, detail::Id(query, "id"), sync, ReasoningModeFor(request)));
    response->Reply("200 OK", detail::ConversationView(view, models).dump());
  });
  route("GET", "/api/conversation/reasoning", [&history](const auto &context, const auto &request, const auto &response) {
    auto query = detail::Query(request, {"conversation_id", "message_id"});
    const auto id = detail::Id(query, "message_id");
    auto reasoning = detail::HistoryTake(history.Reasoning(context.user_id, detail::Id(query, "conversation_id"), id));
    response->Reply("200 OK", Json{{"message_id", std::to_string(id)}, {"reasoning", std::move(reasoning)}}.dump());
  });
  route("POST", "/api/conversation/select", [&history, &models](const auto &context, const auto &request, const auto &response) {
    auto body = detail::Body(request, {"conversation_id", "message_id"});
    auto view = detail::HistoryTake(history.SelectReply(context.user_id, detail::Id(body, "conversation_id"),
                                                        detail::Id(body, "message_id"), ReasoningModeFor(request)));
    response->Reply("200 OK", detail::ConversationView(view, models).dump());
  });
  route("POST", "/api/conversation/rename", [&history](const auto &context, const auto &request, const auto &response) {
    auto body = detail::Body(request, {"conversation_id", "title"});
    detail::HistoryTake(history.Rename(context.user_id, detail::Id(body, "conversation_id"), detail::String(body, "title")));
    response->Reply("200 OK", "{\"ok\":true}");
  });
  route("POST", "/api/conversation/delete", [&history](const auto &context, const auto &request, const auto &response) {
    auto body = detail::Body(request, {"conversation_id"});
    detail::HistoryTake(history.Remove(context.user_id, detail::Id(body, "conversation_id")));
    response->Reply("200 OK", "{\"ok\":true}");
  });
  route("GET", "/api/conversation/messages", [&history](const auto &context, const auto &request, const auto &response) {
    auto query = detail::Query(request, {"conversation_id", "limit", "before"});
    auto page = detail::HistoryTake(history.ListMessages(context.user_id, detail::Id(query, "conversation_id"),
        query.contains("limit") ? detail::Id(query, "limit") : 200, query.contains("before") ? std::optional<history::MessageId>(detail::Id(query, "before")) : std::nullopt));
    Json items = Json::array();
    for (const auto &message : page.items) items.push_back(detail::Message(message));
    response->Reply("200 OK", Json{{"items", items}, {"next_before", page.next_before ? Json(std::to_string(*page.next_before)) : Json(nullptr)}}.dump());
  });
  route("GET", "/api/conversation/context", [&history](const auto &context, const auto &request, const auto &response) {
    auto query = detail::Query(request, {"conversation_id", "last_message_id"});
    auto messages = detail::HistoryTake(history.Context(context.user_id, detail::Id(query, "conversation_id"), detail::Id(query, "last_message_id")));
    Json items = Json::array();
    for (const auto &message : messages) items.push_back(detail::Message(message));
    response->Reply("200 OK", Json{{"items", items}}.dump());
  });

  route("POST", "/api/chat/stop", [&service](const auto &context, const auto &request, const auto &response) {
    auto body = detail::Body(request, {"conversation_id", "request_id"});
    const auto conversation = detail::Id(body, "conversation_id");
    const auto request_id = detail::String(body, "request_id");
    if (!service.Stop(context, conversation, request_id))
    {
      detail::ReplyError(response, "404 Not Found", "not_found", "生成任务不存在或已结束。");
      return;
    }
    response->Reply("200 OK", "{\"ok\":true}");
  });
  route("POST", "/api/chat", [&service, notifications = config.notifications](
      const auto &context, const HttpRequest &http_request, const auto &response) {
    auto body = detail::Body(http_request, {"conversation_id", "request_id", "provider", "model", "stream",
                                           "content", "regenerate_message_id", "reasoning_effort",
                                           "continue_message_id", "continue_from", "attachments"});
    const auto stream = body.value("stream", true);
    const auto command = detail::ReadCommand(body);
    auto output = std::make_shared<detail::ChatOutput>(response, stream, notifications);
    try
    {
      service.Start(context, command, std::move(output));
    }
    catch (const generation::QueueFull &)
    {
      detail::ReplyError(response, "503 Service Unavailable", "unavailable",
                         "模型任务队列已满，请稍后重试。", "model_queue_full");
    }
  });
}
} // namespace chat
