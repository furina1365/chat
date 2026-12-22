#include "Execution.hpp"
#include "Completion.hpp"
#include "history/History.hpp"
#include "quota/Ledger.hpp"

#include <iostream>

namespace generation::detail
{
namespace
{
void SettleUsage(const quota::Ledger &quota, const history::GenerationRef &generation,
                 const ai::Result<ai::ChatResponse> &result)
{
  const auto *reply = std::get_if<ai::ChatResponse>(&result);
  const auto *error = std::get_if<ai::Error>(&result);
  if (reply || error->upstream_called)
    quota.Settle(generation.user_id, generation.message_id, generation.generation_id,
                 reply ? reply->usage : error->usage);
}

void ReportReplySaveFailed(Output &output, const history::GenerationModel &model,
                           const char *summary, const history::Error *error,
                           notify::SourceLocation fallback_loc) noexcept
{
  output.Report(HistoryErrorEvent(model, "reply_save_failed", summary, error, fallback_loc));
}

void ReportLeaseLost(Output &output, const history::GenerationModel &model,
                     const history::Error *error, notify::SourceLocation fallback_loc) noexcept
{
  output.Report(HistoryErrorEvent(model, "generation_lease_lost",
                                  "Generation lease lost before completion", error, fallback_loc));
}

void ReportChatInternalError(Output &output, const history::GenerationModel &model,
                             notify::SourceLocation location) noexcept
{
  notify::Event event;
  event.severity = notify::Severity::Critical;
  event.event_code = "unhandled_internal_error";
  event.component = "chat";
  event.location = location;
  event.summary = "Unhandled exception during chat generation";
  event.provider = model.provider;
  event.model = model.model;
  output.Report(std::move(event));
}

void ReportModelError(Output &output, const history::GenerationModel &model,
                      const ai::Error &error, notify::SourceLocation fallback_loc) noexcept
{
  if (auto event = ModelErrorEvent(model, error, fallback_loc))
    output.Report(std::move(*event));
}
} // namespace

void FinishInterrupted(history::History &history, const history::GenerationRef &generation,
                       const history::Message &message, bool manual_stop, Output &output)
{
  const auto saved = history.Finish(generation,
      {1, history::MessageState::Interrupted, message.content, message.reasoning, message.finish_reason,
       InterruptionMessage(manual_stop, true)});
  if (const auto *error = std::get_if<history::Error>(&saved))
  {
    ReportReplySaveFailed(output, message.generation_model,
                          "Failed to save interrupted chat turn", error, CHAT_NOTIFY_LOC);
    std::cerr << "Failed to save an interrupted turn\n";
  }
}

void Execute(history::History &history, const quota::Ledger &quota, const history::GenerationRef &generation,
             const history::Turn &turn, const ai::ModelClient &client, const ai::ChatRequest &request,
             Output &output, LeaseRenewer::Handle &lease, bool credential_enabled)
{
  const auto &cancel = output.cancellation.token;
  const bool stream = output.streaming;
  if (cancel->load())
  {
    lease.Stop();
    FinishInterrupted(history, generation, turn.assistant_message, lease.ManualStopRequested(), output);
    return;
  }
  auto model_cancel = lease.modelCancel();
  const ai::CancelToken cancelled{model_cancel, cancel};
  if (output.cancellation.on_cancel)
    output.cancellation.on_cancel([model_cancel] { model_cancel->store(true); });
  history::Completion completion;
  const auto &assistant = turn.assistant_message;
  completion.state = history::MessageState::Failed;
  completion.content = assistant.content;
  completion.reasoning = assistant.reasoning;
  std::optional<history::Error> save_error;
  notify::SourceLocation save_fail_loc{};
  std::optional<ai::Error> model_error;
  Failure error_reply;
  ProgressCheckpoint checkpoint(std::chrono::steady_clock::now());
  try
  {
    auto started = history.SaveProgress(generation,
                                        {++completion.sequence, completion.content, completion.reasoning});
    if (auto *error = std::get_if<history::Error>(&started))
    {
      lease.Stop();
      if (auto lost = lease.LostError())
        ReportLeaseLost(output, assistant.generation_model, &*lost, CHAT_NOTIFY_LOC);
      else
        ReportReplySaveFailed(output, assistant.generation_model,
                              "Failed to save initial chat progress", error, CHAT_NOTIFY_LOC);
      output.HistoryError(*error);
      return;
    }
    lease.Touch();
    if (stream) output.Started(turn);
    auto saved_content = completion.content.size();
    auto saved_reasoning = completion.reasoning.size();
    auto sink = [&](const std::string &text, bool reasoning) {
      (reasoning ? completion.reasoning : completion.content) += text;
      if (cancelled.Requested()) return false;
      auto now = std::chrono::steady_clock::now();
      auto size = completion.content.size() + completion.reasoning.size();
      if (checkpoint.Due(now, size, text))
      {
        auto saved = history.AppendProgress(generation,
            {++completion.sequence, saved_content, saved_reasoning,
             completion.content.substr(saved_content), completion.reasoning.substr(saved_reasoning)});
        if (auto *error = std::get_if<history::Error>(&saved))
        {
          save_error = *error;
          save_fail_loc = CHAT_NOTIFY_LOC;
          return false;
        }
        saved_content = completion.content.size();
        saved_reasoning = completion.reasoning.size();
        lease.Touch();
        checkpoint.Saved(now, size, text);
      }
      return !cancelled.Requested() && (!stream || output.Delta(text, reasoning));
    };
    if (const auto rejection = quota.Check(generation.user_id); rejection && !cancelled.Requested())
    {
      if (turn.continuation)
      {
        auto restored = history.RestoreUnstartedContinuation(generation, turn, completion.sequence, credential_enabled);
        lease.Stop();
        if (auto *error = std::get_if<history::Error>(&restored))
        {
          ReportReplySaveFailed(output, assistant.generation_model,
                                "Failed to restore continuation turn state", error, CHAT_NOTIFY_LOC);
          output.HistoryError(*error);
        }
        else
          output.Reject(*rejection);
        return;
      }
      lease.Stop();
      ++completion.sequence;
      completion.finish_reason = assistant.finish_reason;
      completion.error = rejection->message;
      auto saved = history.Finish(generation, completion);
      if (auto *error = std::get_if<history::Error>(&saved))
      {
        ReportReplySaveFailed(output, assistant.generation_model,
                              "Failed to save quota-rejected chat turn", error, CHAT_NOTIFY_LOC);
        output.HistoryError(*error);
      }
      else
        output.Reject(*rejection);
      return;
    }
    ai::Result<ai::ChatResponse> result;
    if (stream)
      result = client.Stream(request, [&](const std::string &text) { return sink(text, false); }, cancelled,
                             [&](const std::string &text) { return sink(text, true); });
    else result = client.Generate(request, cancelled);
    SettleUsage(quota, generation, result);
    if (auto *reply = std::get_if<ai::ChatResponse>(&result))
      ApplyModelReply(completion, *reply, stream, *cancel, *model_cancel);
    else
    {
      model_error = std::get<ai::Error>(result);
      error_reply = ApplyModelError(completion, assistant, *model_error, request.prefix.has_value(),
                                    save_error.has_value());
    }
  }
  catch (...)
  {
    ReportChatInternalError(output, assistant.generation_model, CHAT_NOTIFY_LOC);
    completion.error = "处理回复失败，请重试。";
    completion.state = history::MessageState::Failed;
  }
  lease.Stop();
  if (auto lost = lease.LostError())
  {
    ReportLeaseLost(output, assistant.generation_model, &*lost, CHAT_NOTIFY_LOC);
    if (!cancel->load())
      output.HistoryError(*lost);
    std::cerr << "Generation lease lost before completion\n";
    return;
  }
  const bool manual_stop = lease.ManualStopRequested();
  if (model_error && !save_error && !manual_stop && !cancel->load())
    ReportModelError(output, assistant.generation_model, *model_error, CHAT_NOTIFY_LOC);
  ApplyInterruption(completion, error_reply, manual_stop, cancel->load(), save_error.has_value());
  ++completion.sequence;
  auto saved = history.Finish(generation, completion);
  if (auto *error = std::get_if<history::Error>(&saved))
  {
    output.Report(CompletionSaveErrorEvent(assistant.generation_model, *error,
                                           save_error, save_fail_loc, CHAT_NOTIFY_LOC));
    output.HistoryError(*error);
    std::cerr << "Failed to save the final reply\n";
    return;
  }
  if (save_error)
  {
    ReportReplySaveFailed(output, assistant.generation_model,
                          "Failed to save mid-stream chat reply progress",
                          &*save_error, save_fail_loc.Empty() ? CHAT_NOTIFY_LOC : save_fail_loc);
  }
  output.Finish(turn, completion, error_reply);
}
} // namespace generation::detail
