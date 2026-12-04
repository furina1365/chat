#include "db/Types.hpp"
#include "db/src/MySqlSupport.hpp"
#include "db/src/Pool.hpp"
#include "db/src/Support.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <stdexcept>
#include <utility>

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
}

TEST(MySqlErrors, DistinguishesTransportFailuresFromFailedStatements)
{
  using db::detail::ClassifyMySqlError;
  for (unsigned int code : {2006, 2013, 2055})
  {
    EXPECT_EQ(ClassifyMySqlError(code, false), ErrorCode::Unavailable);
    EXPECT_EQ(ClassifyMySqlError(code, true), ErrorCode::OutcomeUnknown);
  }
  EXPECT_EQ(ClassifyMySqlError(1062, true), ErrorCode::Conflict);
  EXPECT_EQ(ClassifyMySqlError(1205, true), ErrorCode::Timeout);
  EXPECT_EQ(ClassifyMySqlError(3024, false), ErrorCode::Timeout);
  EXPECT_EQ(ClassifyMySqlError(1064, false), ErrorCode::Query);
}

TEST(ConnectionPool, RejectsEmptyCapacityAndNonpositiveWait)
{
  const auto create = [] { return new int(1); };
  const auto destroy = [](int *entry) { delete entry; };
  EXPECT_THROW(db::detail::Pool<int>(0, 1ms, create, destroy), std::invalid_argument);
  EXPECT_THROW(db::detail::Pool<int>(1, 0ms, create, destroy), std::invalid_argument);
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
} // namespace
