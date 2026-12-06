#include "ServerConfig.hpp"
#include "db/MySql.hpp"
#include "db/Redis.hpp"
#include "net/src/common/Socket.hpp"
#include "support/allocation_fault.hpp"

#include <gtest/gtest.h>
#include <mysql.h>

#include <chrono>
#include <cstdlib>
#include <future>
#include <poll.h>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <utility>

namespace
{
thread_local bool fail_next_mysql_thread_init = false;
}

extern "C" decltype(mysql_thread_init()) __real_mysql_thread_init();

extern "C" decltype(mysql_thread_init()) __wrap_mysql_thread_init()
{
  if (std::exchange(fail_next_mysql_thread_init, false))
    return true;
  return __real_mysql_thread_init();
}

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

template <typename Action>
auto WithFailedMySqlThreadInit(Action action)
{
  // The client caches successful initialization for the lifetime of a thread.
  return std::async(std::launch::async, [action = std::move(action)] {
    fail_next_mysql_thread_init = true;
    auto result = action();
    EXPECT_FALSE(fail_next_mysql_thread_init);
    return result;
  }).get();
}

std::uint64_t ConnectionId(db::MySql::Connection &connection)
{
  const auto rows = Value(connection.Query("SELECT CONNECTION_ID()"));
  return std::stoull(rows.values.at(0).at(0).value());
}

