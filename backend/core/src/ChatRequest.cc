#include "ChatRequest.hpp"
#include "HttpSupport.hpp"

namespace chat::detail
{
bool IsContinuingChat(const Json &body)
{
  const bool sending = body.contains("content") || body.contains("attachments");
  const int actions = sending + body.contains("regenerate_message_id") + body.contains("continue_message_id");
  const bool continuing = body.contains("continue_message_id");
  if (actions != 1 || continuing != body.contains("continue_from"))
    throw std::invalid_argument("chat action");
  return continuing;
}

namespace
{
std::optional<std::vector<attachments::Selection>> ReadAttachmentSelections(const Json &body)
{
  if (!body.contains("attachments")) return std::nullopt;
  const auto &files = body.at("attachments");
  // 保留非法数量，待模型校验后统一拒绝，超限时无需解析每个元素。
  std::vector<attachments::Selection> result;
  if (!files.is_array() || files.size() > attachments::MaxPerMessage) return result;
  for (const auto &file : files)
  {
    if (!file.is_object() || file.size() != 2) throw std::invalid_argument("attachment");
    const auto id = Id(file, "id");
    const auto mode = String(file, "mode");
    if (mode != "text" && mode != "image") throw std::invalid_argument("attachment mode");
    result.push_back({id, mode == "image" ? attachments::Mode::Image : attachments::Mode::Text});
  }
  return result;
}
} // namespace

generation::Command ReadCommand(const Json &body)
{
  const bool continuing = IsContinuingChat(body);
  const auto conversation = Id(body, "conversation_id");
  auto request_id = String(body, "request_id");
  if (continuing)
  {
    if (body.contains("provider") || body.contains("model") || body.contains("reasoning_effort"))
      throw std::invalid_argument("continuation model");
    return {conversation, std::move(request_id),
            generation::Continue{Id(body, "continue_message_id"), String(body, "continue_from")}};
  }
  generation::ModelSelection model{String(body, "provider"), String(body, "model"), std::nullopt};
  if (body.contains("reasoning_effort")) model.reasoning_effort = String(body, "reasoning_effort");
  if (body.contains("regenerate_message_id"))
    return {conversation, std::move(request_id),
            generation::Regenerate{std::move(model), Id(body, "regenerate_message_id")}};
  return {conversation, std::move(request_id),
          generation::Send{std::move(model), body.value("content", std::string{}), ReadAttachmentSelections(body)}};
}

Json ConversationView(const history::ConversationView &view, const ai::ModelManager &models)
{
  auto result = ConversationView(view);
  if (!view.sync_token.empty()) result["sync_token"] = view.sync_token;
  if (view.retained) result["retained"] = view.retained;
  if (!view.conversation.active_message_id && !view.messages.empty())
  {
    const auto &message = view.messages.back();
    if (generation::CanContinue(models, message))
      result["messages"].back()["continue_from"] = message.generation_id;
  }
  return result;
}
} // namespace chat::detail
