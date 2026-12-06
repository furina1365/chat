#pragma once

#include "db/Types.hpp"

#include <cstddef>
#include <string>

namespace db::detail
{
bool MySqlConnectionLost(unsigned int code);
Error MakeMySqlError(ErrorCode code, std::string message, notify::SourceLocation location,
                     unsigned int native_code = 0, std::string sql_state = {});
ErrorCode ClassifyMySqlError(unsigned int code, bool write);
std::string QuoteOption(const std::string &value);
std::string Placeholders(const std::string &sql, std::size_t expected);
} // namespace db::detail
