#pragma once

#include "ai/Types.hpp"
#include <nlohmann/json.hpp>

namespace ai
{
  inline std::optional<std::uint64_t> ReadTokenCount(const nlohmann::json &usage, const char *key)
  {
    if (!usage.is_object()) return std::nullopt;
    const auto field = usage.find(key);
    if (field == usage.end() || !field->is_number_integer() ||
        (!field->is_number_unsigned() && field->get<std::int64_t>() < 0))
      return std::nullopt;
    const auto count = field->get<std::uint64_t>();
    if (count > 9007199254740991ULL) return std::nullopt;
    return count;
  }
}
