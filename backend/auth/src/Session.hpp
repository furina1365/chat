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
  AuthContext ReadAuthenticatedSession(const db::RedisReply &reply, const SessionId &id);
  SessionPage ReadSessionPage(const db::RedisReply &reply, const SessionId &current);
  void CheckDeviceLogout(const db::RedisReply &reply);
} // namespace auth::detail