void DisconnectSession(db::MySql::Connection &controller, std::uint64_t target)
{
  Value(controller.Execute("KILL CONNECTION " + std::to_string(target)));
  const auto deadline = std::chrono::steady_clock::now() + 2s;
  do
  {
    const auto remaining = Value(controller.Query(
        "SELECT COUNT(*) FROM information_schema.PROCESSLIST WHERE ID=? AND DB=DATABASE()", {target}));
    if (remaining.values.at(0).at(0) == "0") return;
    std::this_thread::sleep_for(10ms);
  } while (std::chrono::steady_clock::now() < deadline);
  throw std::runtime_error("isolated MySQL session remained after disconnect");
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
  EXPECT_TRUE(Value(connection.Query("SET @chat_fixture_no_result = 1")).values.empty());
  EXPECT_EQ(Value(connection.Query("SELECT @chat_fixture_no_result")).values.at(0).at(0), "1");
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

TEST_F(StorageIntegration, MySqlReusesTheConnectionAfterClientSideBindingErrors)
{
  config_.mysql.pool_size = 1;
  db::MySql mysql(config_.mysql);
  std::uint64_t session;
  {
    auto connection = Value(mysql.Acquire());
    session = ConnectionId(connection);
    Value(connection.Execute("CREATE TEMPORARY TABLE fixture_binding (id INT PRIMARY KEY, name VARCHAR(40)) ENGINE=InnoDB"));
    Value(connection.Begin());
    Value(connection.Execute("INSERT INTO fixture_binding VALUES (?, ?)", {std::int64_t(1), "before"}));

    const auto query = connection.Query("SELECT ? + :unbound", {std::int64_t(1)});
    ExpectError(query, ErrorCode::Query);
    const auto *query_error = std::get_if<db::Error>(&query);
    ASSERT_NE(query_error, nullptr);
    EXPECT_EQ(query_error->native_code, 0u);
    EXPECT_EQ(query_error->message, "读取 MySQL 结果失败");

    const auto write = connection.Execute("INSERT INTO fixture_binding VALUES (?, :unbound)", {std::int64_t(2)});
    ExpectError(write, ErrorCode::Query);
    const auto *write_error = std::get_if<db::Error>(&write);
    ASSERT_NE(write_error, nullptr);
    EXPECT_EQ(write_error->native_code, 0u);
    EXPECT_EQ(write_error->message, "执行 MySQL 语句失败");

    Value(connection.Execute("INSERT INTO fixture_binding VALUES (?, ?)", {std::int64_t(3), "after"}));
    Value(connection.Commit());
  }
  auto reused = Value(mysql.Acquire());
  EXPECT_EQ(ConnectionId(reused), session);
  const auto rows = Value(reused.Query("SELECT id, name FROM fixture_binding ORDER BY id"));
  EXPECT_EQ(rows.values, (std::vector<std::vector<std::optional<std::string>>>{{"1", "before"}, {"3", "after"}}));
}

TEST_F(StorageIntegration, MySqlCanRetryAWriteAfterTheConflictingTransactionReleasesItsLock)
{
  config_.mysql.pool_size = 2;
  db::MySql mysql(config_.mysql);
  auto holder = Value(mysql.Acquire());
  auto writer = Value(mysql.Acquire());
  const auto session = ConnectionId(writer);
  ASSERT_NE(session, ConnectionId(holder));
  Value(holder.Execute("CREATE TABLE fixture_lock_wait (id INT PRIMARY KEY, amount INT NOT NULL) ENGINE=InnoDB"));
  Value(holder.Execute("INSERT INTO fixture_lock_wait VALUES (1, 0)"));

  Value(holder.Begin());
  Value(holder.Execute("UPDATE fixture_lock_wait SET amount=1 WHERE id=1"));
  Value(writer.Execute("SET SESSION innodb_lock_wait_timeout = 1"));
  const auto result = writer.Execute("UPDATE fixture_lock_wait SET amount=2 WHERE id=1");
  ExpectError(result, ErrorCode::Timeout);
  const auto *error = std::get_if<db::Error>(&result);
  ASSERT_NE(error, nullptr);
  EXPECT_EQ(error->native_code, 1205u);
  EXPECT_EQ(error->origin, notify::ErrorOrigin::MySql);
  EXPECT_FALSE(error->sql_state.empty());
  Value(holder.Rollback());
  EXPECT_EQ(ConnectionId(writer), session);
  EXPECT_EQ(Value(writer.Execute("UPDATE fixture_lock_wait SET amount=2 WHERE id=1")).affected_rows, 1u);
  EXPECT_EQ(Value(holder.Query("SELECT amount FROM fixture_lock_wait WHERE id=1")).values.at(0).at(0), "2");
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

TEST_F(StorageIntegration, MySqlReportsAnUnknownCommitAndReplacesTheLostConnection)
{
  config_.mysql.pool_size = 1;
  db::MySql mysql(config_.mysql), control(config_.mysql);
  auto controller = Value(control.Acquire());
  Value(controller.Execute("CREATE TABLE fixture_commit(id INT PRIMARY KEY) ENGINE=InnoDB"));

  std::uint64_t old_id = 0;
  {
    auto connection = Value(mysql.Acquire());
    old_id = ConnectionId(connection);
    ASSERT_NE(old_id, ConnectionId(controller));
    Value(connection.Begin());
    Value(connection.Execute("INSERT INTO fixture_commit(id) VALUES (1)"));
    DisconnectSession(controller, old_id);

    const auto result = connection.Commit();
    ExpectError(result, ErrorCode::OutcomeUnknown);
    const auto *error = std::get_if<db::Error>(&result);
    ASSERT_NE(error, nullptr);
    EXPECT_GT(error->native_code, 0u);
    EXPECT_EQ(error->origin, notify::ErrorOrigin::MySql);
    EXPECT_FALSE(error->location.Empty());
    ExpectError(connection.Rollback(), ErrorCode::Unavailable);
  }
  auto replacement = Value(mysql.Acquire());
  EXPECT_NE(ConnectionId(replacement), old_id);
  EXPECT_TRUE(Value(replacement.Query("SELECT id FROM fixture_commit")).values.empty());
  Value(replacement.Begin());
  Value(replacement.Execute("INSERT INTO fixture_commit(id) VALUES (2)"));
  Value(replacement.Commit());
  EXPECT_EQ(Value(controller.Query("SELECT id FROM fixture_commit")).values,
            (std::vector<std::vector<std::optional<std::string>>>{{"2"}}));
}

TEST_F(StorageIntegration, MySqlReportsThreadInitializationFailuresBeforeAcquireAndBegin)
{
  config_.mysql.pool_size = 1;
  db::MySql mysql(config_.mysql);
  const auto borrowed = WithFailedMySqlThreadInit([&] { return mysql.Acquire(); });
  ASSERT_NO_FATAL_FAILURE(ExpectError(borrowed, ErrorCode::Unavailable));
  EXPECT_EQ(std::get<db::Error>(borrowed).native_code, 0u);

  auto connection = Value(mysql.Acquire());
  const auto id = ConnectionId(connection);
  const auto started = WithFailedMySqlThreadInit([&] { return connection.Begin(); });
  ASSERT_NO_FATAL_FAILURE(ExpectError(started, ErrorCode::Query));
  EXPECT_EQ(std::get<db::Error>(started).message, "MySQL 开始事务失败");
  ExpectError(connection.Commit(), ErrorCode::InvalidArgument);

  Value(connection.Begin());
  Value(connection.Commit());
  EXPECT_EQ(ConnectionId(connection), id);
}

TEST_F(StorageIntegration, MySqlDiscardsTheLeaseWhenCommitCannotInitializeTheClientThread)
{
  config_.mysql.pool_size = 1;
  db::MySql mysql(config_.mysql);
  std::uint64_t previous_id = 0;
  {
    auto connection = Value(mysql.Acquire());
    previous_id = ConnectionId(connection);
    Value(connection.Execute("CREATE TABLE fixture_commit_thread(id INT PRIMARY KEY) ENGINE=InnoDB"));
    Value(connection.Begin());
    Value(connection.Execute("INSERT INTO fixture_commit_thread VALUES (1)"));

    const auto result = WithFailedMySqlThreadInit([&] { return connection.Commit(); });
    ASSERT_NO_FATAL_FAILURE(ExpectError(result, ErrorCode::OutcomeUnknown));
    const auto &error = std::get<db::Error>(result);
    EXPECT_EQ(error.native_code, 0u);
    EXPECT_EQ(error.origin, notify::ErrorOrigin::MySql);
    EXPECT_FALSE(error.location.Empty());
    ExpectError(connection.Rollback(), ErrorCode::Unavailable);
  }

  auto replacement = Value(mysql.Acquire());
  EXPECT_NE(ConnectionId(replacement), previous_id);
  EXPECT_TRUE(Value(replacement.Query("SELECT id FROM fixture_commit_thread")).values.empty());
  Value(replacement.Begin());
  Value(replacement.Execute("INSERT INTO fixture_commit_thread VALUES (2)"));
  Value(replacement.Commit());
  EXPECT_EQ(Value(replacement.Query("SELECT id FROM fixture_commit_thread")).values,
            (std::vector<std::vector<std::optional<std::string>>>{{"2"}}));
}

TEST_F(StorageIntegration, MySqlDiscardsTheConnectionWhenRollbackFails)
{
  config_.mysql.pool_size = 1;
  db::MySql mysql(config_.mysql), control(config_.mysql);
  auto controller = Value(control.Acquire());
  std::uint64_t old_id = 0;
  {
    auto connection = Value(mysql.Acquire());
    old_id = ConnectionId(connection);
    ASSERT_NE(old_id, ConnectionId(controller));
    Value(connection.Begin());
    DisconnectSession(controller, old_id);
    ExpectError(connection.Rollback(), ErrorCode::Unavailable);
    ExpectError(connection.Query("SELECT 1"), ErrorCode::Unavailable);
    ExpectError(connection.Execute("SET @chat_fixture_disconnected = 1"), ErrorCode::Unavailable);
    ExpectError(connection.Begin(), ErrorCode::Unavailable);
    ExpectError(connection.Commit(), ErrorCode::OutcomeUnknown);
  }
  auto replacement = Value(mysql.Acquire());
  EXPECT_NE(ConnectionId(replacement), old_id);
  EXPECT_EQ(Value(replacement.Query("SELECT 1")).values.at(0).at(0), "1");
}

TEST_F(StorageIntegration, MySqlReportsDisconnectBeforeBeginAndReplacesTheConnection)
{
  config_.mysql.pool_size = 1;
  db::MySql mysql(config_.mysql), control(config_.mysql);
  auto controller = Value(control.Acquire());
  std::uint64_t disconnected = 0;
  {
    auto connection = Value(mysql.Acquire());
    disconnected = ConnectionId(connection);
    DisconnectSession(controller, disconnected);
    const auto failure = connection.Begin();
    ExpectError(failure, ErrorCode::Unavailable);
    const auto *error = std::get_if<db::Error>(&failure);
    ASSERT_NE(error, nullptr);
    EXPECT_GT(error->native_code, 0u);
    EXPECT_EQ(error->origin, notify::ErrorOrigin::MySql);
    ExpectError(connection.Commit(), ErrorCode::InvalidArgument);
  }
  auto replacement = Value(mysql.Acquire());
  EXPECT_NE(ConnectionId(replacement), disconnected);
  Value(replacement.Begin());
  Value(replacement.Commit());
}

TEST_F(StorageIntegration, MySqlReplacesADisconnectedLeaseReturnedWithAnOpenTransaction)
{
  config_.mysql.pool_size = 1;
  db::MySql mysql(config_.mysql), control(config_.mysql);
  auto controller = Value(control.Acquire());
  Value(controller.Execute("CREATE TABLE fixture_implicit_rollback(id INT PRIMARY KEY) ENGINE=InnoDB"));
  std::uint64_t disconnected = 0;
  {
    auto connection = Value(mysql.Acquire());
    disconnected = ConnectionId(connection);
    Value(connection.Begin());
    Value(connection.Execute("INSERT INTO fixture_implicit_rollback(id) VALUES (1)"));
    DisconnectSession(controller, disconnected);
  }

  auto replacement = Value(mysql.Acquire());
  EXPECT_NE(ConnectionId(replacement), disconnected);
  EXPECT_TRUE(Value(replacement.Query("SELECT id FROM fixture_implicit_rollback")).values.empty());
}

TEST_F(StorageIntegration, MySqlMovingALeaseRollsBackTheOverwrittenTransaction)
{
  config_.mysql.pool_size = 2;
  db::MySql mysql(config_.mysql);
  auto target = Value(mysql.Acquire());
  auto source = Value(mysql.Acquire());
  const auto replaced = ConnectionId(target);
  const auto kept = ConnectionId(source);
  ASSERT_NE(replaced, kept);
  Value(target.Execute("CREATE TABLE fixture_move_lease(id INT PRIMARY KEY) ENGINE=InnoDB"));
  Value(target.Begin());
  Value(target.Execute("INSERT INTO fixture_move_lease(id) VALUES (1)"));
  Value(source.Begin());
  Value(source.Execute("INSERT INTO fixture_move_lease(id) VALUES (2)"));

  target = std::move(source);
  EXPECT_EQ(ConnectionId(target), kept);
  Value(target.Commit());
  auto returned = Value(mysql.Acquire());
  EXPECT_EQ(ConnectionId(returned), replaced);
  EXPECT_EQ(Value(returned.Query("SELECT id FROM fixture_move_lease ORDER BY id")).values,
            (std::vector<std::vector<std::optional<std::string>>>{{"2"}}));
}

TEST_F(StorageIntegration, MySqlRejectsParameterBindingWhileBackslashEscapesAreDisabled)
{
  db::MySql mysql(config_.mysql);
  auto connection = Value(mysql.Acquire());
  Value(connection.Execute("SET @fixture_saved_sql_mode=@@SESSION.sql_mode"));
  Value(connection.Execute("SET SESSION sql_mode='NO_BACKSLASH_ESCAPES'"));
  EXPECT_EQ(Value(connection.Query("SELECT 1")).values.at(0).at(0), "1");
  const std::string value = "fixture\\value";
  ExpectError(connection.Query("SELECT ?", {value}), ErrorCode::InvalidArgument);
  ExpectError(connection.Execute("DO ?", {value}), ErrorCode::InvalidArgument);

  Value(connection.Execute("SET SESSION sql_mode=@fixture_saved_sql_mode"));
  EXPECT_EQ(Value(connection.Query("SELECT ?", {value})).values.at(0).at(0), value);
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

TEST_F(StorageIntegration, RedisReportsAnAllocationFailureAndKeepsThePoolUsable)
{
  db::Redis redis(config_.redis);
  const auto [failure, triggered] = [&] {
    chat::test::AllocationFault fault;
    auto result = redis.Acquire();
    return std::make_pair(std::move(result), fault.Triggered());
  }();
  EXPECT_TRUE(triggered);
  ExpectError(failure, ErrorCode::Unavailable);

  auto connection = Value(redis.Acquire());
  EXPECT_EQ(Value(connection.Command({"PING"})).text, "PONG");
}

TEST_F(StorageIntegration, RedisMapsAnUnsupportedResp3ReplyAndKeepsTheConnectionUsable)
{
  db::Redis redis(config_.redis);
  auto connection = Value(redis.Acquire());
  ExpectError(connection.Command({"HELLO", "3"}), ErrorCode::Internal);
  EXPECT_EQ(Value(connection.Command({"PING"})).text, "PONG");
  EXPECT_EQ(Value(connection.Command({"HELLO", "2"})).type, RedisReply::Type::Array);
}

TEST_F(StorageIntegration, RedisMoveAssignmentReturnsTheOverwrittenLeaseToItsOwnPool)
{
  config_.redis.pool_size = 1;
  config_.redis.acquire_timeout = 20ms;
  db::Redis first(config_.redis), second(config_.redis);
  {
    auto target = Value(first.Acquire());
    auto source = Value(second.Acquire());
    target = std::move(source);
    ExpectError(second.Acquire(), ErrorCode::PoolExhausted);
    EXPECT_EQ(Value(target.Command({"PING"})).text, "PONG");
    auto returned = Value(first.Acquire());
    EXPECT_EQ(Value(returned.Command({"PING"})).text, "PONG");
  }
  auto returned = Value(second.Acquire());
  EXPECT_EQ(Value(returned.Command({"PING"})).text, "PONG");
}

TEST_F(StorageIntegration, RedisStartupReportsATimedOutPing)
{
  const auto listener = Socket::CreateListen(InetAddress(0, "127.0.0.1"));
  ASSERT_GE(listener.fd(), 0);
  sockaddr_in bound{};
  socklen_t length = sizeof(bound);
  ASSERT_EQ(getsockname(listener.fd(), reinterpret_cast<sockaddr *>(&bound), &length), 0);
  db::RedisConfig silent_endpoint;
  silent_endpoint.port = ntohs(bound.sin_port);
  silent_endpoint.io_timeout = 150ms;

  try
  {
    db::Redis redis(silent_endpoint);
    ADD_FAILURE() << "An endpoint without a PING reply must fail startup";
  }
  catch (const db::Error &error)
  {
    EXPECT_EQ(error.code, ErrorCode::Timeout);
    EXPECT_EQ(error.origin, notify::ErrorOrigin::Redis);
    EXPECT_FALSE(error.location.Empty());
  }
}

TEST_F(StorageIntegration, RedisRecoversAfterARefusedPoolReconnect)
{
  auto listener = Socket::CreateListen(InetAddress(0, "127.0.0.1"));
  ASSERT_GE(listener.fd(), 0);
  sockaddr_in bound{};
  socklen_t length = sizeof(bound);
  ASSERT_EQ(getsockname(listener.fd(), reinterpret_cast<sockaddr *>(&bound), &length), 0);
  db::RedisConfig endpoint;
  endpoint.port = ntohs(bound.sin_port);
  endpoint.pool_size = 1;
  endpoint.io_timeout = 1000ms;

  const auto receive_ping = [&] {
    pollfd ready{listener.fd(), POLLIN, 0};
    if (poll(&ready, 1, 2000) != 1)
      throw std::runtime_error("Redis fixture did not receive a connection");
    InetAddress address;
    auto peer = listener.Accept(address);
    const timeval timeout{2, 0};
    if (peer.fd() < 0 || setsockopt(peer.fd(), SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0)
      throw std::runtime_error("Redis fixture could not prepare its accepted socket");
    constexpr std::string_view command = "*1\r\n$4\r\nPING\r\n";
    char wire[command.size()];
    if (recv(peer.fd(), wire, sizeof(wire), MSG_WAITALL) != static_cast<ssize_t>(sizeof(wire)) ||
        std::string_view(wire, sizeof(wire)) != command ||
        send(peer.fd(), "+PONG\r\n", 7, MSG_NOSIGNAL) != 7)
      throw std::runtime_error("Redis fixture could not complete the PING exchange");
    return peer;
  };

  auto connecting = std::async(std::launch::async, [&] { return std::make_unique<db::Redis>(endpoint); });
  auto original_peer = receive_ping();
  auto redis = connecting.get();
  Socket reserved(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  ASSERT_GE(reserved.fd(), 0);
  const int reuse = 1;
  ASSERT_EQ(setsockopt(reserved.fd(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)), 0);
  ASSERT_EQ(setsockopt(reserved.fd(), SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse)), 0);
  const InetAddress address(bound);
  ASSERT_EQ(bind(reserved.fd(), address.GetSockAddrPtr(), address.GetSockLen()), 0);
  {
    auto leased = Value(redis->Acquire());
    original_peer.Close();
    listener.Close();
    ExpectError(leased.Command({"PING"}), ErrorCode::OutcomeUnknown);
    ExpectError(leased.Command({"PING"}), ErrorCode::Unavailable);
  }
  ExpectError(redis->Acquire(), ErrorCode::Unavailable);

  ASSERT_EQ(listen(reserved.fd(), 1), 0);
  listener = std::move(reserved);
  auto retry = std::async(std::launch::async, [&] {
    auto recovered = Value(redis->Acquire());
    return Value(recovered.Command({"PING"}));
  });
  const auto recovered_peer = receive_ping();
  EXPECT_EQ(retry.get().text, "PONG");
}
} // namespace
