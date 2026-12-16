#pragma once

#include "ai/Types.hpp"
#include "history/Types.hpp"

namespace ai
{
class ModelClient;
class ModelManager;
}

namespace generation::detail
{
const ai::ModelClient *PrefixClient(const ai::ModelManager &models, const history::Message &message);
ai::ChatRequest BuildModelRequest(const history::Message &assistant, bool continuing,
                                 const std::vector<history::Message> &context,
                                 const std::vector<attachments::Input> &files = {});
} // namespace generation::detail
