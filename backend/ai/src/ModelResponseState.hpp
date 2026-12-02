#pragma once

#include "ai/Types.hpp"

namespace ai
{
  // 每次请求独立持有；协议解析器与公共传输层共用的结果和结束状态。
  struct ModelResponseState
  {
    struct MessagesInputUsage
    {
      std::optional<std::uint64_t> uncached, cache_read, cache_creation;
      std::optional<std::uint64_t> cache_creation_5m, cache_creation_1h;
      bool cache_read_reported = false, cache_creation_reported = false;
    } messages_input_usage;

    std::size_t remaining_text_bytes;
    const TextSink *sink;
    const TextSink *reasoning_sink;
    ChatResponse response;
    std::optional<Error> failure;
    bool terminal = false, finish_seen = false;

    ModelResponseState(std::size_t limit, const TextSink *text, const TextSink *reasoning)
        : remaining_text_bytes(limit), sink(text), reasoning_sink(reasoning) {}

    bool Append(const std::string &text, bool reasoning = false);
  };

  Error Failure(ErrorCode code, std::string text, notify::SourceLocation location = {});
  const char *RoleName(Role role);
  FinishReason Reason(const std::string &value);
} // namespace ai
