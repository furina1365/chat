#include "ChatOutput.hpp"
#include "ChatQuota.hpp"
#include "ChatReplay.hpp"
#include "HttpSupport.hpp"

namespace chat::detail
{
runtime::Cancellation CancellationFor(const std::shared_ptr<HttpResponse> &response)
{
  return {response->cancelToken(), [response](runtime::Task handler) {
    response->SetCancelHandler(std::move(handler));
  }};
}

ChatOutput::ChatOutput(std::shared_ptr<HttpResponse> response, bool stream, notify::Service *notifications)
    : Output(stream, CancellationFor(response)), response_(std::move(response)), notifications_(notifications)
{}

void ChatOutput::Open() noexcept
{
  if (!streaming) return;
  try
  {
    response_->StartStream();
    opened_ = true;
  }
  catch (...) { cancellation.token->store(true); }
}

void ChatOutput::Replay(const history::Turn &turn, bool continuing, bool credential_enabled)
{
  ReplyWithSavedTurn(*response_, turn.assistant_message.conversation_id, turn, continuing, streaming, credential_enabled);
}

void ChatOutput::Started(const history::Turn &turn)
{
  response_->SendEvent("meta", TurnMetadata(turn.assistant_message.conversation_id, turn).dump());
}

bool ChatOutput::Delta(const std::string &text, bool reasoning)
{
  return response_->SendEvent(reasoning ? "reasoning_delta" : "delta", Json{{"text", text}}.dump());
}

void ChatOutput::Finish(const history::Turn &turn, const history::Completion &completion, generation::Failure error)
{
  if (completion.state != history::MessageState::Completed)
  {
    using Kind = generation::Failure::Kind;
    using Reason = generation::Failure::Reason;
    const auto *status = error.kind == Kind::Persistence ? "503 Service Unavailable" :
                         error.kind == Kind::Timeout ? "504 Gateway Timeout" : "502 Bad Gateway";
    const char *code = "generation_failed";
    switch (error.reason)
    {
      case Reason::Timeout: if (streaming) code = "upstream_timeout"; break;
      case Reason::ConnectTimeout: if (streaming) code = "upstream_connect_timeout"; break;
      case Reason::IdleTimeout: if (streaming) code = "upstream_idle_timeout"; break;
      case Reason::ContextLength: code = "context_length_exceeded"; break;
      case Reason::UnsupportedPrefix: code = "reasoning_prefix_unsupported"; break;
      case Reason::Failed: break;
    }
    const auto message = completion.error.empty() ? "生成已中断。" : completion.error;
    if (streaming)
      response_->SendEvent("error", Json{{"code", code}, {"error", message}}.dump(), true);
    else
    {
      response_->Reply(status, Json{{"code", code}, {"error", message}}.dump());
    }
    return;
  }
  auto body = TurnMetadata(turn.assistant_message.conversation_id, turn);
  body["finish_reason"] = completion.finish_reason;
  body["truncated"] = completion.finish_reason == "length";
  if (streaming) response_->SendEvent("done", body.dump(), true);
  else
  {
    body["reply"] = completion.content;
    body["reasoning"] = completion.reasoning;
    response_->Reply("200 OK", body.dump());
  }
}

void ChatOutput::Reject(const quota::Rejection &rejection)
{
  ReplyQuotaError(response_, opened_, rejection, notifications_);
}

void ChatOutput::HistoryError(const history::Error &error)
{
  if (opened_)
    response_->SendEvent("error", Json{{"code", "history_unavailable"}, {"error", error.message}}.dump(), true);
  else
    detail::HistoryError(response_, error);
}

void ChatOutput::Unexpected(std::exception_ptr error)
{
  static const HttpRequest request{"POST", "/api/chat", {}, {}};
  Safely(response_, [&] { std::rethrow_exception(error); }, notifications_, &request);
}

void ChatOutput::Report(notify::Event event) noexcept
{
  if (!notifications_) return;
  event.http_method = "POST";
  event.http_path = "/api/chat";
  if (event.event_code == "worker_queue_full" || event.event_code == "unhandled_internal_error")
  {
    event.component = "http";
    event.http_status = event.event_code == "worker_queue_full" ? 503 : 500;
  }
  notifications_->Report(std::move(event));
}
} // namespace chat::detail
