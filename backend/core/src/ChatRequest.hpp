#pragma once

#include "ai/Types.hpp"
#include "history/Types.hpp"

#include <nlohmann/json.hpp>

namespace ai
{
class ModelClient;
class ModelManager;
}

namespace chat::detail
{
bool IsContinuingChat(const nlohmann::json &body);
std::vector<attachments::Selection> ReadAttachmentSelections(const nlohmann::json &body);
std::string ReadReasoningEffort(const nlohmann::json &body, bool supported);
const ai::ModelClient *PrefixClient(const ai::ModelManager &models, const history::Message &message);
nlohmann::json ConversationView(const history::ConversationView &view, const ai::ModelManager &models);
ai::ChatRequest BuildModelRequest(const history::Message &assistant, bool continuing,
                                 const std::vector<history::Message> &context,
                                 const std::vector<attachments::Input> &files = {});
} // namespace chat::detail
