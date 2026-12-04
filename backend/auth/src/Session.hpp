#pragma once

#include "auth/Config.hpp"
#include "auth/Types.hpp"
#include "db/Types.hpp"

#include <functional>

namespace auth::detail
{
  using SessionCommand = std::function<db::RedisReply(const std::vector<std::string> &)>;

  Result<SessionTicket> CreateSession(const Config &config, UserId user_id, const std::string &user_agent,
                                      const SessionReplacement &replacement, const SessionCommand &command);
} // namespace auth::detail
