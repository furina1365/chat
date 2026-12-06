#pragma once

#include "notify/Types.hpp"
#include <nlohmann/json.hpp>

#include <optional>

namespace notify::detail
{
std::string ComputeFeishuSignature(const std::string &timestamp, const std::string &secret);
nlohmann::json BuildAlertCardPayload(const AlertEnvelope &alert);
nlohmann::json BuildSummaryCardPayload(const SummaryEnvelope &summary);
std::optional<int> ExtractFeishuApiCode(const nlohmann::json &parsed);
} // namespace notify::detail
