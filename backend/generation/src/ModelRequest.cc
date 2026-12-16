#include "ModelRequest.hpp"
#include "generation/Generation.hpp"
#include "ai/ModelManager.hpp"
#include "common/AssistantText.hpp"
#include <openssl/evp.h>

namespace generation
{
bool CanContinue(const ai::ModelManager &models, const history::Message &message)
{
  return message.CanContinue() && detail::PrefixClient(models, message);
}

namespace detail
{
const ai::ModelClient *PrefixClient(const ai::ModelManager &models, const history::Message &message)
{
  const auto &model = message.generation_model;
  const auto *client = models.Find(model.provider, model.model);
  return client && client->SupportsPrefixCompletion(!chat::HasMeaningfulText(message.content)) ? client : nullptr;
}

ai::ChatRequest BuildModelRequest(const history::Message &assistant, bool continuing,
                                 const std::vector<history::Message> &context,
                                 const std::vector<attachments::Input> &files)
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
    auto content = message.content;
    if (!message.attachments.empty() && !chat::HasMeaningfulText(content))
      content = message.id == assistant.parent_id ? "请阅读并概述这些附件的主要内容。" : "（用户发送了附件）";
    if (message.role == history::Role::User) user_bytes += content.size();
    else assistant_bytes += message.content.size();
    if (user_bytes > max_user_context_bytes || assistant_bytes > chat::kMaxAssistantTextBytes)
      throw history::Error{history::ErrorCode::InvalidRequest, "对话过长，请新建对话。"};
    if (message.role == history::Role::Assistant && !chat::HasMeaningfulText(message.content))
    {
      if (!request.messages.empty()) request.messages.pop_back();
      continue;
    }
    request.messages.push_back({message.role == history::Role::User ? ai::Role::User : ai::Role::Assistant, std::move(content)});
  }
  if (!files.empty())
  {
    auto &last = request.messages.back();
    const auto before = last.content.size();
    for (const auto &file : files)
    {
      if (file.attachment.mode == attachments::Mode::Text)
      {
        last.content += "\n\n--- 附件文字：" + file.attachment.item.name + " ---\n";
        last.content += file.content;
        last.content += "\n--- 附件结束 ---";
      }
      else
      {
        last.content += "\n图片附件：" + file.attachment.item.name;
        std::string encoded(4 * ((file.content.size() + 2) / 3) + 1, '\0');
        const auto bytes = EVP_EncodeBlock(reinterpret_cast<unsigned char *>(encoded.data()),
            reinterpret_cast<const unsigned char *>(file.content.data()), static_cast<int>(file.content.size()));
        encoded.resize(static_cast<std::size_t>(bytes));
        last.images.push_back({file.attachment.item.mime_type, std::move(encoded)});
      }
    }
    if (last.content.size() - before + user_bytes > max_user_context_bytes)
      throw history::Error{history::ErrorCode::InvalidRequest, "对话与附件的文字总量过长，请减少附件或新建对话。"};
  }
  return request;
}
} // namespace detail
} // namespace generation
