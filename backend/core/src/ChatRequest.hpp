#pragma once

#include "generation/Generation.hpp"
#include "history/Types.hpp"

#include <nlohmann/json.hpp>

namespace ai
{
class ModelManager;
}

namespace chat::detail
{
bool IsContinuingChat(const nlohmann::json &body);
generation::Command ReadCommand(const nlohmann::json &body);
nlohmann::json ConversationView(const history::ConversationView &view, const ai::ModelManager &models);
} // namespace chat::detail
