#include "ChatRoutes.hpp"
#include "ChatGenerationResult.hpp"
#include "ChatProgress.hpp"
#include "ChatQuota.hpp"
#include "ChatReplay.hpp"
#include "ChatRequest.hpp"
#include "HttpSupport.hpp"
#include "LeaseRenewer.hpp"
#include "ai/ModelManager.hpp"
#include "attachments/Store.hpp"
#include "auth/Auth.hpp"
#include "common/AssistantText.hpp"
#include "common/Crypto.hpp"
#include "history/History.hpp"
#include "http/HttpRouter.hpp"
#include "notify/Notify.hpp"
#include "quota/Ledger.hpp"
#include <algorithm>
#include <iostream>
#include <optional>
#include <string_view>
#include <vector>

namespace chat
{
namespace detail
{
namespace
{
QuotaRejection MakeQuotaUnavailable(notify::Service *notifications, const db::Error &error,
                                    const char *http_method, const char *http_path)
{
  QuotaRejection rejection{"503 Service Unavailable", "token_usage_unavailable",
                           "暂时无法查询 Token 额度，请稍后重试。"};
  rejection.notifications = notifications;
  rejection.location = error.location.Empty() ? CHAT_NOTIFY_LOC : error.location;
  rejection.db_code = db::FormatDbCode(error);
  rejection.sql_state = error.sql_state;
  rejection.http_method = http_method;
  rejection.http_path = http_path;
  return rejection;
}
}

std::optional<QuotaRejection> CheckQuota(const std::function<quota::UsageSnapshot(bool)> &read,
                                         notify::Service *notifications)
{
  try
  {
    const auto exhausted = ExhaustedQuota(read(false));
    if (!exhausted)
      return std::nullopt;
    const bool site_exhausted = *exhausted == QuotaScope::Site;
    QuotaRejection rejection = site_exhausted
        ? QuotaRejection{"429 Too Many Requests", "site_token_quota_exceeded", "全站 Token 额度已用完。"}
        : QuotaRejection{"429 Too Many Requests", "personal_token_quota_exceeded", "个人 Token 额度已用完。"};
    if (site_exhausted)
    {
      rejection.notifications = notifications;
      rejection.location = CHAT_NOTIFY_LOC;
    }
    try
    {
      const auto usage = read(true);
      rejection.recover_at = QuotaForScope(usage, *exhausted).recover_at;
    }
    catch (const db::Error &) {} // The admission decision already succeeded.
    return rejection;
  }
  catch (const db::Error &error)
  {
    return MakeQuotaUnavailable(notifications, error, "POST", "/api/chat");
  }
}

void ReplyQuotaError(const std::shared_ptr<HttpResponse> &response, bool stream, const QuotaRejection &rejection)
{
  if (rejection.notifications)
  {
    if (std::string_view(rejection.code) == "site_token_quota_exceeded")
    {
      notify::Event event;
      event.severity = notify::Severity::Critical;
      event.event_code = "site_token_quota_exceeded";
      event.component = "quota";
      event.location = rejection.location.Empty() ? CHAT_NOTIFY_LOC : rejection.location;
      event.summary = "Site-wide 24-hour token quota exhausted";
      event.http_method = rejection.http_method ? rejection.http_method : "";
      event.http_path = rejection.http_path ? rejection.http_path : "";
      event.http_status = 429;
      rejection.notifications->Report(std::move(event));
    }
    else if (std::string_view(rejection.code) == "token_usage_unavailable")
    {
      notify::Event event;
      event.severity = notify::Severity::Critical;
      event.event_code = "redis_unavailable";
      event.component = "db";
      event.location = rejection.location.Empty() ? CHAT_NOTIFY_LOC : rejection.location;
      event.summary = "Redis unavailable while reading token quota usage";
      event.http_method = rejection.http_method ? rejection.http_method : "";
      event.http_path = rejection.http_path ? rejection.http_path : "";
      event.http_status = 503;
      event.db_code = rejection.db_code;
      event.sql_state = rejection.sql_state;
      rejection.notifications->Report(std::move(event));
    }
  }
  const auto body = QuotaErrorBody(rejection.code, rejection.message, rejection.recover_at);
  if (stream) response->SendEvent("error", body.dump(), true);
  else response->Reply(rejection.status, body.dump());
}
}

namespace
{
using detail::LeaseRenewer;
using detail::Json;
using detail::MakeQuotaUnavailable;
using detail::QuotaRejection;
using detail::ReplyQuotaError;

std::optional<QuotaRejection> CheckQuota(const quota::Ledger &quota, std::uint64_t user)
{
  return detail::CheckQuota([&](bool estimate_recovery) {
    return quota.Read(user, estimate_recovery);
  }, quota.Notifications());
}

void SettleUsage(const quota::Ledger &quota, const history::GenerationRef &generation,
                 const ai::Result<ai::ChatResponse> &result)
{
  const auto *reply = std::get_if<ai::ChatResponse>(&result);
  const auto *error = std::get_if<ai::Error>(&result);
  if (reply || error->upstream_called)
    quota.Settle(generation.user_id, generation.message_id, generation.generation_id,
                 reply ? reply->usage : error->usage);
}

history::Status FinishUnstarted(history::History &history, const history::GenerationRef &generation,
                                const history::Message &message,
                                history::MessageState state, const std::string &error)
{
  return history.Finish(generation,
                        {1, state, message.content, message.reasoning, message.finish_reason, error});
}

void ReportChatHistoryFailure(notify::Service *notifications, const char *event_code,
                              const history::GenerationModel &model, const char *summary,
                              const history::Error *error, notify::SourceLocation fallback_loc) noexcept
{
  if (!notifications) return;
  notifications->Report(detail::HistoryErrorEvent(model, event_code, summary, error, fallback_loc));
}

void ReportReplySaveFailed(notify::Service *notifications, const history::GenerationModel &model,
                           const char *summary, const history::Error *error,
                           notify::SourceLocation fallback_loc) noexcept
{
  ReportChatHistoryFailure(notifications, "reply_save_failed", model, summary, error, fallback_loc);
}

void ReportLeaseLost(notify::Service *notifications, const history::GenerationModel &model,
                     const history::Error *error, notify::SourceLocation fallback_loc) noexcept
{
  ReportChatHistoryFailure(notifications, "generation_lease_lost", model,
                           "Generation lease lost before completion", error, fallback_loc);
}

void ReportChatInternalError(notify::Service *notifications, const history::GenerationModel &model,
                             notify::SourceLocation location) noexcept
{
  if (!notifications) return;
  notify::Event event;
  event.severity = notify::Severity::Critical;
  event.event_code = "unhandled_internal_error";
  event.component = "http";
  event.location = location;
  event.summary = "Unhandled exception during chat generation";
  event.provider = model.provider;
  event.model = model.model;
  event.http_method = "POST";
  event.http_path = "/api/chat";
  event.http_status = 500;
  notifications->Report(std::move(event));
}

bool FinishIfCancelled(history::History &history, const history::GenerationRef &generation,
                       const history::Message &message, const HttpResponse &response,
                       bool manual_stop = false, notify::Service *notifications = nullptr)
{
  if (!response.cancelToken()->load())
    return false;
  const auto saved = FinishUnstarted(history, generation, message, history::MessageState::Interrupted,
                                     detail::InterruptionMessage(manual_stop, true));
  if (const auto *error = std::get_if<history::Error>(&saved))
  {
    ReportReplySaveFailed(notifications, message.generation_model,
                          "Failed to save interrupted chat turn", error, CHAT_NOTIFY_LOC);
    std::cerr << "Failed to save an interrupted turn\n";
  }
  return true;
}

void SendHistoryError(const std::shared_ptr<HttpResponse> &response, bool stream, const history::Error &error)
{
  if (stream)
    response->SendEvent("error", Json{{"code", "history_unavailable"}, {"error", error.message}}.dump(), true);
  else
    detail::HistoryError(response, error);
}

void ReportModelError(notify::Service *notifications, const history::GenerationModel &model,
                      const ai::Error &error, notify::SourceLocation fallback_loc) noexcept
{
  if (!notifications) return;
  if (auto event = detail::ModelErrorEvent(model, error, fallback_loc))
    notifications->Report(std::move(*event));
}

void ReportModelQueueFull(notify::Service *notifications, notify::SourceLocation location) noexcept
{
  if (!notifications) return;
  notify::Event event;
  event.severity = notify::Severity::Warning;
  event.event_code = "worker_queue_full";
  event.component = "http";
  event.location = location;
  event.summary = "Chat request rejected because model worker queue is full";
  event.http_method = "POST";
  event.http_path = "/api/chat";
  event.http_status = 503;
  notifications->Report(std::move(event));
}

void Generate(history::History &history, const quota::Ledger &quota, const history::GenerationRef &generation,
              history::Turn turn, const ai::ModelClient *client, ai::ChatRequest request,
              bool stream, const std::shared_ptr<HttpResponse> &response,
              const std::shared_ptr<LeaseRenewer::Handle> &lease, bool credential_enabled,
              notify::Service *notifications)
{
  const auto conversation = generation.conversation_id;
  if (response->cancelToken()->load())
  {
    lease->Stop();
    FinishIfCancelled(history, generation, turn.assistant_message, *response, lease->ManualStopRequested(), notifications);
    return;
  }
  auto model_cancel = lease->modelCancel();
  response->SetCancelHandler([model_cancel] { model_cancel->store(true); });
  history::Completion completion;
  const auto &assistant = turn.assistant_message;
  completion.state = history::MessageState::Failed;
  completion.content = assistant.content;
  completion.reasoning = assistant.reasoning;
  std::optional<history::Error> save_error;
  notify::SourceLocation save_fail_loc{};
  std::optional<ai::Error> model_error;
  detail::GenerationError error_reply;
  detail::ProgressCheckpoint checkpoint(std::chrono::steady_clock::now());
  try
  {
    auto started = history.SaveProgress(generation,
                                        {++completion.sequence, completion.content, completion.reasoning});
    if (auto *error = std::get_if<history::Error>(&started))
    {
      lease->Stop();
      if (auto lost = lease->LostError())
        ReportLeaseLost(notifications, assistant.generation_model, &*lost, CHAT_NOTIFY_LOC);
      else
        ReportReplySaveFailed(notifications, assistant.generation_model,
                              "Failed to save initial chat progress", error, CHAT_NOTIFY_LOC);
      SendHistoryError(response, stream, *error);
      return;
    }
    lease->Touch();
    if (stream) response->SendEvent("meta", detail::TurnMetadata(conversation, turn).dump());
    auto sink = [&](const std::string &text, bool reasoning) {
      (reasoning ? completion.reasoning : completion.content) += text;
      if (response->cancelToken()->load() || model_cancel->load()) return false;
      auto now = std::chrono::steady_clock::now();
      auto size = completion.content.size() + completion.reasoning.size();
      if (checkpoint.Due(now, size, text))
      {
        auto saved = history.SaveProgress(generation,
            {++completion.sequence, completion.content, completion.reasoning});
        if (auto *error = std::get_if<history::Error>(&saved))
        {
          save_error = *error;
          save_fail_loc = CHAT_NOTIFY_LOC;
          return false;
        }
        lease->Touch();
        checkpoint.Saved(now, size, text);
      }
      return !response->cancelToken()->load() && !model_cancel->load() && (!stream || response->SendEvent(reasoning ? "reasoning_delta" : "delta", Json{{"text", text}}.dump()));
    };
    if (const auto rejection = CheckQuota(quota, generation.user_id); rejection && !model_cancel->load())
    {
      if (turn.continuation)
      {
        auto restored = history.RestoreUnstartedContinuation(generation, turn, completion.sequence, credential_enabled);
        lease->Stop();
        if (auto *error = std::get_if<history::Error>(&restored))
        {
          ReportReplySaveFailed(notifications, assistant.generation_model,
                                "Failed to restore continuation turn state", error, CHAT_NOTIFY_LOC);
          SendHistoryError(response, stream, *error);
        }
        else
          ReplyQuotaError(response, stream, *rejection);
        return;
      }
      lease->Stop();
      ++completion.sequence;
      completion.finish_reason = assistant.finish_reason;
      completion.error = rejection->message;
      auto saved = history.Finish(generation, completion);
      if (auto *error = std::get_if<history::Error>(&saved))
      {
        ReportReplySaveFailed(notifications, assistant.generation_model,
                              "Failed to save quota-rejected chat turn", error, CHAT_NOTIFY_LOC);
        SendHistoryError(response, stream, *error);
      }
      else
        ReplyQuotaError(response, stream, *rejection);
      return;
    }
    ai::Result<ai::ChatResponse> result;
    if (stream)
      result = client->Stream(request, [&](const std::string &text) { return sink(text, false); }, model_cancel, [&](const std::string &text) { return sink(text, true); });
    else result = client->Generate(request, model_cancel);
    SettleUsage(quota, generation, result);
    if (auto *reply = std::get_if<ai::ChatResponse>(&result))
      detail::ApplyModelReply(completion, *reply, stream, *response->cancelToken(), *model_cancel);
    else
    {
      model_error = std::get<ai::Error>(result);
      error_reply = detail::ApplyModelError(completion, assistant, *model_error, request.prefix.has_value(),
                                            save_error.has_value());
    }
  }
  catch (...)
  {
    ReportChatInternalError(notifications, assistant.generation_model, CHAT_NOTIFY_LOC);
    completion.error = "处理回复失败，请重试。";
    completion.state = history::MessageState::Failed;
  }
  lease->Stop();
  if (auto lost = lease->LostError())
  {
    ReportLeaseLost(notifications, assistant.generation_model, &*lost, CHAT_NOTIFY_LOC);
    if (!response->cancelToken()->load())
      SendHistoryError(response, stream, *lost);
    std::cerr << "Generation lease lost before completion\n";
    return;
  }
  const bool manual_stop = lease->ManualStopRequested();
  if (model_error && !save_error && !manual_stop && !response->cancelToken()->load())
    ReportModelError(notifications, assistant.generation_model, *model_error, CHAT_NOTIFY_LOC);
  detail::ApplyInterruption(completion, error_reply, manual_stop, response->cancelToken()->load(),
                           save_error.has_value());
  ++completion.sequence;
  auto saved = history.Finish(generation, completion);
  if (auto *error = std::get_if<history::Error>(&saved))
  {
    if (notifications)
      notifications->Report(detail::CompletionSaveErrorEvent(assistant.generation_model, *error,
                                                             save_error, save_fail_loc, CHAT_NOTIFY_LOC));
    SendHistoryError(response, stream, *error);
    std::cerr << "Failed to save the final reply\n";
    return;
  }
  if (save_error)
  {
    ReportReplySaveFailed(notifications, assistant.generation_model,
                          "Failed to save mid-stream chat reply progress",
                          &*save_error, save_fail_loc.Empty() ? CHAT_NOTIFY_LOC : save_fail_loc);
  }
  detail::ReplyWithGeneration(*response, conversation, turn, completion, error_reply, stream);
}

}
void RegisterChatRoutes(HttpRouter &router, auth::Auth &auth, history::History &history,
                        const ai::ModelManager &models, const quota::Ledger &quota,
                        attachments::Store &attachment_store,
                        SubmitTask business_tasks, SubmitModelTask model_tasks,
                        const AuthHttpConfig &config)
{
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
      ReplyQuotaError(response, false, MakeQuotaUnavailable(quota.Notifications(), error, "GET", "/api/token-usage"));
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
    auto query = detail::Query(request, {"id"});
    auto view = detail::HistoryTake(history.GetView(context.user_id, detail::Id(query, "id")));
    response->Reply("200 OK", detail::ConversationView(view, models).dump());
  });
  route("POST", "/api/conversation/select", [&history, &models](const auto &context, const auto &request, const auto &response) {
    auto body = detail::Body(request, {"conversation_id", "message_id"});
    auto view = detail::HistoryTake(history.SelectReply(context.user_id, detail::Id(body, "conversation_id"), detail::Id(body, "message_id")));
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
  auto leases = std::make_shared<LeaseRenewer>(history.lease(), [&history](const auto &generation) {
    return history.RenewLease(generation);
  });
  route("POST", "/api/chat/stop", [leases](const auto &context, const auto &request, const auto &response) {
    auto body = detail::Body(request, {"conversation_id", "request_id"});
    const auto conversation = detail::Id(body, "conversation_id");
    const auto request_id = detail::String(body, "request_id");
    if (!history::IsRequestId(request_id)) throw std::invalid_argument("request_id");
    if (!leases->RequestStop(context.user_id, conversation, request_id))
    {
      detail::ReplyError(response, "404 Not Found", "not_found", "生成任务不存在或已结束。");
      return;
    }
    response->Reply("200 OK", "{\"ok\":true}");
  });
  route("POST", "/api/chat", [&auth, &history, &models, &quota, &attachment_store, model_tasks, leases, notifications = config.notifications](const auto &context, const HttpRequest &http_request, const auto &response) {
    auto body = detail::Body(http_request, {"conversation_id", "request_id", "provider", "model", "stream",
                                           "content", "regenerate_message_id", "reasoning_effort",
                                           "continue_message_id", "continue_from", "attachments"});
    const bool continuing = detail::IsContinuingChat(body);
    auto stream = body.value("stream", true);
    auto conversation = detail::Id(body, "conversation_id");
    auto request_id = detail::String(body, "request_id");
    const ai::ModelClient *client = nullptr;
    const auto rejection = CheckQuota(quota, context.user_id);
    const bool credential_enabled = auth.ChatCredentialEnabled();
    auth::ChatAdmission admission{conversation, request_id, {}};
    auth::Status credential_check;
    const auto allow_new = [&](const history::GenerationModel &model, const std::string &digest, bool already_admitted) {
      if (credential_enabled)
      {
        admission.action_digest = crypto::Hash(Json::array({digest, model.provider, model.model, model.reasoning_effort}).dump());
        admission.already_admitted = already_admitted;
        credential_check = auth.CheckChatCredential(context, admission);
      }
      return !rejection && !std::holds_alternative<auth::Error>(credential_check);
    };
    auto result = [&] {
      if (continuing)
      {
        if (body.contains("provider") || body.contains("model") || body.contains("reasoning_effort"))
          throw std::invalid_argument("continuation model");
        return history.Continue(
            context.user_id, conversation, detail::Id(body, "continue_message_id"),
            detail::String(body, "continue_from"), request_id,
            [&](const history::Message &message) {
              client = detail::PrefixClient(models, message);
              return client != nullptr;
            }, allow_new, [&] { return client && client->SupportsImageInput(); });
      }
      history::GenerationModel model{detail::String(body, "provider"), detail::String(body, "model"), ""};
      client = models.Find(model.provider, model.model);
      if (!client) throw std::invalid_argument("model");
      model.reasoning_effort = detail::ReadReasoningEffort(body, client->SupportsReasoningEffort());
      return body.contains("regenerate_message_id")
          ? history.Regenerate(context.user_id, conversation, detail::Id(body, "regenerate_message_id"),
                               request_id, model, allow_new, client->SupportsImageInput())
          : history.BeginTurn(context.user_id, conversation, request_id, body.value("content", std::string{}),
                              model, allow_new, detail::ReadAttachmentSelections(body), client->SupportsImageInput());
    }();
    if (const auto *error = std::get_if<history::Error>(&result);
        error && error->code == history::ErrorCode::AdmissionRejected)
    {
      detail::Take(std::move(credential_check));
      if (rejection)
      {
        ReplyQuotaError(response, false, *rejection);
        return;
      }
    }
    auto turn = detail::HistoryTake(std::move(result));
    if (!turn.created)
    {
      detail::ReplyWithSavedTurn(*response, conversation, turn, continuing, stream, credential_enabled);
      return;
    }
    const auto &assistant = turn.assistant_message;
    const history::GenerationRef generation{context.user_id, conversation, assistant.id, assistant.generation_id};
    std::shared_ptr<LeaseRenewer::Handle> lease;
    bool prepared = false;
    try
    {
      if (credential_enabled && response->cancelToken()->load())
        throw history::Error{history::ErrorCode::Unavailable, "请求在入队前已取消。"};
      if (!credential_enabled && FinishIfCancelled(history, generation, assistant, *response, false, notifications))
        return;
      lease = LeaseRenewer::Track(leases, generation, response->cancelToken(), credential_enabled);
      const auto messages = detail::HistoryTake(history.Context(context.user_id, conversation, turn.user_message.id));
      auto request = detail::BuildModelRequest(assistant, continuing, messages,
          attachment_store.Load(context.user_id, conversation, turn.user_message.attachments));
      prepared = true;
      std::function<void()> authorize;
      if (credential_enabled)
        authorize = [&] {
          // Fence the Redis debit with a fresh SQL ownership check. Renewal continues through authorization.
          detail::HistoryTake(history.RenewLease(generation));
          if (response->cancelToken()->load() || lease->ManualStopRequested())
            throw history::Error{history::ErrorCode::Unavailable, "请求在入队前已取消。"};
          detail::Take(auth.AdmitChat(context, admission));
          lease->CommitAdmission();
        };
      if (!model_tasks([&history, &quota, generation, turn, client, request = std::move(request), stream, response, lease, credential_enabled, notifications] {
        static const HttpRequest chat_route{"POST", "/api/chat", {}, {}};
        detail::Safely(response, [&] {
          Generate(history, quota, generation, turn, client, request, stream, response, lease, credential_enabled, notifications);
        }, notifications, &chat_route);
      }, std::move(authorize), response, stream))
      {
        ReportModelQueueFull(notifications, CHAT_NOTIFY_LOC);
        throw history::Error{history::ErrorCode::ModelQueueFull, "模型任务队列已满，请稍后重试。"};
      }
    }
    catch (...)
    {
      if (credential_enabled || (!prepared && !turn.user_message.attachments.empty()))
      {
        detail::HistoryTake(history.RestoreUnadmittedTurn(generation, turn));
        if (lease) lease->Stop();
      }
      else
      {
        if (lease) lease->Stop();
        if (!FinishIfCancelled(history, generation, assistant, *response, lease && lease->ManualStopRequested(), notifications))
          FinishUnstarted(history, generation, assistant,
                          history::MessageState::Failed, "请求未开始生成，请重试。");
      }
      throw;
    }
  });
}
} // namespace chat
