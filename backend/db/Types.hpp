#pragma once

#include "notify/Types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace db
{
  enum class ErrorCode
  {
    InvalidArgument,
    Unavailable,
    PoolExhausted,
    Timeout,
    Conflict,
    Query,
    OutcomeUnknown,
    Internal
  };

  struct Error
  {
    ErrorCode code;
    std::string message; // 内部诊断，不直接作为 HTTP 错误返回。
    unsigned int native_code = 0;
    std::string sql_state{};
    notify::SourceLocation location{};
    notify::ErrorOrigin origin = notify::ErrorOrigin::None;
  };

  inline std::string FormatDbCode(const Error &error)
  {
    const char *name = "unknown";
    switch (error.code)
    {
      case ErrorCode::InvalidArgument: name = "invalid_argument"; break;
      case ErrorCode::Unavailable: name = "unavailable"; break;
      case ErrorCode::PoolExhausted: name = "pool_exhausted"; break;
      case ErrorCode::Timeout: name = "timeout"; break;
      case ErrorCode::Conflict: name = "conflict"; break;
      case ErrorCode::Query: name = "query"; break;
      case ErrorCode::OutcomeUnknown: name = "outcome_unknown"; break;
      case ErrorCode::Internal: name = "internal"; break;
    }
    if (error.native_code != 0)
      return std::string(name) + "(" + std::to_string(error.native_code) + ")";
    return name;
  }

  template <typename T>
  using Result = std::variant<T, Error>;
  using Status = Result<std::monostate>;

  using SqlValue = std::variant<std::nullptr_t, std::int64_t, std::uint64_t,
                                double, std::string>;
  using SqlParams = std::vector<SqlValue>;

  struct Rows
  {
    std::vector<std::string> columns;
    std::vector<std::vector<std::optional<std::string>>> values;
  };

  struct WriteResult
  {
    std::uint64_t affected_rows = 0; // SOCI MySQL 的 UPDATE 为匹配行数（CLIENT_FOUND_ROWS）。
    std::uint64_t insert_id = 0;
  };

  struct RedisReply
  {
    enum class Type
    {
      Nil,
      String,
      Integer,
      Array
    };
    Type type = Type::Nil;
    std::string text;
    std::int64_t integer = 0;
    std::vector<RedisReply> elements;
  };
} // namespace db
