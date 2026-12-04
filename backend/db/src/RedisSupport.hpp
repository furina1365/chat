#pragma once

#include "db/Types.hpp"

struct redisReply;

namespace db::detail
{
RedisReply ConvertRedisReply(const redisReply &reply);
}
