#include "ChatRoutes.hpp"
#include "HttpSupport.hpp"
#include "ai/ModelManager.hpp"
#include "auth/Auth.hpp"
#include "common/AssistantText.hpp"
#include "common/Crypto.hpp"
#include "history/History.hpp"
#include "http/HttpRouter.hpp"
#include "notify/Notify.hpp"
#include "quota/Ledger.hpp"
#include <algorithm>
#include <condition_variable>
#include <iostream>
#include <mutex>
#include <optional>
#include <string_view>
#include <thread>
#include <vector>

namespace chat
{
namespace
{
class LeaseRenewer
{
public:
  struct Entry
  {
    Entry(history::GenerationRef generation, std::shared_ptr<const std::atomic<bool>> cancel, bool provisional)
        : generation(std::move(generation)), client_cancel(std::move(cancel)), provisional(provisional) {}

    bool Disconnected() const { return !provisional && client_cancel && client_cancel->load(); }

    const history::GenerationRef generation;
    std::shared_ptr<const std::atomic<bool>> client_cancel;
    std::shared_ptr<std::atomic<bool>> model_cancel = std::make_shared<std::atomic<bool>>(false);
    std::atomic<bool> manual_stop{false};
    std::chrono::steady_clock::time_point next_renew{};
    bool provisional;
    bool stopped = false;
    bool renewing = false;
    std::optional<history::Error> lost_error;
  };

  class Handle
  {
  public:
    Handle(std::shared_ptr<LeaseRenewer> owner, std::shared_ptr<Entry> entry)
        : owner_(std::move(owner)), entry_(std::move(entry)) {}
    ~Handle() { Stop(); }
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;

    const std::shared_ptr<std::atomic<bool>> &modelCancel() const { return entry_->model_cancel; }
    void Touch() { owner_->Touch(entry_); }
    void CommitAdmission() { owner_->CommitAdmission(entry_); }
    void Stop() { owner_->StopEntry(entry_); }
    bool ManualStopRequested() const { return entry_->manual_stop.load(); }
    std::optional<history::Error> LostError() const { return owner_->LostError(entry_); }

  private:
    std::shared_ptr<LeaseRenewer> owner_;
    std::shared_ptr<Entry> entry_;
  };

  explicit LeaseRenewer(history::History &history)
      : history_(history),
        renew_interval_(std::min(std::chrono::milliseconds(60000),
                                 std::max(std::chrono::milliseconds(100), history.lease() / 3))),
        retry_interval_(std::min(std::chrono::milliseconds(5000),
                                 std::max(std::chrono::milliseconds(100), renew_interval_ / 4)))
  {}

  ~LeaseRenewer()
  {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      stopping_ = true;
      entries_.clear();
    }
    cv_.notify_all();
    if (thread_.joinable())
      thread_.join();
  }

  static std::shared_ptr<Handle> Track(const std::shared_ptr<LeaseRenewer> &self,
                                       const history::GenerationRef &generation,
                                       std::shared_ptr<const std::atomic<bool>> client_cancel, bool provisional)
  {
    auto entry = std::make_shared<Entry>(generation, std::move(client_cancel), provisional);
    entry->next_renew = std::chrono::steady_clock::now() + self->renew_interval_;
    {
      std::lock_guard<std::mutex> lock(self->mutex_);
      if (!self->stopping_)
      {
        if (!self->thread_.joinable())
          self->thread_ = std::thread([raw = self.get()] { raw->Run(); });
        self->entries_.push_back(entry);
      }
    }
    self->cv_.notify_one();
    return std::make_shared<Handle>(self, std::move(entry));
  }

  bool RequestStop(history::UserId user, history::ConversationId conversation, const std::string &request_id)
  {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &entry : entries_)
    {
      const auto &generation = entry->generation;
      if (!entry->stopped && generation.user_id == user && generation.conversation_id == conversation &&
          generation.generation_id == request_id)
      {
        entry->manual_stop.store(true);
        entry->model_cancel->store(true);
        return true;
      }
    }
    return false;
  }

