#include "ModelHttpError.hpp"
#include <algorithm>
#include <cctype>

namespace ai::detail
{
ErrorCode ClassifyModelHttpError(long status, const nlohmann::json &body, bool reasoning_prefix, bool transfer_complete)
{
  if (status == 401 || status == 403)
    return ErrorCode::Authentication;
  if (status == 429)
    return ErrorCode::RateLimited;
  if (status == 413)
    // The HTTP request byte limit is separate from the model context window.
    return ErrorCode::ResourceLimit;

  if ((status == 400 || status == 422) && body.is_object())
  {
    const auto error = body.find("error");
    if (error != body.end() && error->is_object())
    {
      const auto code = error->find("code");
      const auto message = error->find("message");
      std::string text;
      if (message != error->end() && message->is_string())
      {
        text = message->get<std::string>();
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
      }
      if (reasoning_prefix && transfer_complete &&
          ((code != error->end() && (*code == "unsupported_reasoning_prefix" || *code == "reasoning_prefix_unsupported")) ||
           ((text.find("reasoning_content") != text.npos || text.find("reasoning prefix") != text.npos) &&
            (text.find("not support") != text.npos || text.find("unsupported") != text.npos))))
        return ErrorCode::UnsupportedReasoningPrefix;
      if (code != error->end() && *code == "context_length_exceeded")
        return ErrorCode::ContextLengthExceeded;
      for (const auto *phrase : {"context length", "context_length", "context window", "prompt is too long"})
        if (text.find(phrase) != text.npos)
          return ErrorCode::ContextLengthExceeded;
    }
  }
  return ErrorCode::Upstream;
}
} // namespace ai::detail
