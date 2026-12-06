#pragma once

#include "ai/Types.hpp"

#include <nlohmann/json.hpp>

namespace ai::detail
{
ErrorCode ClassifyModelHttpError(long status, const nlohmann::json &body, bool reasoning_prefix, bool transfer_complete);
}