  void Touch(const std::shared_ptr<Entry> &entry)
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!entry->stopped)
      entry->next_renew = std::chrono::steady_clock::now() + renew_interval_;
  }

  void CommitAdmission(const std::shared_ptr<Entry> &entry)
  {
    std::lock_guard<std::mutex> lock(mutex_);
    entry->provisional = false;
    cv_.notify_one();
  }

  void StopEntry(const std::shared_ptr<Entry> &entry)
  {
    std::unique_lock<std::mutex> lock(mutex_);
    entry->stopped = true;
    entries_.erase(std::remove(entries_.begin(), entries_.end(), entry), entries_.end());
    done_cv_.wait(lock, [&] { return !entry->renewing; });
  }

  std::optional<history::Error> LostError(const std::shared_ptr<Entry> &entry) const
  {
    std::lock_guard<std::mutex> lock(mutex_);
    return entry->lost_error;
  }

private:
  void Run()
  {
    std::unique_lock<std::mutex> lock(mutex_);
    for (;;)
    {
      if (stopping_)
        return;
      if (entries_.empty())
      {
        cv_.wait(lock, [this] { return stopping_ || !entries_.empty(); });
        continue;
      }
      auto now = std::chrono::steady_clock::now();
      std::shared_ptr<Entry> earliest;
      for (auto it = entries_.begin(); it != entries_.end();)
      {
        auto &entry = *it;
        if (entry->stopped || entry->Disconnected())
        {
          entry->stopped = true;
          it = entries_.erase(it);
          continue;
        }
        if (!earliest || entry->next_renew < earliest->next_renew)
          earliest = entry;
        ++it;
      }
      if (!earliest)
        continue;
      if (earliest->next_renew > now)
      {
        cv_.wait_until(lock, earliest->next_renew);
        continue;
      }
      auto due = std::move(earliest);
      due->renewing = true;
      lock.unlock();

      auto status = history_.RenewLease(due->generation);

      lock.lock();
      due->renewing = false;
      done_cv_.notify_all();
      if (stopping_ || due->stopped || due->Disconnected())
      {
        due->stopped = true;
        entries_.erase(std::remove(entries_.begin(), entries_.end(), due), entries_.end());
        continue;
      }
      if (auto *error = std::get_if<history::Error>(&status))
      {
        if (error->code == history::ErrorCode::Conflict ||
            error->code == history::ErrorCode::NotFound ||
            error->code == history::ErrorCode::InvalidRequest)
        {
          due->lost_error = *error;
          due->model_cancel->store(true);
          due->stopped = true;
          entries_.erase(std::remove(entries_.begin(), entries_.end(), due), entries_.end());
        }
        else
        {
          due->next_renew = std::chrono::steady_clock::now() + retry_interval_;
        }
      }
      else
      {
        due->next_renew = std::chrono::steady_clock::now() + renew_interval_;
      }
    }
  }

  history::History &history_;
  std::chrono::milliseconds renew_interval_;
  std::chrono::milliseconds retry_interval_;
  mutable std::mutex mutex_;
  std::condition_variable cv_, done_cv_;
  std::vector<std::shared_ptr<Entry>> entries_;
  std::thread thread_;
  bool stopping_ = false;
};

const char *FinishName(ai::FinishReason reason)
{
  switch (reason)
  {
    case ai::FinishReason::Stop: return "stop";
    case ai::FinishReason::Length: return "length";
    case ai::FinishReason::Refusal: return "refusal";
    case ai::FinishReason::Other: return "other";
  }
  return "other";
}
using detail::Json;
Json TokenUsage(const quota::Usage &usage)
{
  return {{"confirmed_tokens", usage.confirmed_tokens}, {"limit", usage.limit},
          {"missing_usage", usage.missing_usage},
          {"recover_at", usage.recover_at ? Json(*usage.recover_at) : Json(nullptr)}};
}

