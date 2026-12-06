#include "ChatRequest.hpp"
#include "HttpSupport.hpp"
#include "ai/ModelManager.hpp"
#include "common/AssistantText.hpp"

namespace chat::detail
{
bool IsContinuingChat(const Json &body)
{
  const int actions = body.contains("content") + body.contains("regenerate_message_id") + body.contains("continue_message_id");
  const bool continuing = body.contains("continue_message_id");
  if (actions != 1 || continuing != body.contains("continue_from"))
    throw std::invalid_argument("chat action");
  return continuing;
}

std::string ReadReasoningEffort(const Json &body, bool supported)
{
  if (body.contains("reasoning_effort"))
  {
    auto effort = String(body, "reasoning_effort");
    if (!supported || (effort != "high" && effort != "max"))
      throw std::invalid_argument("reasoning_effort");
    return effort;
  }
  return supported ? "high" : "";
}

const ai::ModelClient *PrefixClient(const ai::ModelManager &models, const history::Message &message)
{
  const auto &model = message.generation_model;
  const auto *client = models.Find(model.provider, model.model);
  return client && client->SupportsPrefixCompletion(!HasMeaningfulText(message.content)) ? client : nullptr;
}

Json ConversationView(const history::ConversationView &view, const ai::ModelManager &models)
{
  auto result = ConversationView(view);
  if (!view.conversation.active_message_id && !view.messages.empty())
  {
    const auto &message = view.messages.back();
    if (message.CanContinue() && PrefixClient(models, message))
      result["messages"].back()["continue_from"] = message.generation_id;
  }
  return result;
}

ai::ChatRequest BuildModelRequest(const history::Message &assistant, bool continuing,
                                 const std::vector<history::Message> &context)
{
  ai::ChatRequest request;
  if (continuing) request.prefix = ai::AssistantPrefix{assistant.content, assistant.reasoning};
  const auto &effort = assistant.generation_model.reasoning_effort;
  if (!effort.empty())
    request.reasoning_effort = effort == "max" ? ai::ReasoningEffort::Max : ai::ReasoningEffort::High;
  constexpr std::size_t max_user_context_bytes = 240 * 1024;
  std::size_t user_bytes = 0, assistant_bytes = 0;
  for (const auto &message : context)
  {
    if (message.role == history::Role::User) user_bytes += message.content.size();
    else assistant_bytes += message.content.size();
    if (user_bytes > max_user_context_bytes || assistant_bytes > kMaxAssistantTextBytes)
      throw history::Error{history::ErrorCode::InvalidRequest, "对话过长，请新建对话。"};
    if (message.role == history::Role::Assistant && !HasMeaningfulText(message.content))
    {
      if (!request.messages.empty()) request.messages.pop_back();
      continue;
    }
    request.messages.push_back({message.role == history::Role::User ? ai::Role::User : ai::Role::Assistant, message.content});
  }
  return request;
}
} // namespace chat::detail
