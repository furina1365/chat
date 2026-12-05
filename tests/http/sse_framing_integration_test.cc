#include "../support/loopback_http.hpp"
#include "../support/streaming_http_client.hpp"

#include <gtest/gtest.h>

#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using chat::test::SseFrame;

constexpr std::string_view kDone = "event: done\ndata: {}\n\n";

std::string Chunk(std::string_view content, std::string_view extension = {})
{
  std::ostringstream wire;
  wire << std::hex << content.size() << extension << "\r\n" << content << "\r\n";
  return wire.str();
}

std::vector<SseFrame> Events(const std::string &chunks)
{
  chat::test::LoopbackHttp upstream(chat::test::LoopbackHttp::RawResponse{},
                                   "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\n"
                                    "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n" + chunks);
  chat::test::StreamingHttpConnection client(upstream.Port());
  client.Send("POST /api/chat HTTP/1.1\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n");
  chat::test::SseReader reader(client);
  EXPECT_TRUE(upstream.Request().headers.compare(0, 15, "POST /api/chat ") == 0);
  std::vector<SseFrame> events;
  while (auto frame = reader.Next())
    events.push_back(std::move(*frame));
  return events;
}

TEST(SseHttpFraming, ReadsTheDoneEventWithACompleteFinalChunk)
{
  EXPECT_EQ(Events(Chunk(kDone) + "0\r\n\r\n"),
            (std::vector<SseFrame>{{{"event", "done"}, {"data", "{}"}}}));
}

TEST(SseHttpFraming, RejectsTheDoneEventWithoutCompleteHttpTermination)
{
  for (const std::string_view suffix : {"", "0", "0\r\n", "0\r\n\r", "0\r\nX-Test: value\r\n"})
  {
    SCOPED_TRACE(testing::PrintToString(suffix));
    try
    {
      Events(Chunk(kDone) + std::string(suffix));
      ADD_FAILURE() << "accepted a truncated HTTP chunk";
    }
    catch (const std::runtime_error &error)
    {
      EXPECT_NE(std::string_view(error.what()).find("HTTP chunk"), std::string_view::npos) << error.what();
    }
  }
}

TEST(SseHttpFraming, ReadsEventsAcrossChunksWithAnExtensionAndTrailer)
{
  const auto chunks = Chunk(kDone.substr(0, 8), ";test=1") + Chunk(kDone.substr(8)) + "0\r\nX-Test: value\r\n\r\n";
  EXPECT_EQ(Events(chunks), (std::vector<SseFrame>{{{"event", "done"}, {"data", "{}"}}}));
}
} // namespace
