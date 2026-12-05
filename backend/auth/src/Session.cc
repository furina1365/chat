#include "AuthImpl.hpp"
#include "ChatGrant.hpp"
#include "Session.hpp"
#include "Support.hpp"

namespace auth
{
  Result<SessionTicket> detail::CreateSession(const Config &config, UserId user_id, const std::string &user_agent,
                                              const SessionReplacement &replacement, const SessionCommand &command)
  {
    return detail::Guard<SessionTicket>([&]
                                        {
    if (!user_id) throw Error{ErrorCode::InvalidRequest, "无效用户。"};
    auto token = detail::Random();
    auto id = detail::Hash(token);
    const auto replaced_id = detail::ValidSessionId(replacement.token) ? detail::Hash(replacement.token) : std::string{};
    const auto &prefix = config.session_namespace;
    static const std::string script = std::string(detail::write_chat_grant) + R"(
      local previous_expiry=redis.call('HGET',KEYS[1],'expires')
      if previous_expiry then return tonumber(previous_expiry) end
      local replaced_uid=KEYS[4] and redis.call('HGET',KEYS[4],'uid')
      local replaced_by=KEYS[5] and redis.call('GET',KEYS[5])
      if replaced_by==ARGV[4] then return -1 end
      if replaced_by and not replaced_uid and ARGV[12]~='1' then return -1 end
      local security_stamp=redis.call('GET',KEYS[2])
      if not security_stamp then security_stamp=ARGV[2]; redis.call('SET',KEYS[2],security_stamp) end
      local time=redis.call('TIME'); local now=tonumber(time[1])*1000+math.floor(tonumber(time[2])/1000)
      local expires=now+tonumber(ARGV[3])
      redis.call('ZREMRANGEBYSCORE',KEYS[3],'-inf',now)
      local session={'uid',ARGV[1],'security_stamp',security_stamp,'created',now,'active',now,'expires',expires,'user_agent',ARGV[5]}
      if ARGV[8]~='' then
        write_chat_grant(KEYS[1],ARGV[8],now+tonumber(ARGV[9])*1000,ARGV[10],unpack(session))
      else
        redis.call('HSET',KEYS[1],unpack(session))
      end
      redis.call('PEXPIRE',KEYS[1],ARGV[3])
      redis.call('ZADD',KEYS[3],expires,ARGV[4])
      redis.call('PEXPIRE',KEYS[3],ARGV[3])
      if replaced_uid then
        redis.call('SET',KEYS[5],ARGV[4],'EX',ARGV[11])
        redis.call('ZREM',ARGV[6]..replaced_uid,ARGV[7])
        redis.call('DEL',KEYS[4])
      elseif replaced_by then
        redis.call('SET',KEYS[5],ARGV[4],'KEEPTTL')
      end
      return expires
    )";
    const auto user = std::to_string(user_id);
    const auto devices = prefix + ":devices:";
    std::vector<std::string> args{"EVAL", script, replaced_id.empty() ? "3" : "5", prefix + ":" + id,
        prefix + ":user:" + user, devices + user};
    if (!replaced_id.empty())
    {
      args.push_back(prefix + ":" + replaced_id);
      args.push_back(prefix + ":replaced:" + replaced_id);
    }
    // 保留切换标记，防止已经开始验证的同一旧会话请求再次写入主 Cookie。
    constexpr auto replaced_ttl = std::chrono::minutes(5);
    const auto &chat = config.turnstile.chat;
    args.insert(args.end(), {user, detail::Random(16), std::to_string(config.session_idle_timeout.count() * 1000),
        id, detail::SessionUserAgent(user_agent), devices, replaced_id, config.turnstile.enabled ? detail::Random() : std::string{},
        std::to_string(chat.credential_ttl.count()), std::to_string(chat.credential_max_generations),
        std::to_string(std::chrono::duration_cast<std::chrono::seconds>(replaced_ttl).count()), replacement.recover ? "1" : "0"});
    db::RedisReply reply;
    try { reply = command(args); }
    catch (const db::Error &error)
    {
      if (error.code != db::ErrorCode::OutcomeUnknown) throw;
      try { reply = command(args); }
      catch (const db::Error &) { throw error; }
      if (reply.type != db::RedisReply::Type::Integer || reply.integer <= 0) throw error;
    }
    if (reply.type != db::RedisReply::Type::Integer)
      throw Error{ErrorCode::Unavailable, "服务暂不可用，请稍后重试。", std::nullopt, CHAT_NOTIFY_LOC, notify::ErrorOrigin::Redis};
    if (reply.integer == -1) throw Error{ErrorCode::SessionChanged, "浏览器的登录会话已变化。"};
    if (reply.integer <= 0)
      throw Error{ErrorCode::Unavailable, "服务暂不可用，请稍后重试。", std::nullopt, CHAT_NOTIFY_LOC, notify::ErrorOrigin::Redis};
    return SessionTicket{{user_id, id}, token, TimePoint(std::chrono::milliseconds(reply.integer))}; });
  }
  Result<SessionTicket> Auth::Impl::CreateSession(UserId user_id, const std::string &user_agent,
                                                 const SessionReplacement &replacement)
  {
    return detail::CreateSession(config, user_id, user_agent, replacement,
        [&](const auto &args) { return db::Command(redis, args); });
  }

  AuthContext detail::ReadAuthenticatedSession(const db::RedisReply &reply, const SessionId &id)
  {
    if (reply.type != db::RedisReply::Type::String)
      throw Error{ErrorCode::Unauthenticated, "登录已过期，请重新登录。"};
    return {std::stoull(reply.text), id};
  }

  SessionPage detail::ReadSessionPage(const db::RedisReply &reply, const SessionId &current)
  {
    if (reply.type != db::RedisReply::Type::Array)
      throw Error{ErrorCode::Unauthenticated, "登录已过期，请重新登录。"};
    SessionPage page;
    page.next_cursor = reply.elements.at(0).text;
    for (const auto &item : reply.elements.at(1).elements)
    {
      const auto &values = item.elements;
      auto time = [&](std::size_t i) { return TimePoint(std::chrono::milliseconds(std::stoll(values.at(i).text))); };
      page.items.push_back({values.at(0).text, values.at(1).text, time(2), time(3), time(4), values.at(0).text == current});
    }
    return page;
  }

  void detail::CheckDeviceLogout(const db::RedisReply &reply)
  {
    if (reply.integer == -1) throw Error{ErrorCode::Unauthenticated, "登录已过期，请重新登录。"};
    if (!reply.integer) throw Error{ErrorCode::NotFound, "该设备已退出或不存在。"};
  }

  Result<AuthContext> Auth::Authenticate(const std::string &token, const std::string &user_agent)
  {
    return detail::Guard<AuthContext>([&]
                                      {
    if (!detail::ValidSessionId(token))
      throw Error{ErrorCode::Unauthenticated, "请先登录。"};
    auto id = detail::Hash(token);
    static const std::string script = R"(
      local uid=redis.call('HGET',KEYS[1],'uid'); if not uid then return false end
      local devices=ARGV[3]..uid
      local security_stamp=redis.call('GET',ARGV[1]..uid)
      if not security_stamp or security_stamp~=redis.call('HGET',KEYS[1],'security_stamp') then redis.call('DEL',KEYS[1]); redis.call('ZREM',devices,ARGV[4]); return false end
      local time=redis.call('TIME'); local now=tonumber(time[1])*1000+math.floor(tonumber(time[2])/1000)
      local active=tonumber(redis.call('HGET',KEYS[1],'active'))
      if now-active>=tonumber(ARGV[2]) then redis.call('DEL',KEYS[1]); redis.call('ZREM',devices,ARGV[4]); return false end
      local expires=now+tonumber(ARGV[2])
      redis.call('HSET',KEYS[1],'active',now,'expires',expires)
      redis.call('PEXPIRE',KEYS[1],ARGV[2])
      if ARGV[5]~='' and (redis.call('HGET',KEYS[1],'user_agent') or '')=='' then redis.call('HSET',KEYS[1],'user_agent',ARGV[5]) end
      redis.call('ZREMRANGEBYSCORE',devices,'-inf',now)
      redis.call('ZADD',devices,expires,ARGV[4])
      redis.call('PEXPIRE',devices,ARGV[2])
      return uid
    )";
    auto reply = db::Command(impl_->redis, {"EVAL", script, "1", impl_->config.session_namespace + ":" + id,
        impl_->config.session_namespace + ":user:", std::to_string(impl_->config.session_idle_timeout.count() * 1000),
        impl_->config.session_namespace + ":devices:", id, detail::SessionUserAgent(user_agent)});
    return detail::ReadAuthenticatedSession(reply, id); });
  }
  Result<SessionPage> Auth::ListSessions(const AuthContext &context, const std::string &cursor)
  {
    return detail::Guard<SessionPage>([&]
                                      {
    detail::ValidateSessionCursor(cursor);
    static const std::string script = R"(
      local security_stamp=redis.call('GET',KEYS[2])
      if not security_stamp or redis.call('HGET',KEYS[1],'uid')~=ARGV[1] or redis.call('HGET',KEYS[1],'security_stamp')~=security_stamp then return false end
      local time=redis.call('TIME'); local now=tonumber(time[1])*1000+math.floor(tonumber(time[2])/1000)
      redis.call('ZREMRANGEBYSCORE',KEYS[3],'-inf',now)
      local page=redis.call('ZSCAN',KEYS[3],ARGV[2],'COUNT',50)
      local result={}
      for i=1,#page[2],2 do
        local id=page[2][i]; local key=ARGV[3]..id
        local fields=redis.call('HMGET',key,'uid','security_stamp','user_agent','created','active')
        if fields[1]==ARGV[1] and fields[2]==security_stamp and fields[5] and now-tonumber(fields[5])<tonumber(ARGV[4]) then
          table.insert(result,{id,fields[3] or '',fields[4],fields[5],tostring(tonumber(fields[5])+tonumber(ARGV[4]))})
        else
          redis.call('ZREM',KEYS[3],id)
        end
      end
      return {page[1],result}
    )";
    auto prefix = impl_->config.session_namespace;
    auto user = std::to_string(context.user_id);
    auto reply = db::Command(impl_->redis, {"EVAL", script, "3", prefix + ":" + context.session_id,
        prefix + ":user:" + user, prefix + ":devices:" + user, user, cursor, prefix + ":",
        std::to_string(impl_->config.session_idle_timeout.count() * 1000)});
    return detail::ReadSessionPage(reply, context.session_id); });
  }
  Status Auth::LogoutDevice(const AuthContext &context, const SessionId &id)
  {
    return detail::Guard<std::monostate>([&]
                                         {
    impl_->Limit("logout_device", std::to_string(context.user_id));
    if (!detail::ValidSessionId(id)) throw Error{ErrorCode::InvalidRequest, "设备会话标识无效。"};
    static const std::string script = R"(
      local security_stamp=redis.call('GET',KEYS[3])
      if not security_stamp or redis.call('HGET',KEYS[1],'uid')~=ARGV[1] or redis.call('HGET',KEYS[1],'security_stamp')~=security_stamp then return -1 end
      if redis.call('HGET',KEYS[2],'uid')~=ARGV[1] or redis.call('HGET',KEYS[2],'security_stamp')~=security_stamp then return 0 end
      redis.call('DEL',KEYS[2]); redis.call('ZREM',KEYS[4],ARGV[2]); return 1
    )";
    auto prefix = impl_->config.session_namespace;
    auto user = std::to_string(context.user_id);
    auto reply = db::Command(impl_->redis, {"EVAL", script, "4", prefix + ":" + context.session_id,
        prefix + ":" + id, prefix + ":user:" + user, prefix + ":devices:" + user, user, id});
    detail::CheckDeviceLogout(reply);
    return std::monostate{}; });
  }
  Status Auth::Logout(const AuthContext &context)
  {
    return detail::Guard<std::monostate>([&]
                                         {
    static const std::string script = "if redis.call('HGET',KEYS[1],'uid')==ARGV[1] then redis.call('DEL',KEYS[1]); redis.call('ZREM',KEYS[2],ARGV[2]) end; return 1";
    db::Command(impl_->redis, {"EVAL", script, "2", impl_->config.session_namespace + ":" + context.session_id,
        impl_->config.session_namespace + ":devices:" + std::to_string(context.user_id), std::to_string(context.user_id), context.session_id});
    return std::monostate{}; });
  }
  Status Auth::Impl::RevokeAll(UserId user_id)
  {
    return detail::Guard<std::monostate>([&]
                                         {
    static const std::string script = "redis.call('SET',KEYS[1],ARGV[1]); redis.call('DEL',KEYS[2]); return 1";
    db::Command(redis, {"EVAL", script, "2", config.session_namespace + ":user:" + std::to_string(user_id),
        config.session_namespace + ":devices:" + std::to_string(user_id), detail::Random(16)});
    return std::monostate{}; });
  }
} // namespace auth
