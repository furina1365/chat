#include "MessagesClient.hpp"
#include "../ModelResponseState.hpp"
#include "../SseParser.hpp"
#include "../TokenUsage.hpp"

#include <stdexcept>
#include <utility>

namespace ai
{
  using Json = nlohmann::json;

  MessagesClient::MessagesClient(ModelConfig config, std::string api_key)
      : ModelClient(std::move(config), std::move(api_key)) {}

  const char *MessagesClient::Endpoint() const { return "/messages"; }

  std::vector<std::string> MessagesClient::AuthHeaders(const std::string &key) const
  {
    return {"x-api-key: " + key, "anthropic-version: 2023-06-01"};
  }

  Json MessagesClient::RequestBody(const ChatRequest &request, bool stream) const
  {
    Json body{{"model", config_.model}, {"stream", stream}};
    Json messages = Json::array();
    std::string system;
    bool conversation_started = false;
    for (const auto &message : request.messages)
    {
      const char *role = RoleName(message.role);
      if (message.role == Role::Developer)
        throw std::domain_error("Messages 不支持 developer 角色");
      if (message.role == Role::System)
      {
        if (conversation_started)
          throw std::domain_error("Messages 的 system 消息必须放在开头");
        if (!system.empty())
          system += "\n\n";
        system += message.content;
      }
      else
      {
        Json content = message.content;
        if (!message.images.empty())
        {
          content = Json::array({Json{{"type", "text"}, {"text", message.content}}});
          for (const auto &image : message.images)
            content.push_back({{"type", "image"}, {"source", {
                {"type", "base64"}, {"media_type", image.mime_type}, {"data", image.base64}}}});
        }
        messages.push_back({{"role", role}, {"content", std::move(content)}});
        conversation_started = true;
      }
    }
    body["messages"] = std::move(messages);
    if (!system.empty())
      body["system"] = system;
    if (config_.max_output_tokens)
      body["max_tokens"] = *config_.max_output_tokens;
    else
      body["max_tokens"] = 4096;
    if (config_.temperature)
      body["temperature"] = *config_.temperature;
    if (config_.top_p)
      body["top_p"] = *config_.top_p;
    return body;
  }

  static void ReadMessageUsage(const Json &value, ModelResponseState &state, bool output_complete)
  {
    const auto usage = value.find("usage");
    if (usage == value.end() || !usage->is_object()) return;

    auto &input = state.messages_input_usage;
    auto update = [&](const char *key, std::optional<std::uint64_t> &known)
    {
      if (auto count = ReadTokenCount(*usage, key)) known = count;
      return usage->contains(key);
    };
    update("input_tokens", input.uncached);
    input.cache_read_reported |= update("cache_read_input_tokens", input.cache_read);
    input.cache_creation_reported |= update("cache_creation_input_tokens", input.cache_creation);
    if (const auto details = usage->find("cache_creation"); details != usage->end())
    {
      input.cache_creation_reported = true;
      if (auto count = ReadTokenCount(*details, "ephemeral_5m_input_tokens")) input.cache_creation_5m = count;
      if (auto count = ReadTokenCount(*details, "ephemeral_1h_input_tokens")) input.cache_creation_1h = count;
    }
    auto cache_creation = input.cache_creation;
    if (!cache_creation && (input.cache_creation_5m || input.cache_creation_1h))
      cache_creation = input.cache_creation_5m.value_or(0) + input.cache_creation_1h.value_or(0);

    TokenUsage snapshot{};
    if (input.uncached || input.cache_read || cache_creation)
      snapshot.input_tokens = input.uncached.value_or(0) + input.cache_read.value_or(0) +
                              cache_creation.value_or(0);
    // A no-cache response may omit both cache fields.
    snapshot.input_complete = input.uncached.has_value() &&
                              (!input.cache_read_reported || input.cache_read.has_value()) &&
                              (!input.cache_creation_reported || input.cache_creation.has_value());
    snapshot.output_tokens = ReadTokenCount(*usage, "output_tokens");
    snapshot.output_complete = output_complete;
    state.response.usage.Merge(snapshot);
  }

  void MessagesClient::ReadUsage(const Json &value, ModelResponseState &state) const
  {
    ReadMessageUsage(value, state, true);
  }

  bool MessagesClient::ParseEvent(const SseEvent &event, ModelResponseState &state) const
  {
    auto value = Json::parse(event.data);
    if (!value.is_object()) throw std::invalid_argument("无效的流事件");
    const auto type = value.value("type", event.event);
    if (value.contains("error") || type == "error" || type == "response.failed")
    {
      ReadMessageUsage(value, state, true);
      state.failure = Failure(ErrorCode::Upstream, "模型服务返回错误，请稍后重试。", CHAT_NOTIFY_LOC);
      return false;
    }
    if (type == "message_start")
    {
      const auto message = value.find("message");
      if (message != value.end()) ReadMessageUsage(*message, state, false);
    }
    if (type == "content_block_start")
    {
      auto block = value.at("content_block");
      auto kind = block.value("type", "");
      if (kind == "tool_use" || kind == "server_tool_use")
        throw std::domain_error("当前只支持文字回复");
      if (kind == "text")
        return state.Append(block.value("text", ""));
      if (kind == "thinking")
        return state.Append(block.value("thinking", ""), true);
    }
    if (type == "content_block_delta" && value.at("delta").value("type", "") == "text_delta")
      return state.Append(value["delta"].at("text").get<std::string>());
    if (type == "content_block_delta" && value.at("delta").value("type", "") == "thinking_delta")
      return state.Append(value["delta"].at("thinking").get<std::string>(), true);
    if (type == "message_delta")
    {
      const auto delta = value.find("delta");
      const bool has_reason = delta != value.end() && delta->contains("stop_reason") &&
                              !delta->at("stop_reason").is_null();
      ReadMessageUsage(value, state, has_reason && delta->at("stop_reason").is_string());
      if (!has_reason) return true;
      const auto reason = delta->at("stop_reason").get<std::string>();
      if (reason == "tool_use")
        throw std::domain_error("当前只支持文字回复");
      state.response.finish_reason = Reason(reason);
      state.finish_seen = true;
    }
    if (type == "message_stop")
    {
      if (!state.finish_seen)
        state.failure = Failure(ErrorCode::InvalidResponse, "模型流缺少结束原因。", CHAT_NOTIFY_LOC);
      state.terminal = true;
      return false;
    }
    return true;
  }

  void MessagesClient::ParseBody(const Json &value, ModelResponseState &state) const
  {
    if (value.contains("error"))
    {
      state.failure = Failure(ErrorCode::Upstream, "模型服务返回错误，请稍后重试。", CHAT_NOTIFY_LOC);
      return;
    }
    const auto &items = value.at("content");
    if (!items.is_array()) throw std::invalid_argument("回复格式无效");
    auto append = [&state](const Json &part)
    {
      auto kind = part.value("type", "");
      if (kind == "output_text" || kind == "text")
        state.Append(part.at("text").get<std::string>());
      else if (kind == "thinking")
        state.Append(part.at("thinking").get<std::string>(), true);
      else if (kind == "refusal")
      {
        state.Append(part.at("refusal").get<std::string>());
        state.response.finish_reason = FinishReason::Refusal;
      }
      else if (kind == "tool_use" || kind == "function_call")
        throw std::domain_error("当前只支持文字回复");
    };
    for (const auto &item : items) append(item);
    auto reason = value.at("stop_reason").get<std::string>();
    if (reason == "tool_use") throw std::domain_error("当前只支持文字回复");
    state.response.finish_reason = Reason(reason);
  }
} // namespace ai
