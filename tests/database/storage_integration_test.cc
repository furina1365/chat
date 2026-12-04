#include "ServerConfig.hpp"
#include "db/MySql.hpp"
#include "db/Redis.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <utility>

namespace
{
using namespace std::chrono_literals;
using db::ErrorCode;
using db::RedisReply;

template <typename T>
T Value(db::Result<T> result)
{
  if (const auto *error = std::get_if<db::Error>(&result))
    throw std::runtime_error(error->message + " (" + db::FormatDbCode(*error) + ')');
  return std::get<T>(std::move(result));
}

template <typename T>
void ExpectError(const db::Result<T> &result, ErrorCode code)
{
  const auto *error = std::get_if<db::Error>(&result);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->code, code) << db::FormatDbCode(*error) << ' ' << error->message;
}

class StorageIntegration : public testing::Test
{
protected:
  void SetUp() override
  {
    const char *path = std::getenv("CHAT_TEST_CONFIG");
    ASSERT_TRUE(path && *path) << "Run the database CTest entry to prepare isolated storage.";
    config_ = LoadServerConfig(path);
    ASSERT_EQ(config_.mysql.database.find("chatregression_"), 0u);
    ASSERT_EQ(config_.auth.key_namespace.find("chat-regression:"), 0u);
  }

  ServerConfig config_;
};

TEST_F(StorageIntegration, MySqlBindsValuesAndReportsSqlErrorsWithoutChangingData)
{
  db::MySql mysql(config_.mysql);
  auto connection = Value(mysql.Acquire());
  const auto statement = "SELECT '?' AS literal, ? AS text_value, ? AS negative_value,"
                         " ? AS positive_value, ? AS decimal_value, ? AS null_value";
  const std::string text = u8"value with 'quotes', \\ and 中文";
  const auto rows = Value(connection.Query(statement, {text, std::int64_t(-7), std::uint64_t(4294967296), 1.25, nullptr}));
  EXPECT_EQ(rows.columns, (std::vector<std::string>{"literal", "text_value", "negative_value", "positive_value",
                                                   "decimal_value", "null_value"}));
  ASSERT_EQ(rows.values.size(), 1u);
  EXPECT_EQ(rows.values.front(), (std::vector<std::optional<std::string>>{"?", text, "-7", "4294967296", "1.25", std::nullopt}));
  ExpectError(connection.Query("SELECT ?"), ErrorCode::InvalidArgument);
  ExpectError(connection.Query("SELECT '?'", {text}), ErrorCode::InvalidArgument);
  ExpectError(connection.Query("SELECT * FROM unknown_fixture_table"), ErrorCode::Query);

  Value(connection.Execute("CREATE TEMPORARY TABLE db_fixture (id INT PRIMARY KEY, name VARCHAR(40))"));
  const auto insert = "INSERT INTO db_fixture(id,name) VALUES(?,?)";
  EXPECT_EQ(Value(connection.Execute(insert, {std::int64_t(9), text})).affected_rows, 1u);
  ExpectError(connection.Execute(insert, {std::int64_t(9), "other"}), ErrorCode::Conflict);
  const auto stored = Value(connection.Query("SELECT name FROM db_fixture WHERE id=?", {std::int64_t(9)}));
  ASSERT_EQ(stored.values.size(), 1u);
  EXPECT_EQ(stored.values[0][0], text);
}

