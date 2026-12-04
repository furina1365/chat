#include "ai/src/SseParser.hpp"

#include <gtest/gtest.h>

#include <stdexcept>
#include <vector>

namespace
{
using Parser = ai::SseParser;
using Status = Parser::Status;

TEST(SseParserTest, RejectsMissingCallbackOrBuffer)
{
  EXPECT_THROW(Parser({}, 1), std::invalid_argument);
  EXPECT_THROW(Parser([](const auto &) { return true; }, 0), std::invalid_argument);
}

TEST(SseParserTest, ReassemblesEventsAcrossEveryTwoChunkBoundary)
{
  const std::string wire = "\xef\xbb\xbf"
                           ": heartbeat\r\n"
                           "unknown: ignored\n"
                           "id: 13\r"
                           "retry: 9\r\n"
                           "event: thinking\r\n"
                           "data:  第一行\r\n"
                           "data:第二行\r"
                           "\r"
                           "data: done\n\n";

  for (std::size_t split = 0; split <= wire.size(); ++split)
  {
    SCOPED_TRACE(split);
    std::vector<ai::SseEvent> events;
    Parser parser([&](const ai::SseEvent &event) {
      events.push_back(event);
      return true;
    }, 256);
    const std::string_view bytes = wire;
    ASSERT_EQ(parser.Feed(bytes.substr(0, split)), Status::Ok);
    ASSERT_EQ(parser.Feed(bytes.substr(split)), Status::Ok);
    parser.Finish();

    ASSERT_EQ(events.size(), 2u);
    EXPECT_EQ(events[0].event, "thinking");
    EXPECT_EQ(events[0].data, " 第一行\n第二行");
    EXPECT_EQ(events[1].event, "message");
    EXPECT_EQ(events[1].data, "done");
  }
}

TEST(SseParserTest, EmitsEmptyDataAndDiscardsEventNamesWithoutData)
{
  std::vector<ai::SseEvent> events;
  Parser parser([&](const ai::SseEvent &event) {
    events.push_back(event);
    return true;
  }, 128);

  const std::string_view wire = "event: abandoned\n\n"
                                "event: overwritten\nevent:\ndata\n\n"
                                "event: ping\ndata:\n\n";
  for (const char &byte : wire)
    ASSERT_EQ(parser.Feed(std::string_view(&byte, 1)), Status::Ok);

  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0].event, "message");
  EXPECT_TRUE(events[0].data.empty());
  EXPECT_EQ(events[1].event, "ping");
  EXPECT_TRUE(events[1].data.empty());
}

TEST(SseParserTest, OnlyStripsByteOrderMarkAtStart)
{
  std::vector<std::string> data;
  Parser parser([&](const ai::SseEvent &event) {
    data.push_back(event.data);
    return true;
  }, 128);

  ASSERT_EQ(parser.Feed("\xef\xbb\xbf" "data: first\n\n"
                        "\xef\xbb\xbf" "data: ignored\n"
                        "data: \xef\xbb\xbf" "last\n\n"),
            Status::Ok);
  EXPECT_EQ(data, (std::vector<std::string>{"first", "\xef\xbb\xbf" "last"}));
}

TEST(SseParserTest, FinishingDiscardsAnIncompleteFieldOrEvent)
{
  for (const auto *incomplete : {"data: half", "data: no empty line\r\n"})
  {
    SCOPED_TRACE(incomplete);
    std::vector<std::string> data;
    Parser parser([&](const ai::SseEvent &event) {
      data.push_back(event.data);
      return true;
    }, 128);
    ASSERT_EQ(parser.Feed("data: complete\n\n"), Status::Ok);
    ASSERT_EQ(parser.Feed(incomplete), Status::Ok);
    parser.Finish();

    EXPECT_EQ(parser.Feed("\n"), Status::Stopped);
    EXPECT_EQ(data, (std::vector<std::string>{"complete"}));
  }
}

TEST(SseParserTest, EnforcesBufferBoundaryForLineAndPendingFields)
{
  std::vector<std::string> data;
  const Parser::EventSink sink = [&](const ai::SseEvent &event) {
    data.push_back(event.data);
    return true;
  };

  Parser fitting(sink, 8);
  EXPECT_EQ(fitting.Feed("data:123\n\n"), Status::Ok);
  EXPECT_EQ(fitting.Feed("data:abc\n\n"), Status::Ok);
  EXPECT_EQ(data, (std::vector<std::string>{"123", "abc"}));

  Parser oversized_line(sink, 8);
  EXPECT_EQ(oversized_line.Feed("data:123"), Status::Ok);
  EXPECT_EQ(oversized_line.Feed("4\n\n"), Status::LimitExceeded);
  EXPECT_EQ(oversized_line.Feed("data:1\n\n"), Status::LimitExceeded);

  Parser oversized_event(sink, 12);
  EXPECT_EQ(oversized_event.Feed("event:ping\ndata:ab\n"), Status::Ok);
  EXPECT_EQ(oversized_event.Feed("data:c\n\n"), Status::LimitExceeded);
  EXPECT_EQ(data.size(), 2u);
}

TEST(SseParserTest, StopsWhenConsumerReturnsFalse)
{
  std::vector<std::string> data;
  Parser parser([&](const ai::SseEvent &event) {
    data.push_back(event.data);
    return false;
  }, 128);

  EXPECT_EQ(parser.Feed("data: first\n\ndata: second\n\n"), Status::Stopped);
  EXPECT_EQ(parser.Feed("data: third\n\n"), Status::Stopped);
  EXPECT_EQ(data, (std::vector<std::string>{"first"}));
}

TEST(SseParserTest, MakesConsumerExceptionsAStickyFailure)
{
  Parser parser([](const auto &) -> bool { throw std::runtime_error("test"); }, 128);

  EXPECT_EQ(parser.Feed("data: first\n\n"), Status::CallbackError);
  parser.Finish();
  EXPECT_EQ(parser.Feed("data: second\n\n"), Status::CallbackError);
}
} // namespace
