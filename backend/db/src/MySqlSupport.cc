#include "MySqlSupport.hpp"

#include <stdexcept>
#include <utility>

namespace db::detail
{
bool MySqlConnectionLost(unsigned int code)
{
  return code == 1053 || code == 1927 || code == 2006 || code == 2013 || code == 2055 || code == 4031;
}
Error MakeMySqlError(ErrorCode code, std::string message, notify::SourceLocation location,
                     unsigned int native_code, std::string sql_state)
{
  return Error{code, std::move(message), native_code, std::move(sql_state), location, notify::ErrorOrigin::MySql};
}
ErrorCode ClassifyMySqlError(unsigned int code, bool write)
{
  if (code == 4031) return ErrorCode::Unavailable;
  return MySqlConnectionLost(code) ? (write ? ErrorCode::OutcomeUnknown : ErrorCode::Unavailable)
                                  : code == 1062 ? ErrorCode::Conflict
                                  : code == 1205 || code == 3024 ? ErrorCode::Timeout : ErrorCode::Query;
}
std::string QuoteOption(const std::string &value)
{
  std::string quoted = "'";
  for (char c : value)
  {
    if (c == '\0') throw std::invalid_argument("MySQL connection configuration must not contain NUL");
    if (c == '\'' || c == '\\') quoted += '\\';
    quoted += c;
  }
  return quoted + '\'';
}
// 保留调用方的 ? 参数约定；值交给 SOCI use()，不拼接到 SQL 中。
std::string Placeholders(const std::string &sql, std::size_t expected)
{
  std::string result;
  std::size_t count = 0;
  char quote = 0;
  for (std::size_t i = 0; i < sql.size(); ++i)
  {
    char c = sql[i];
    if (quote)
    {
      result += c;
      if (c == '\\' && i + 1 < sql.size()) result += sql[++i];
      else if (c == quote)
      {
        if (i + 1 < sql.size() && sql[i + 1] == quote) result += sql[++i];
        else quote = 0;
      }
    }
    else if (c == '\'' || c == '"' || c == '`') { quote = c; result += c; }
    else if (c == '?') result += ":p" + std::to_string(count++);
    else result += c;
  }
  if (count != expected) throw MakeMySqlError(ErrorCode::InvalidArgument, "SQL 占位参数数量不符", CHAT_NOTIFY_LOC);
  return result;
}
} // namespace db::detail
