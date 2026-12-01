#pragma once

namespace auth::detail
{
  inline constexpr char write_chat_grant[] = R"(
    local function write_chat_grant(key, grant, expires, max_generations, ...)
      redis.call('HSET',key,'chat_grant',grant,'chat_expires',expires,
        'chat_remaining',max_generations,'chat_max_generations',max_generations,...)
    end
  )";
}
