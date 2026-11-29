#include "Ledger.hpp"
#include "db/src/Support.hpp"

namespace quota
{
namespace
{
// The same settlement ID and Redis timestamp update both scope indexes atomically.
constexpr char ledger_script[] = R"lua(
local clock = redis.call('TIME')
local now = clock[1] * 1000 + math.floor(clock[2] / 1000)
local window = 86400000
local personal_times, personal_records, site_times, site_records = unpack(KEYS)

local function unpack_record(records, id)
  return string.match(redis.call('HGET', records, id), '^(%d+):([01])$')
end

local function prune(times, records)
  local expired = redis.call('ZRANGEBYSCORE', times, '-inf', now - window)
  for _, id in ipairs(expired) do
    local tokens, missing = unpack_record(records, id)
    if tokens ~= '0' then redis.call('HINCRBY', records, 'tokens', '-' .. tokens) end
    if missing == '1' then redis.call('HINCRBY', records, 'missing', -1) end
    redis.call('HDEL', records, id)
  end
  if #expired > 0 then
    redis.call('ZREMRANGEBYSCORE', times, '-inf', now - window)
  end
end

local function add(times, records, id, tokens, missing)
  redis.call('ZADD', times, now, id)
  redis.call('HSET', records, id, tokens .. ':' .. missing)
  redis.call('HINCRBY', records, 'tokens', tokens)
  redis.call('HINCRBY', records, 'missing', missing)
  redis.call('PEXPIREAT', times, now + window)
  redis.call('PEXPIREAT', records, now + window)
end

prune(personal_times, personal_records)
prune(site_times, site_records)

if ARGV[1] == 'settle' then
  local id, tokens, missing = ARGV[4], ARGV[5], ARGV[6]
  if redis.call('HEXISTS', personal_records, id) == 0 then
    add(personal_times, personal_records, id, tokens, missing)
  end
  if redis.call('HEXISTS', site_records, id) == 0 then
    add(site_times, site_records, id, tokens, missing)
  end
  return 1
end

local function view(times, records, limit)
  local confirmed = tonumber(redis.call('HGET', records, 'tokens') or 0)
  local missing = tonumber(redis.call('HGET', records, 'missing') or 0)
  local remaining = confirmed
  local offset = 0
  local batch_size = 128
  while remaining >= limit do
    local oldest = redis.call('ZRANGE', times, offset, offset + batch_size - 1, 'WITHSCORES')
    if #oldest == 0 then break end
    for i = 1, #oldest, 2 do
      local tokens = unpack_record(records, oldest[i])
      remaining = remaining - tonumber(tokens)
      if remaining < limit then
        return {confirmed, missing, tonumber(oldest[i + 1]) + window}
      end
    end
    offset = offset + batch_size
  end
  return {confirmed, missing, 0}
end

return {view(personal_times, personal_records, tonumber(ARGV[2])),
        view(site_times, site_records, tonumber(ARGV[3]))}
)lua";

Usage ParseUsage(const db::RedisReply &result, std::uint64_t limit)
{
  const auto &fields = result.elements;
  if (fields.size() != 3 || fields[0].type != db::RedisReply::Type::Integer ||
      fields[1].type != db::RedisReply::Type::Integer || fields[2].type != db::RedisReply::Type::Integer ||
      fields[0].integer < 0 || fields[1].integer < 0 || fields[2].integer < 0)
    throw db::Error{db::ErrorCode::Internal, "Invalid token quota totals"};
  return {static_cast<std::uint64_t>(fields[0].integer), limit, fields[1].integer > 0,
          fields[2].integer ? std::optional<std::int64_t>(fields[2].integer) : std::nullopt};
}
}

Ledger::Ledger(db::Redis &redis, std::string key_namespace, std::uint64_t personal_limit,
               std::uint64_t site_limit)
    : redis_(redis), key_namespace_(std::move(key_namespace)), personal_limit_(personal_limit), site_limit_(site_limit) {}

std::vector<std::string> Ledger::Arguments(std::uint64_t user, const char *operation) const
{
  const auto personal = key_namespace_ + ":personal:" + std::to_string(user);
  const auto site = key_namespace_ + ":site";
  return {"EVAL", ledger_script, "4", personal + ":times", personal + ":records",
          site + ":times", site + ":records", operation, std::to_string(personal_limit_),
          std::to_string(site_limit_)};
}

UsageSnapshot Ledger::Read(std::uint64_t user) const
{
  auto result = db::Command(redis_, Arguments(user, "read"));
  if (result.elements.size() != 2)
    throw db::Error{db::ErrorCode::Internal, "Invalid token quota totals"};
  return {ParseUsage(result.elements[0], personal_limit_), ParseUsage(result.elements[1], site_limit_)};
}

void Ledger::Settle(std::uint64_t user, std::uint64_t message_id, const std::string &generation_id,
                    const ai::TokenUsage &usage) const
{
  auto args = Arguments(user, "settle");
  args.push_back(std::to_string(message_id) + ":" + generation_id);
  args.push_back(std::to_string(usage.ConfirmedTokens()));
  args.push_back(usage.Missing() ? "1" : "0");
  try { db::Command(redis_, args); }
  catch (const db::Error &error)
  {
    if (error.code != db::ErrorCode::OutcomeUnknown) throw;
    db::Command(redis_, args);
  }
}
} // namespace quota
