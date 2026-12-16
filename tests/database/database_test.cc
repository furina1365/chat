#include "db/MySql.hpp"
#include "db/Redis.hpp"
#include "db/Types.hpp"
#include "db/src/MySqlSupport.hpp"
#include "db/src/Pool.hpp"
#include "db/src/RedisSupport.hpp"
#include "db/Support.hpp"

#include <gtest/gtest.h>
#include <hiredis/hiredis.h>

#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

namespace
{
thread_local bool fail_mysql_library_init = false;
}

extern "C" int __real_mysql_server_init(int argc, char **argv, char **groups);

extern "C" int __wrap_mysql_server_init(int argc, char **argv, char **groups)
{
  if (std::exchange(fail_mysql_library_init, false))
    return 1;
  return __real_mysql_server_init(argc, argv, groups);
}

namespace
{
using namespace std::chrono_literals;
using db::ErrorCode;

TEST(DatabaseError, FormatIncludesNativeCodeWhenAvailable)
{
  const std::pair<ErrorCode, const char *> cases[] = {
      {ErrorCode::InvalidArgument, "invalid_argument"}, {ErrorCode::Unavailable, "unavailable"},
      {ErrorCode::PoolExhausted, "pool_exhausted"}, {ErrorCode::Timeout, "timeout"},
      {ErrorCode::Conflict, "conflict"}, {ErrorCode::Query, "query"},
      {ErrorCode::OutcomeUnknown, "outcome_unknown"}, {ErrorCode::Internal, "internal"},
  };
  for (const auto &[code, expected] : cases)
    EXPECT_EQ(db::FormatDbCode(db::Error{code, "Diagnostic text"}), expected);
  EXPECT_EQ(db::FormatDbCode(db::Error{ErrorCode::Conflict, "Duplicate", 1062}), "conflict(1062)");
}

TEST(DatabaseResult, CanReadNullableRowsAndPropagateTypedErrors)
{
  const std::vector<std::optional<std::string>> row{std::nullopt, "42", "text"};
  EXPECT_EQ(db::Text(row, 0), "");
  EXPECT_EQ(db::Text(row, 2), "text");
  EXPECT_EQ(db::Number(row, 1), 42u);
  EXPECT_THROW(db::Text(row, 3), std::out_of_range);
  EXPECT_THROW(db::Number(row, 2), std::invalid_argument);
  EXPECT_EQ(db::Take(db::Result<int>{8}), 8);
  EXPECT_THROW(db::Take(db::Result<int>{db::Error{ErrorCode::Unavailable, "Test error"}}), db::Error);
}

TEST(MySqlArguments, EscapesQuotesAndBackslashesInConnectionOptions)
{
  using db::detail::QuoteOption;
  EXPECT_EQ(QuoteOption(""), "''");
  EXPECT_EQ(QuoteOption("fixture database"), "'fixture database'");
  EXPECT_EQ(QuoteOption(R"(it's\fixture)"), R"('it\'s\\fixture')");
  EXPECT_THROW(QuoteOption(std::string("one\0two", 7)), std::invalid_argument);
}

TEST(MySqlArguments, CountsOnlyQuestionMarksOutsideQuotedSql)
{
  using db::detail::Placeholders;
  EXPECT_EQ(Placeholders("SELECT 1", 0), "SELECT 1");
  const auto query = R"sql(SELECT ?, '?', "?", `?`, 'a''?b', 'a\'?b', ?)sql";
  EXPECT_EQ(Placeholders(query, 2), R"sql(SELECT :p0, '?', "?", `?`, 'a''?b', 'a\'?b', :p1)sql");
  EXPECT_THROW(Placeholders(query, 1), db::Error);
  EXPECT_THROW(Placeholders(query, 3), db::Error);

  // Preserve malformed quoted text for MySQL to reject without reading beyond the string.
  EXPECT_EQ(Placeholders(R"(SELECT '\)", 0), R"(SELECT '\)");
}

TEST(MySqlArguments, ReportsAnInvalidClientTimeoutAsUnavailable)
{
  db::MySqlConfig config;
  config.connect_timeout = -1s;
  try
  {
    const db::MySql mysql(config);
    ADD_FAILURE() << "SOCI accepted a negative connection timeout";
  }
  catch (const db::Error &error)
  {
    EXPECT_EQ(error.code, ErrorCode::Unavailable);
    EXPECT_EQ(error.origin, notify::ErrorOrigin::MySql);
    EXPECT_EQ(error.native_code, 0u);
    EXPECT_EQ(error.message, "MySQL 连接不可用");
  }
}

TEST(MySqlArgumentsDeathTest, ReportsLibraryInitializationFailureAndAllowsARetry)
{
  EXPECT_EXIT({
    db::MySqlConfig config;
    config.connect_timeout = -1s;
    fail_mysql_library_init = true;
    try
    {
      const db::MySql mysql(config);
      std::exit(1);
    }
    catch (const std::runtime_error &error)
    {
      if (fail_mysql_library_init || std::string_view(error.what()) != "Failed to initialize the MySQL client")
        std::exit(2);
    }
    try
    {
      const db::MySql mysql(config);
    }
    catch (const db::Error &error)
    {
      // Initialization succeeded this time and SOCI reached connection option validation.
      std::exit(error.code == ErrorCode::Unavailable && error.native_code == 0 ? 0 : 3);
    }
    std::exit(4);
  }, ::testing::ExitedWithCode(0), "");
}

TEST(MySqlErrors, DistinguishesTransportFailuresFromFailedStatements)
{
  using db::detail::ClassifyMySqlError;
  using db::detail::MySqlConnectionLost;
  for (unsigned int code : {1053, 1927, 2006, 2013, 2055})
  {
    EXPECT_TRUE(MySqlConnectionLost(code));
    EXPECT_EQ(ClassifyMySqlError(code, false), ErrorCode::Unavailable);
    EXPECT_EQ(ClassifyMySqlError(code, true), ErrorCode::OutcomeUnknown);
  }
  EXPECT_TRUE(MySqlConnectionLost(4031));
  EXPECT_EQ(ClassifyMySqlError(4031, false), ErrorCode::Unavailable);
  EXPECT_EQ(ClassifyMySqlError(4031, true), ErrorCode::Unavailable);
  EXPECT_FALSE(MySqlConnectionLost(1064));
  EXPECT_EQ(ClassifyMySqlError(1062, true), ErrorCode::Conflict);
  EXPECT_EQ(ClassifyMySqlError(1205, true), ErrorCode::Timeout);
  EXPECT_EQ(ClassifyMySqlError(3024, false), ErrorCode::Timeout);
  EXPECT_EQ(ClassifyMySqlError(1064, false), ErrorCode::Query);
}

TEST(RedisResults, DecodesNestedRepliesAndPreservesBinaryValues)
{
  const auto convert = db::detail::ConvertRedisReply;
  using Type = db::RedisReply::Type;
  char bytes[] = "a\0b";
  redisReply text{};
  text.type = REDIS_REPLY_STRING;
  text.str = bytes;
  text.len = 3;
  char okay[] = "OK";
  redisReply status{};
  status.type = REDIS_REPLY_STATUS;
  status.len = 2;
  status.str = okay;
  redisReply integer{};
  integer.type = REDIS_REPLY_INTEGER;
  integer.integer = -10;
  redisReply nil{};
  nil.type = REDIS_REPLY_NIL;
  redisReply *members[] = {&integer, &nil};
  redisReply nested{};
  nested.type = REDIS_REPLY_ARRAY;
  nested.elements = 2;
  nested.element = members;
  redisReply *root_fields[] = {&text, &status, &nested};
  redisReply root{};
  root.type = REDIS_REPLY_ARRAY;
  root.elements = 3;
  root.element = root_fields;

  auto decoded = convert(root);
  ASSERT_EQ(decoded.type, Type::Array);
  ASSERT_EQ(decoded.elements.size(), 3U);
  EXPECT_EQ(decoded.elements[0].type, Type::String);
  EXPECT_EQ(decoded.elements[0].text, std::string("a\0b", 3));
  EXPECT_EQ(decoded.elements[1].text, "OK");
  const auto &subtree = decoded.elements[2];
  ASSERT_EQ(subtree.type, Type::Array);
  ASSERT_EQ(subtree.elements.size(), 2U);
  EXPECT_EQ(subtree.elements[0].integer, -10);
  EXPECT_EQ(subtree.elements[1].type, Type::Nil);
  root.elements = 0;
  EXPECT_TRUE(convert(root).elements.empty());
  root.type = REDIS_REPLY_ERROR;
  EXPECT_THROW(convert(root), std::runtime_error);
}

TEST(RedisPool, RejectsInvalidCapacityAndTimeoutBeforeConnecting)
{
  db::RedisConfig config;
  config.pool_size = 0;
  EXPECT_THROW(db::Redis{config}, std::invalid_argument);
  config.pool_size = 1;
  config.acquire_timeout = 0ms;
  EXPECT_THROW(db::Redis{config}, std::invalid_argument);
}

TEST(ConnectionPool, RejectsEmptyCapacityAndNonpositiveWait)
{
  const auto create = [] { return new int(1); };
  const auto destroy = [](int *entry) { delete entry; };
  EXPECT_THROW(db::detail::Pool<int>(0, 1ms, create, destroy), std::invalid_argument);
  EXPECT_THROW(db::detail::Pool<int>(1, 0ms, create, destroy), std::invalid_argument);
  EXPECT_THROW(db::detail::Pool<int>(1, 1ms, create, destroy, -1ms), std::invalid_argument);
  EXPECT_THROW(db::detail::Pool<int>(1, 1ms, create, destroy, 0ms, -1ms), std::invalid_argument);
}

TEST(ConnectionPool, ReusesHealthyEntriesAndDiscardsBrokenEntries)
{
  int next = 0;
  std::vector<int> destroyed;
  {
    db::detail::Pool<int> pool(1, 2ms, [&] { return new int(++next); }, [&](int *entry) {
      destroyed.push_back(*entry);
      delete entry;
    });
    {
      auto lease = pool.Acquire();
      ASSERT_TRUE(lease);
      EXPECT_EQ(*lease->handle, 1);
      EXPECT_FALSE(pool.Acquire());
    }
    {
      auto lease = pool.Acquire();
      ASSERT_TRUE(lease);
      auto moved = std::move(*lease);
      EXPECT_EQ(*moved.handle, 1);
      moved.healthy = false;
    }
    EXPECT_EQ(destroyed, (std::vector<int>{1}));
    auto replacement = pool.Acquire();
    ASSERT_TRUE(replacement);
    EXPECT_EQ(*replacement->handle, 2);
  }
  EXPECT_EQ(destroyed, (std::vector<int>{1, 2}));
}

TEST(ConnectionPool, FailedConnectionCreationReleasesCapacity)
{
  int attempt = 0;
  db::detail::Pool<int> pool(2, 2ms, [&] {
    const int number = ++attempt;
    if (number == 2) throw std::runtime_error("Connection creation failed");
    return new int(number);
  }, [](int *entry) { delete entry; });
  auto first = pool.Acquire();
  ASSERT_TRUE(first);
  EXPECT_THROW(pool.Acquire(), std::runtime_error);
  auto next = pool.Acquire();
  ASSERT_TRUE(next);
  EXPECT_EQ(*first->handle, 1);
  EXPECT_EQ(*next->handle, 3);
}

TEST(ConnectionPool, RemovesExpiredEntriesBeforeValidatingBorrowedConnections)
{
  int next = 0;
  int validations = 0;
  std::vector<int> destroyed;
  db::detail::Pool<int> pool(1, 10ms, [&] { return new int(++next); }, [&](int *entry) {
    destroyed.push_back(*entry);
    delete entry;
  }, 1ms, 0ms, [&](int *) {
    ++validations;
    return true;
  });
  std::this_thread::sleep_for(5ms);
  auto replacement = pool.Acquire();
  ASSERT_TRUE(replacement);
  EXPECT_EQ(*replacement->handle, 2);
  EXPECT_EQ(destroyed, (std::vector<int>{1}));
  EXPECT_EQ(validations, 0);
}

TEST(ConnectionPool, RecreatesEntriesRejectedByValidationOrWhenValidationThrows)
{
  int next = 0;
  std::vector<int> validated;
  std::vector<int> destroyed;
  db::detail::Pool<int> pool(1, 10ms, [&] { return new int(++next); }, [&](int *entry) {
    destroyed.push_back(*entry);
    delete entry;
  }, 0ms, 0ms, [&](int *entry) {
    validated.push_back(*entry);
    if (*entry == 2) throw std::runtime_error("Connection validation failed");
    return *entry == 3;
  });
  {
    auto replacement = pool.Acquire();
    ASSERT_TRUE(replacement);
    EXPECT_EQ(*replacement->handle, 2);
  }
  {
    auto replacement = pool.Acquire();
    ASSERT_TRUE(replacement);
    EXPECT_EQ(*replacement->handle, 3);
  }
  auto reused = pool.Acquire();
  ASSERT_TRUE(reused);
  EXPECT_EQ(*reused->handle, 3);
  EXPECT_EQ(validated, (std::vector<int>{1, 2, 3}));
  EXPECT_EQ(destroyed, (std::vector<int>{1, 2}));
}
} // namespace
