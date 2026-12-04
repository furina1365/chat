#pragma once

#include "history/Types.hpp"
#include "http/HttpResponse.hpp"

#include <algorithm>
#include <nlohmann/json.hpp>

namespace chat::detail
{
using Json = nlohmann::json;

inline Json TurnMetadata(history::ConversationId conversation, const history::Turn &turn)
{
  return {{"conversation_id", std::to_string(conversation)},
          {"user_message_id", std::to_string(turn.user_message.id)},
          {"assistant_message_id", std::to_string(turn.assistant_message.id)}};
}

inline void ReplyWithSavedTurn(HttpResponse &response, history::ConversationId conversation,
                               const history::Turn &turn, bool continuing, bool stream)
{
  auto meta = TurnMetadata(conversation, turn);
  if (continuing) meta["snapshot"] = true;
  auto reply = meta;
  const auto &saved = turn.assistant_message;
  reply["finish_reason"] = saved.finish_reason;
  reply["truncated"] = saved.finish_reason == "length";
  if (stream)
  {
    response.StartStream();
    response.SendEvent("meta", meta.dump());
    auto replay = [&](const char *event, const std::string &text) {
      constexpr std::size_t chunk_bytes = 16 * 1024;
      for (std::size_t start = 0; start < text.size();)
      {
        auto end = std::min(start + chunk_bytes, text.size());
        while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80) --end;
        if (!response.SendEvent(event, Json{{"text", text.substr(start, end - start)}}.dump())) return false;
        start = end;
      }
      return true;
    };
    if (!replay("delta", saved.content) || !replay("reasoning_delta", saved.reasoning))
    {
      response.SendEvent("error", "{\"code\":\"slow_client\",\"error\":\"回复接收过慢，请通过历史接口查看。\"}", true);
      return;
    }
    response.SendEvent("done", reply.dump(), true);
  }
  else
  {
    reply["reply"] = saved.content;
    reply["reasoning"] = saved.reasoning;
    response.Reply("200 OK", reply.dump());
  }
}
} // namespace chat::detail