TEST_F(StorageIntegration, MySqlPooledConnectionRollsBackUncommittedTransactionsOnRelease)
{
  config_.mysql.pool_size = 1;
  config_.mysql.acquire_timeout = 20ms;
  db::MySql mysql(config_.mysql);
  {
    auto connection = Value(mysql.Acquire());
    ExpectError(mysql.Acquire(), ErrorCode::PoolExhausted);
    Value(connection.Execute("CREATE TEMPORARY TABLE db_fixture (id INT PRIMARY KEY) ENGINE=InnoDB"));
    ExpectError(connection.Commit(), ErrorCode::InvalidArgument);
    Value(connection.Rollback());
    Value(connection.Begin());
    ExpectError(connection.Begin(), ErrorCode::InvalidArgument);
    Value(connection.Execute("INSERT INTO db_fixture(id) VALUES(1)"));
    Value(connection.Commit());

    Value(connection.Begin());
    Value(connection.Execute("INSERT INTO db_fixture(id) VALUES(2)"));
    Value(connection.Rollback());

    Value(connection.Begin());
    Value(connection.Execute("INSERT INTO db_fixture(id) VALUES(3)"));
  }
  auto connection = Value(mysql.Acquire());
  const auto rows = Value(connection.Query("SELECT id FROM db_fixture ORDER BY id"));
  EXPECT_EQ(rows.values, (std::vector<std::vector<std::optional<std::string>>>{{"1"}}));
}

TEST_F(StorageIntegration, MySqlReportsOversizedResultAsQueryError)
{
  db::MySql mysql(config_.mysql);
  auto connection = Value(mysql.Acquire());
  const auto rows = "WITH digits(n) AS (SELECT 0 UNION SELECT 1 UNION SELECT 2 UNION SELECT 3 UNION SELECT 4 "
                    "UNION SELECT 5 UNION SELECT 6 UNION SELECT 7 UNION SELECT 8 UNION SELECT 9) "
                    "SELECT a.n FROM digits a CROSS JOIN digits b CROSS JOIN digits c CROSS JOIN digits d LIMIT 2001";
  ExpectError(connection.Query(rows), ErrorCode::Query);
  ExpectError(connection.Query("SELECT REPEAT('a', 6000000), REPEAT('b', 6000000), REPEAT('c', 6000000)"), ErrorCode::Query);
  EXPECT_EQ(Value(connection.Query("SELECT 1")).values[0][0], "1");
}

TEST_F(StorageIntegration, RedisPreservesBinaryArgumentsAndConvertsReplyTypes)
{
  db::Redis redis(config_.redis);
  auto connection = Value(redis.Acquire());
  const auto key = config_.auth.key_namespace + ":redis-value-test";
  const auto list = config_.auth.key_namespace + ":redis-list-test";
  const std::string bytes("one\0two", 7);
  const auto stored = Value(connection.Command({"SET", key, bytes}));
  EXPECT_EQ(stored.type, RedisReply::Type::String);
  EXPECT_EQ(stored.text, "OK");
  const auto array = Value(connection.Command({"MGET", key, key + ":missing"}));
  ASSERT_EQ(array.type, RedisReply::Type::Array);
  ASSERT_EQ(array.elements.size(), 2u);
  EXPECT_EQ(array.elements.front().type, RedisReply::Type::String);
  EXPECT_EQ(array.elements.front().text, bytes);
  EXPECT_EQ(array.elements.back().type, RedisReply::Type::Nil);
  const auto count = Value(connection.Command({"RPUSH", list, "a", "b"}));
  EXPECT_EQ(count.type, RedisReply::Type::Integer);
  EXPECT_EQ(count.integer, 2);
  ExpectError(connection.Command({"GET", list}), ErrorCode::Query);
  ExpectError(connection.Command({}), ErrorCode::InvalidArgument);
  ExpectError(connection.Command(std::vector<std::string>(1025, "x")), ErrorCode::InvalidArgument);
  EXPECT_EQ(Value(connection.Command({"UNLINK", key, list})).integer, 2);
}

TEST_F(StorageIntegration, RedisReturnsPoolExhaustionThenReusesReleasedConnection)
{
  config_.redis.pool_size = 1;
  config_.redis.acquire_timeout = 20ms;
  db::Redis redis(config_.redis);
  {
    auto connection = Value(redis.Acquire());
    EXPECT_EQ(Value(connection.Command({"PING"})).text, "PONG");
    ExpectError(redis.Acquire(), ErrorCode::PoolExhausted);
  }
  auto available = Value(redis.Acquire());
  EXPECT_EQ(Value(available.Command({"PING"})).text, "PONG");
}
} // namespace
