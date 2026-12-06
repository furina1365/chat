#pragma once

#include "ai/Types.hpp"
#include "history/Types.hpp"

#include <optional>

class HttpResponse;

namespace chat::detail
{
struct GenerationError
{
  const char *status = "502 Bad Gateway";
  const char *code = "generation_failed";
};

void ApplyModelReply(history::Completion &completion, const ai::ChatResponse &reply,
                     bool stream, const std::atomic<bool> &client_cancel, const std::atomic<bool> &model_cancel);
GenerationError ApplyModelError(history::Completion &completion, const history::Message &assistant,
                                const ai::Error &error, bool has_prefix, bool save_failed);
void ApplyInterruption(history::Completion &completion, GenerationError &error,
                       bool manual_stop, bool client_disconnected, bool save_failed);
const char *InterruptionMessage(bool manual_stop, bool client_disconnected);
void ReplyWithGeneration(HttpResponse &response, history::ConversationId conversation,
                         const history::Turn &turn, const history::Completion &completion,
                         const GenerationError &error, bool stream);

std::optional<notify::Event> ModelErrorEvent(const history::GenerationModel &model, const ai::Error &error,
                                           notify::SourceLocation fallback_location) noexcept;
notify::Event HistoryErrorEvent(const history::GenerationModel &model, const char *event_code,
                                const char *summary, const history::Error *error,
                                notify::SourceLocation fallback_location) noexcept;
notify::Event CompletionSaveErrorEvent(const history::GenerationModel &model, const history::Error &completion_error,
                                       const std::optional<history::Error> &progress_error,
                                       notify::SourceLocation progress_location,
                                       notify::SourceLocation completion_location) noexcept;
} // namespace chat::detail
