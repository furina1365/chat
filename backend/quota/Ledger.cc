#include "Ledger.hpp"
#include "db/src/Support.hpp"
#include "notify/Notify.hpp"

#include <iostream>

namespace quota
{
namespace
{
// The same settlement ID and original timestamp update both scope indexes.
constexpr char ledger_script[] = R"lua(
local clock = redis.call('TIME')
local now = clock[1] * 1000 + math.floor(clock[2] / 1000)
local window = 86400000
local personal_times, personal_records, site_times, site_records = unpack(KEYS)

local function unpack_record(records, id)
  return string.match(redis.call('HGET', records, id), '^(%d+):([01])$')
end

local function prune(times, records)
  local cutoff = now - window
  local expired = redis.call('ZRANGEBYSCORE', times, '-inf', cutoff, 'LIMIT', 0, 256)
  for _, id in ipairs(expired) do
    local tokens, missing = unpack_record(records, id)
    if tokens ~= '0' then redis.call('HINCRBY', records, 'tokens', '-' .. tokens) end
    if missing == '1' then redis.call('HINCRBY', records, 'missing', -1) end
    redis.call('HDEL', records, id)
  end
  if #expired > 0 then
    redis.call('ZREM', times, unpack(expired))
  end
  return #expired < 256 or redis.call('ZCOUNT', times, '-inf', cutoff) == 0
end

local function add(times, records, id, tokens, missing, settled_at)
  redis.call('ZADD', times, settled_at, id)
  redis.call('HSET', records, id, tokens .. ':' .. missing)
  redis.call('HINCRBY', records, 'tokens', tokens)
  redis.call('HINCRBY', records, 'missing', missing)
  local newest = redis.call('ZREVRANGE', times, 0, 0, 'WITHSCORES')
  local expires_at = tonumber(newest[2]) + window
  redis.call('PEXPIREAT', times, expires_at)
  redis.call('PEXPIREAT', records, expires_at)
end

if ARGV[1] == 'settle' then
  local id, tokens, missing, settled_at = ARGV[4], ARGV[5], ARGV[6], tonumber(ARGV[7])
  if settled_at <= now - window then return 1 end
  if redis.call('HEXISTS', personal_records, id) == 0 then
    add(personal_times, personal_records, id, tokens, missing, settled_at)
  end
  if redis.call('HEXISTS', site_records, id) == 0 then
    add(site_times, site_records, id, tokens, missing, settled_at)
  end
  return 1
end

local personal_current = prune(personal_times, personal_records)
local site_current = prune(site_times, site_records)
if not personal_current or not site_current then return {} end

local function view(times, records, limit)
  local confirmed = tonumber(redis.call('HGET', records, 'tokens') or 0)
  local missing = tonumber(redis.call('HGET', records, 'missing') or 0)
  if ARGV[1] == 'check' then return {confirmed, missing, 0} end
  local remaining = confirmed
  local offset = 0
  local batch_size = 128
  while remaining >= limit and offset < 2048 do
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
}

Usage detail::ParseUsage(const db::RedisReply &result, std::uint64_t limit)
{
  const auto &fields = result.elements;
  if (fields.size() != 3 || fields[0].type != db::RedisReply::Type::Integer ||
      fields[1].type != db::RedisReply::Type::Integer || fields[2].type != db::RedisReply::Type::Integer ||
      fields[0].integer < 0 || fields[1].integer < 0 || fields[2].integer < 0)
    throw db::Error{db::ErrorCode::Internal, "Invalid token quota totals", 0, {}, CHAT_NOTIFY_LOC, notify::ErrorOrigin::Redis};
  return {static_cast<std::uint64_t>(fields[0].integer), limit, fields[1].integer > 0,
          fields[2].integer ? std::optional<std::int64_t>(fields[2].integer) : std::nullopt};
}

Ledger::Ledger(db::Redis &redis, std::string key_namespace, std::uint64_t personal_limit,
               std::uint64_t site_limit, notify::Service *notifications)
    : Ledger([&redis](const auto &arguments) { return db::Command(redis, arguments); },
             std::move(key_namespace), personal_limit, site_limit, notifications) {}

Ledger::Ledger(RedisCommand command, std::string key_namespace, std::uint64_t personal_limit,
               std::uint64_t site_limit, notify::Service *notifications)
    : command_(std::move(command)), key_namespace_(std::move(key_namespace)), personal_limit_(personal_limit),
      site_limit_(site_limit), notifications_(notifications), retry_([this] { RetryPending(); }) {}

Ledger::~Ledger()
{
  {
    std::lock_guard<std::mutex> lock(mutex_);
    stopping_ = true;
  }
  retry_ready_.notify_one();
  retry_.join();
  if (!pending_.empty())
    std::cerr << "Token quota ledger closed with " << pending_.size() << " pending settlements\n";
}

std::vector<std::string> Ledger::Arguments(std::uint64_t user, const char *operation) const
{
  const auto personal = key_namespace_ + ":personal:" + std::to_string(user);
  const auto site = key_namespace_ + ":site";
  return {"EVAL", ledger_script, "4", personal + ":times", personal + ":records",
          site + ":times", site + ":records", operation, std::to_string(personal_limit_),
          std::to_string(site_limit_)};
}

UsageSnapshot Ledger::Read(std::uint64_t user, bool estimate_recovery) const
{
  const auto args = Arguments(user, estimate_recovery ? "read" : "check");
  constexpr db::ErrorCode unavailable = db::ErrorCode::Unavailable;
  for (int batch = 0; batch < 4; ++batch)
  {
    std::uint64_t revision;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!pending_.empty())
        throw db::Error{unavailable, "Token quota settlement pending", 0, {}, CHAT_NOTIFY_LOC, notify::ErrorOrigin::Redis};
      revision = pending_revision_;
    }
    auto result = command_(args);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!pending_.empty())
        throw db::Error{unavailable, "Token quota settlement pending", 0, {}, CHAT_NOTIFY_LOC, notify::ErrorOrigin::Redis};
      // The Redis result can predate a settlement that queued and finished during the read.
      if (revision != pending_revision_) continue;
    }
    if (result.elements.size() == 2)
      return {detail::ParseUsage(result.elements[0], personal_limit_), detail::ParseUsage(result.elements[1], site_limit_)};
    if (result.type != db::RedisReply::Type::Array || !result.elements.empty())
      throw db::Error{db::ErrorCode::Internal, "Invalid token quota totals", 0, {}, CHAT_NOTIFY_LOC, notify::ErrorOrigin::Redis};
  }
  throw db::Error{unavailable, "Token quota read could not catch up", 0, {}, CHAT_NOTIFY_LOC, notify::ErrorOrigin::Redis};
}