struct QuotaRejection
{
  const char *status;
  const char *code;
  const char *message;
  std::optional<std::int64_t> recover_at = std::nullopt;
  notify::Service *notifications = nullptr;
  notify::SourceLocation location{};
  std::string db_code{};
  std::string sql_state{};
  const char *http_method = "POST";
  const char *http_path = "/api/chat";
};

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

std::optional<QuotaRejection> CheckQuota(const quota::Ledger &quota, std::uint64_t user)
{
  try
  {
    const auto usage = quota.Read(user, false);
    const bool site_exhausted = usage.site.confirmed_tokens >= usage.site.limit;
    if (!site_exhausted && usage.personal.confirmed_tokens < usage.personal.limit)
      return std::nullopt;

    QuotaRejection rejection = site_exhausted
        ? QuotaRejection{"429 Too Many Requests", "site_token_quota_exceeded", "全站 Token 额度已用完。"}
        : QuotaRejection{"429 Too Many Requests", "personal_token_quota_exceeded", "个人 Token 额度已用完。"};
    if (site_exhausted)
    {
      rejection.notifications = quota.Notifications();
      rejection.location = CHAT_NOTIFY_LOC;
    }
    try
    {
      const auto detail = quota.Read(user);
      rejection.recover_at = site_exhausted ? detail.site.recover_at : detail.personal.recover_at;
    }
    catch (const db::Error &) {} // The admission decision already succeeded.
    return rejection;
  }
  catch (const db::Error &error)
  {
    return MakeQuotaUnavailable(quota.Notifications(), error, "POST", "/api/chat");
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
  Json body{{"code", rejection.code}, {"error", rejection.message}};
  if (rejection.recover_at) body["recover_at"] = *rejection.recover_at;
  if (stream) response->SendEvent("error", body.dump(), true);
  else response->Reply(rejection.status, body.dump());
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

Json Meta(history::ConversationId conversation, const history::Turn &turn)
{ return {{"conversation_id", std::to_string(conversation)}, {"user_message_id", std::to_string(turn.user_message.id)}, {"assistant_message_id", std::to_string(turn.assistant_message.id)}}; }
history::Status FinishUnstarted(history::History &history, const history::GenerationRef &generation,
                                const history::Message &message,
                                history::MessageState state, const std::string &error)
{
  return history.Finish(generation,
                        {1, state, message.content, message.reasoning, message.finish_reason, error});
}

const char *InterruptionMessage(bool manual_stop, bool client_disconnected)
{
  if (manual_stop) return "生成已停止。";
  if (client_disconnected) return "客户端连接已断开，生成已中断。";
  return "生成已中断。";
}

void ReportChatHistoryFailure(notify::Service *notifications, const char *event_code,
                              const history::GenerationModel &model, const char *summary,
                              const history::Error *error, notify::SourceLocation fallback_loc) noexcept
{
  if (!notifications) return;
  notify::Event event;
  event.severity = notify::Severity::Critical;
  event.event_code = event_code;
  event.component = "chat";
  event.location = (error && !error->location.Empty()) ? error->location : fallback_loc;
  event.summary = summary;
  event.provider = model.provider;
  event.model = model.model;
  event.http_method = "POST";
  event.http_path = "/api/chat";
  if (error)
  {
    event.db_code = error->db_code;
    event.sql_state = error->sql_state;
  }
  notifications->Report(std::move(event));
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
                                     InterruptionMessage(manual_stop, true));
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

const char *ModelErrorSummary(ai::ErrorCode code) noexcept
{
  switch (code)
  {
    case ai::ErrorCode::Timeout: return "Upstream model request timed out";
    case ai::ErrorCode::ConnectTimeout: return "Upstream model connection timed out";
    case ai::ErrorCode::StreamIdleTimeout: return "Upstream model stream idle timed out";
    case ai::ErrorCode::Authentication: return "Upstream model authentication failed";
    case ai::ErrorCode::RateLimited: return "Upstream model rate limited";
    case ai::ErrorCode::Transport: return "Upstream model transport failed";
    case ai::ErrorCode::Upstream: return "Upstream model returned an error";
    case ai::ErrorCode::InvalidResponse: return "Upstream model returned an invalid response";
    case ai::ErrorCode::ResourceLimit: return "Upstream model resource limit exceeded";
    case ai::ErrorCode::InvalidRequest: return "Upstream model request was invalid";
    case ai::ErrorCode::UnsupportedFeature: return "Upstream model feature is unsupported";
    case ai::ErrorCode::Internal: return "Internal error during upstream model call";
    case ai::ErrorCode::Cancelled:
    case ai::ErrorCode::ContextLengthExceeded:
    case ai::ErrorCode::UnsupportedReasoningPrefix:
      return "Upstream model call did not complete";
  }
  return "Upstream model call failed";
}

void ReportModelError(notify::Service *notifications, const history::GenerationModel &model,
                      const ai::Error &error, notify::SourceLocation fallback_loc) noexcept
{
  if (!notifications) return;
  if (error.code == ai::ErrorCode::Cancelled ||
      error.code == ai::ErrorCode::ContextLengthExceeded ||
      error.code == ai::ErrorCode::UnsupportedReasoningPrefix)
    return;
  const bool is_timeout = error.code == ai::ErrorCode::Timeout ||
                          error.code == ai::ErrorCode::ConnectTimeout ||
                          error.code == ai::ErrorCode::StreamIdleTimeout;
  notify::Event event;
  event.severity = notify::Severity::Warning;
  event.event_code = is_timeout ? "upstream_model_timeout" : "upstream_model_failed";
  event.component = "ai";
  event.location = error.location.Empty() ? fallback_loc : error.location;
  event.summary = ModelErrorSummary(error.code);
  event.provider = model.provider;
  event.model = model.model;
  event.upstream_status = error.http_status.value_or(0);
  event.http_method = "POST";
  event.http_path = "/api/chat";
  notifications->Report(std::move(event));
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
  bool saved_meaningful_output = false;
  std::optional<ai::Error> model_error;
  const char *error_status = "502 Bad Gateway";
  const char *error_code = "generation_failed";
  auto last_save = std::chrono::steady_clock::now();
  std::size_t saved_size = 0;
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
    if (stream) response->SendEvent("meta", Meta(conversation, turn).dump());
    auto sink = [&](const std::string &text, bool reasoning) {
      (reasoning ? completion.reasoning : completion.content) += text;
      if (response->cancelToken()->load() || model_cancel->load()) return false;
      auto now = std::chrono::steady_clock::now();
      auto size = completion.content.size() + completion.reasoning.size();
      const bool first_meaningful_output = !saved_meaningful_output && HasMeaningfulText(text);
      if (!saved_size || first_meaningful_output ||
          now - last_save >= std::chrono::milliseconds(250) || size - saved_size >= 32768)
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
        saved_meaningful_output |= first_meaningful_output;
        saved_size = size;
        last_save = now;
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
    {
      if (!stream)
      {
        completion.content += reply->reply;
        completion.reasoning += reply->reasoning;
      }
      completion.finish_reason = FinishName(reply->finish_reason);
      completion.state = (response->cancelToken()->load() || model_cancel->load()) ? history::MessageState::Interrupted : history::MessageState::Completed;
      constexpr std::string_view refusal = "模型拒绝回答此问题。";
      if (!HasMeaningfulText(completion.content) && reply->finish_reason == ai::FinishReason::Refusal &&
          completion.content.size() + completion.reasoning.size() <= kMaxAssistantTextBytes - refusal.size())
        completion.content += refusal;
      if (completion.state == history::MessageState::Completed && !HasMeaningfulText(completion.content) && reply->finish_reason == ai::FinishReason::Length)
      {
        completion.state = history::MessageState::Failed;
        completion.error = "模型达到生成长度上限，未生成正文。";
      }
    }
    else
    {
      const auto &error = std::get<ai::Error>(result);
      model_error = error;
      if (error.finish_reason) completion.finish_reason = FinishName(*error.finish_reason);
      else if (request.prefix && completion.content == assistant.content && completion.reasoning == assistant.reasoning)
        completion.finish_reason = assistant.finish_reason;
      switch (error.code)
      {
      case ai::ErrorCode::Timeout:
        error_status = "504 Gateway Timeout";
        error_code = "upstream_timeout";
        break;
      case ai::ErrorCode::ConnectTimeout: error_code = "upstream_connect_timeout"; break;
      case ai::ErrorCode::StreamIdleTimeout: error_code = "upstream_idle_timeout"; break;
      case ai::ErrorCode::ContextLengthExceeded: error_code = "context_length_exceeded"; break;
      case ai::ErrorCode::UnsupportedReasoningPrefix:
        error_code = "reasoning_prefix_unsupported";
        completion.reasoning_prefix_unsupported = true;
        completion.finish_reason = assistant.finish_reason;
        break;
      default: break;
      }
      if (save_error) error_status = "503 Service Unavailable";
      completion.error = save_error ? "保存回复失败，请刷新历史确认。" : error.message;
      if (completion.reasoning_prefix_unsupported && !assistant.error.empty())
        completion.error = assistant.error + " " + completion.error;
      completion.state = error.code == ai::ErrorCode::Cancelled ? history::MessageState::Interrupted : history::MessageState::Failed;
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
  if (manual_stop || (completion.state == history::MessageState::Interrupted && !save_error))
  {
    completion.state = history::MessageState::Interrupted;
    completion.error = InterruptionMessage(manual_stop, response->cancelToken()->load());
    // 错误码跟随最终状态，停止前收到的上游错误不再对外报告。
    if (!completion.reasoning_prefix_unsupported) error_code = "generation_failed";
  }
  ++completion.sequence;
  auto saved = history.Finish(generation, completion);
  if (auto *error = std::get_if<history::Error>(&saved))
  {
    const history::Error *chosen = !error->location.Empty() ? error
                                   : (save_error && !save_error->location.Empty() ? &*save_error : error);
    const notify::SourceLocation fallback = save_error && !save_fail_loc.Empty() ? save_fail_loc : CHAT_NOTIFY_LOC;
    ReportReplySaveFailed(notifications, assistant.generation_model,
                          save_error ? "Failed to save chat reply progress and completion"
                                     : "Failed to save final chat reply",
                          chosen, fallback);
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
  if (completion.state != history::MessageState::Completed)
  {
    auto message = completion.error.empty() ? "生成已中断。" : completion.error;
    if (stream) response->SendEvent("error", Json{{"code", error_code}, {"error", message}}.dump(), true);
    else detail::ReplyError(response, error_status,
                            completion.reasoning_prefix_unsupported || std::string_view(error_code) == "context_length_exceeded"
                              ? error_code : "generation_failed", message);
    return;
  }
  auto body = Meta(conversation, turn);
  body["finish_reason"] = completion.finish_reason;
  body["truncated"] = completion.finish_reason == "length";
  if (stream) response->SendEvent("done", body.dump(), true);
  else
  {
    body["reply"] = completion.content;
    body["reasoning"] = completion.reasoning;
    response->Reply("200 OK", body.dump());
  }
}

const ai::ModelClient *PrefixClient(const ai::ModelManager &models, const history::Message &message)
{
  const auto &model = message.generation_model;
  const auto *client = models.Find(model.provider, model.model);
  return client && client->SupportsPrefixCompletion(!HasMeaningfulText(message.content)) ? client : nullptr;
}

Json ConversationView(const history::ConversationView &view, const ai::ModelManager &models)
{
  auto result = detail::ConversationView(view);
  if (!view.conversation.active_message_id && !view.messages.empty())
  {
    const auto &message = view.messages.back();
    if (message.CanContinue() && PrefixClient(models, message))
      result["messages"].back()["continue_from"] = message.generation_id;
  }
  return result;
}
}
void RegisterChatRoutes(HttpRouter &router, auth::Auth &auth, history::History &history,
                        const ai::ModelManager &models, const quota::Ledger &quota,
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
      response->Reply("200 OK", Json{{"personal", TokenUsage(usage.personal)}, {"site", TokenUsage(usage.site)}}.dump());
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
    auto query = detail::Query(request, {"limit", "before_updated_at", "before_id"});
    std::optional<history::ConversationCursor> before;
    if (query.contains("before_updated_at") || query.contains("before_id"))
      before = history::ConversationCursor{history::TimePoint(std::chrono::milliseconds(detail::Id(query, "before_updated_at"))), detail::Id(query, "before_id")};
    auto page = detail::HistoryTake(history.List(context.user_id, query.contains("limit") ? detail::Id(query, "limit") : 50, before));
    Json items = Json::array();
    for (const auto &item : page.items) items.push_back(detail::Conversation(item));
    Json next = nullptr;
    if (page.next) next = {{"before_updated_at", std::to_string(detail::Millis(page.next->updated_at))}, {"before_id", std::to_string(page.next->id)}};
    response->Reply("200 OK", Json{{"items", items}, {"next", next}}.dump());
  });
  route("GET", "/api/conversation", [&history, &models](const auto &context, const auto &request, const auto &response) {
    auto query = detail::Query(request, {"id"});
    auto view = detail::HistoryTake(history.GetView(context.user_id, detail::Id(query, "id")));
    response->Reply("200 OK", ConversationView(view, models).dump());
  });
  route("POST", "/api/conversation/select", [&history, &models](const auto &context, const auto &request, const auto &response) {
    auto body = detail::Body(request, {"conversation_id", "message_id"});
    auto view = detail::HistoryTake(history.SelectReply(context.user_id, detail::Id(body, "conversation_id"), detail::Id(body, "message_id")));
    response->Reply("200 OK", ConversationView(view, models).dump());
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
  auto leases = std::make_shared<LeaseRenewer>(history);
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
  route("POST", "/api/chat", [&auth, &history, &models, &quota, model_tasks, leases, notifications = config.notifications](const auto &context, const HttpRequest &http_request, const auto &response) {
    auto body = detail::Body(http_request, {"conversation_id", "request_id", "provider", "model", "stream",
                                           "content", "regenerate_message_id", "reasoning_effort",
                                           "continue_message_id", "continue_from"});
    const int actions = body.contains("content") + body.contains("regenerate_message_id") + body.contains("continue_message_id");
    const bool continuing = body.contains("continue_message_id");
    if (actions != 1 || continuing != body.contains("continue_from"))
      throw std::invalid_argument("chat action");
    auto stream = body.value("stream", true);
    auto conversation = detail::Id(body, "conversation_id");
    auto request_id = detail::String(body, "request_id");
    const ai::ModelClient *client = nullptr;
    ai::ChatRequest request;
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
              client = PrefixClient(models, message);
              return client != nullptr;
            }, allow_new);
      }
      history::GenerationModel model{detail::String(body, "provider"), detail::String(body, "model"), ""};
      client = models.Find(model.provider, model.model);
      if (!client) throw std::invalid_argument("model");
      if (body.contains("reasoning_effort"))
      {
        model.reasoning_effort = detail::String(body, "reasoning_effort");
        if (!client->SupportsReasoningEffort() || (model.reasoning_effort != "high" && model.reasoning_effort != "max"))
          throw std::invalid_argument("reasoning_effort");
      }
      else if (client->SupportsReasoningEffort())
        model.reasoning_effort = "high";
      return body.contains("content")
          ? history.BeginTurn(context.user_id, conversation, request_id, detail::String(body, "content"), model, allow_new)
          : history.Regenerate(context.user_id, conversation, detail::Id(body, "regenerate_message_id"), request_id, model, allow_new);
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
      if (credential_enabled && turn.assistant_message.state == history::MessageState::Generating)
      {
        detail::ReplyError(response, "409 Conflict", "chat_request_in_progress", "原请求仍在处理，请稍后重试。");
        return;
      }
      if (turn.assistant_message.state != history::MessageState::Completed)
      { detail::ReplyError(response, "409 Conflict", "conflict", "该请求已处理或正在生成，请刷新历史后重试。"); return; }
      auto meta = Meta(conversation, turn);
      if (continuing) meta["snapshot"] = true;
      auto reply = meta;
      reply["finish_reason"] = turn.assistant_message.finish_reason;
      reply["truncated"] = turn.assistant_message.finish_reason == "length";
      if (stream)
      {
        response->StartStream();
        response->SendEvent("meta", meta.dump());
        auto replay = [&](const char *event, const std::string &text) {
          for (std::size_t start = 0; start < text.size();)
          {
            auto end = std::min(start + 16384, text.size());
            while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80) --end;
            if (!response->SendEvent(event, Json{{"text", text.substr(start, end - start)}}.dump())) return false;
            start = end;
          }
          return true;
        };
        if (!replay("delta", turn.assistant_message.content) || !replay("reasoning_delta", turn.assistant_message.reasoning))
        {
          response->SendEvent("error", "{\"code\":\"slow_client\",\"error\":\"回复接收过慢，请通过历史接口查看。\"}", true);
          return;
        }
        response->SendEvent("done", reply.dump(), true);
      }
      else
      {
        reply["reply"] = turn.assistant_message.content;
        reply["reasoning"] = turn.assistant_message.reasoning;
        response->Reply("200 OK", reply.dump());
      }
      return;
    }
    const auto &assistant = turn.assistant_message;
    const history::GenerationRef generation{context.user_id, conversation, assistant.id, assistant.generation_id};
    std::shared_ptr<LeaseRenewer::Handle> lease;
    try
    {
      if (credential_enabled && response->cancelToken()->load())
        throw history::Error{history::ErrorCode::Unavailable, "请求在入队前已取消。"};
      if (!credential_enabled && FinishIfCancelled(history, generation, assistant, *response, false, notifications))
        return;
      lease = LeaseRenewer::Track(leases, generation, response->cancelToken(), credential_enabled);
      if (continuing) request.prefix = ai::AssistantPrefix{assistant.content, assistant.reasoning};
      const auto &effort = assistant.generation_model.reasoning_effort;
      if (!effort.empty())
        request.reasoning_effort = effort == "max" ? ai::ReasoningEffort::Max : ai::ReasoningEffort::High;
      auto messages = detail::HistoryTake(history.Context(context.user_id, conversation, turn.user_message.id));
      constexpr std::size_t max_user_context_bytes = 240 * 1024;
      std::size_t user_bytes = 0, assistant_bytes = 0;
      for (const auto &message : messages)
      {
        if (message.role == history::Role::User) user_bytes += message.content.size();
        else assistant_bytes += message.content.size();
        if (user_bytes > max_user_context_bytes || assistant_bytes > kMaxAssistantTextBytes)
          throw history::Error{history::ErrorCode::InvalidRequest, "对话过长，请新建对话。"};
        if (message.role == history::Role::Assistant && !HasMeaningfulText(message.content))
        { if (!request.messages.empty()) request.messages.pop_back(); continue; }
        request.messages.push_back({message.role == history::Role::User ? ai::Role::User : ai::Role::Assistant, message.content});
      }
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
      if (!model_tasks([&history, &quota, generation, turn, client, request, stream, response, lease, credential_enabled, notifications] {
        static const HttpRequest chat_route{"POST", "/api/chat", {}, {}};
        detail::Safely(response, [&] {
          Generate(history, quota, generation, turn, client, request, stream, response, lease, credential_enabled, notifications);
        }, notifications, &chat_route);
      }, std::move(authorize), response, stream))
      {
        ReportModelQueueFull(notifications, CHAT_NOTIFY_LOC);
        throw history::Error{history::ErrorCode::Unavailable, "模型任务队列已满，请稍后重试。"};
      }
    }
    catch (...)
    {
      if (credential_enabled)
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
