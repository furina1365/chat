#include "ResponsesClient.hpp"
#include "../ModelResponseState.hpp"
#include "../SseParser.hpp"
#include "../TokenUsage.hpp"

#include <stdexcept>
#include <utility>

namespace ai
{
  using Json = nlohmann::json;

  ResponsesClient::ResponsesClient(ModelConfig config, std::string api_key)
      : ModelClient(std::move(config), std::move(api_key)) {}

  const char *ResponsesClient::Endpoint() const { return "/responses"; }

  namespace
  {
    void ResponsesFinish(const Json &value, ModelResponseState &state)
    {
      const auto status = value.value("status", "");
      if (status == "failed" || status == "cancelled")
        state.failure = Failure(ErrorCode::Upstream, "模型未能完成回复。", CHAT_NOTIFY_LOC);
      else if (status == "incomplete")
      {
        auto details = value.value("incomplete_details", Json::object());
        if (details.is_null())
          details = Json::object();
        state.response.finish_reason = Reason(details.value("reason", ""));
        if (state.response.finish_reason == FinishReason::Other)
          state.failure = Failure(ErrorCode::Upstream, "模型回复未完整生成。", CHAT_NOTIFY_LOC);
      }
      else if (status == "completed")
      {
        if (state.response.finish_reason != FinishReason::Refusal)
          state.response.finish_reason = FinishReason::Stop;
      }
      else
        state.failure = Failure(ErrorCode::InvalidResponse, "模型回复缺少完成状态。", CHAT_NOTIFY_LOC);
    }

  }

  Json ResponsesClient::RequestBody(const ChatRequest &request, bool stream) const
  {
    Json body{{"model", config_.model}, {"stream", stream}};
    Json messages = Json::array();
    for (const auto &message : request.messages)
    {
      Json content = message.content;
      if (!message.images.empty())
      {
        content = Json::array({Json{{"type", "input_text"}, {"text", message.content}}});
        for (const auto &image : message.images)
          content.push_back({{"type", "input_image"}, {"image_url", image.DataUrl()}});
      }
      messages.push_back({{"role", RoleName(message.role)}, {"content", std::move(content)}});
    }
    body["input"] = std::move(messages);
    if (config_.max_output_tokens) body["max_output_tokens"] = *config_.max_output_tokens;
    if (config_.temperature) body["temperature"] = *config_.temperature;
    if (config_.top_p) body["top_p"] = *config_.top_p;
    return body;
  }

  void ResponsesClient::ReadUsage(const Json &value, ModelResponseState &state) const
  {
    if (!value.is_object()) return;
    const auto usage = value.find("usage");
    if (usage == value.end() || !usage->is_object()) return;

    TokenUsage snapshot{ReadTokenCount(*usage, "input_tokens"),
                        ReadTokenCount(*usage, "output_tokens"),
                        ReadTokenCount(*usage, "total_tokens")};
    // 父级计数缺失时，细分项只能确认该维度的用量下限。
    if (const auto details = usage->find("input_tokens_details");
        !snapshot.input_tokens && details != usage->end())
    {
      snapshot.input_tokens = ReadTokenCount(*details, "cached_tokens");
      snapshot.input_complete = false;
    }
    if (const auto details = usage->find("output_tokens_details");
        !snapshot.output_tokens && details != usage->end())
    {
      const auto reasoning = ReadTokenCount(*details, "reasoning_tokens");
      const auto safety = ReadTokenCount(*details, "safety_tokens");
      if (reasoning || safety)
      {
        snapshot.output_tokens = reasoning.value_or(0) + safety.value_or(0);
        snapshot.output_complete = false;
      }
    }
    state.response.usage.Merge(snapshot);
  }

  bool ResponsesClient::ParseEvent(const SseEvent &event, ModelResponseState &state) const
  {
    auto value = Json::parse(event.data);
    if (!value.is_object()) throw std::invalid_argument("无效的流事件");
    const auto type = value.value("type", event.event);
    const bool finished = type == "response.completed" || type == "response.incomplete";
    const bool failed = type == "response.failed";
    if (finished || failed)
    {
      const auto response = value.find("response");
      if (response != value.end()) ReadUsage(*response, state);
    }
    if (value.contains("error") || type == "error" || failed)
    {
      state.failure = Failure(ErrorCode::Upstream, "模型服务返回错误，请稍后重试。", CHAT_NOTIFY_LOC);
      return false;
    }
    if (type == "response.reasoning_summary_text.delta")
      return state.Append(value.at("delta").get<std::string>(), true);
    if (type == "response.output_text.delta" || type == "response.refusal.delta")
    {
      if (type == "response.refusal.delta")
        state.response.finish_reason = FinishReason::Refusal;
      return state.Append(value.at("delta").get<std::string>());
    }
    if (type == "response.output_item.added")
    {
      const auto kind = value.at("item").value("type", "");
      if (kind != "message" && kind != "reasoning")
        throw std::domain_error("当前只支持文字回复");
    }
    if (finished)
    {
      ResponsesFinish(value.at("response"), state);
      state.terminal = true;
      return false;
    }
    return true;
  }

  void ResponsesClient::ParseBody(const Json &value, ModelResponseState &state) const
  {
    const auto &items = value.at("output");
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
    for (const auto &item : items)
    {
      if (item.value("type", "") == "message")
        for (const auto &part : item.at("content")) append(part);
      else if (item.value("type", "") == "reasoning")
      {
        for (const auto &part : item.value("summary", Json::array()))
          if (part.value("type", "") == "summary_text")
            state.Append(part.at("text").get<std::string>(), true);
      }
      else throw std::domain_error("当前只支持文字回复");
    }
    ResponsesFinish(value, state);
  }
} // namespace ai
