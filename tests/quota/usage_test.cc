#include "quota/Usage.hpp"

#include <gtest/gtest.h>

namespace
{
db::RedisReply ReportedUsage(std::int64_t tokens, std::int64_t missing, std::int64_t recover_at)
{
  db::RedisReply result;
  result.type = db::RedisReply::Type::Array;
  for (auto value : {tokens, missing, recover_at})
  {
    db::RedisReply field;
    field.type = db::RedisReply::Type::Integer;
    field.integer = value;
    result.elements.push_back(std::move(field));
  }
  return result;
}

TEST(QuotaUsage, PreservesLimitsAndDistinguishesUnknownRecoveryTime)
{
  const auto empty = quota::detail::ParseUsage(ReportedUsage(0, 0, 0), 150);
  EXPECT_EQ(empty.confirmed_tokens, 0U);
  EXPECT_EQ(empty.limit, 150U);
  EXPECT_FALSE(empty.missing_usage);
  EXPECT_FALSE(empty.recover_at);
  const auto exhausted = quota::detail::ParseUsage(ReportedUsage(161, 2, 1710000000000LL), 160);
  EXPECT_EQ(exhausted.confirmed_tokens, 161U);
  EXPECT_EQ(exhausted.limit, 160U);
  EXPECT_TRUE(exhausted.missing_usage);
  EXPECT_EQ(exhausted.recover_at, 1710000000000LL);
}

TEST(QuotaUsage, RejectsMalformedOrNegativeCounterFields)
{
  for (std::size_t index = 0; index < 3; ++index)
  {
    SCOPED_TRACE(index);
    auto wrong_type = ReportedUsage(1, 0, 0);
    wrong_type.elements[index].type = db::RedisReply::Type::String;
    EXPECT_THROW(quota::detail::ParseUsage(wrong_type, 100), db::Error);
    auto negative = ReportedUsage(1, 0, 0);
    negative.elements[index].integer = -1;
    EXPECT_THROW(quota::detail::ParseUsage(negative, 100), db::Error);
  }
  auto short_reply = ReportedUsage(1, 0, 0);
  short_reply.elements.pop_back();
  try
  {
    quota::detail::ParseUsage(short_reply, 100);
    FAIL() << "accepted a quota reply missing its recovery timestamp";
  }
  catch (const db::Error &error)
  {
    EXPECT_EQ(error.code, db::ErrorCode::Internal);
    EXPECT_EQ(error.origin, notify::ErrorOrigin::Redis);
  }
}
} // namespace
