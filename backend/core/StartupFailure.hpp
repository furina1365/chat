#pragma once

#include <string>
#include <string_view>

namespace chat::detail
{
inline std::string SanitizeStartupFailureSummary(std::string_view message)
{
  constexpr std::string_view safe_prefixes[] = {
      "Database schema is not ready",
      "Import backend/db/migrations/",
      "Library storage:",
      "Failed to read model configuration",
      "Model configuration",
      "Invalid model base_url",
      "base_url",
      "Unknown model API type",
      "Messages requires setting only one of temperature and top_p",
      "Duplicate model provider/model",
  };
  for (const auto prefix : safe_prefixes)
    if (message.rfind(prefix, 0) == 0)
      return std::string(message);
  return "Server startup failed.";
}
}