void Ledger::Settle(std::uint64_t user, std::uint64_t message_id, const std::string &generation_id,
                    const ai::TokenUsage &usage) const
{
  Settlement settlement{user, std::to_string(message_id) + ":" + generation_id,
                        usage.ConfirmedTokens(), usage.Missing(), db::NowMs()};
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!pending_.empty())
    {
      // Only calls that already passed the model-worker gate can add an entry while admission is closed.
      pending_.push_back(std::move(settlement));
      return;
    }
  }
  try { Write(settlement); }
  catch (const db::Error &error)
  {
    bool entered_pending = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (pending_.empty())
      {
        ++pending_revision_;
        entered_pending = true;
        std::cerr << "Token quota settlement pending for message " << message_id << '\n';
      }
      pending_.push_back(std::move(settlement));
      retry_ready_.notify_one();
    }
    if (entered_pending && notifications_)
    {
      notify::Event event;
      event.severity = notify::Severity::Warning;
      event.event_code = "quota_settlement_pending";
      event.component = "quota";
      event.location = CHAT_NOTIFY_LOC;
      event.summary = "Token quota settlement failed and entered pending retry queue";
      event.db_code = db::FormatDbCode(error);
      notifications_->Report(std::move(event));
    }
  }
}

void Ledger::Write(const Settlement &settlement) const
{
  auto args = Arguments(settlement.user, "settle");
  args.push_back(settlement.id);
  args.push_back(std::to_string(settlement.tokens));
  args.push_back(settlement.missing ? "1" : "0");
  args.push_back(std::to_string(settlement.time));
  auto result = command_(args);
  if (result.type != db::RedisReply::Type::Integer || result.integer != 1)
    throw db::Error{db::ErrorCode::Internal, "Invalid token quota settlement response", 0, {}, CHAT_NOTIFY_LOC, notify::ErrorOrigin::Redis};
}

void Ledger::RetryPending()
{
  std::unique_lock<std::mutex> lock(mutex_);
  while (!stopping_)
  {
    retry_ready_.wait(lock, [this] { return stopping_ || !pending_.empty(); });
    if (retry_ready_.wait_for(lock, std::chrono::seconds(1), [this] { return stopping_; })) return;
    while (!stopping_ && !pending_.empty())
    {
      auto settlement = pending_.front();
      lock.unlock();
      bool written = false;
      try { Write(settlement); written = true; }
      catch (const db::Error &) {}
      lock.lock();
      if (written) pending_.pop_front();
      else break;
    }
  }
}
} // namespace quota
