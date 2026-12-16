#include "http/HttpRouter.hpp"
#include "http/src/HttpParser.hpp"
#include "support/http_response_test_peer.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace
{
thread_local bool fail_next_parser_execute = false;
}

extern "C" llhttp_errno_t __real_llhttp_execute(llhttp_t *parser, const char *data, std::size_t count);

extern "C" llhttp_errno_t __wrap_llhttp_execute(llhttp_t *parser, const char *data, std::size_t count)
{
  if (std::exchange(fail_next_parser_execute, false))
    return HPE_INVALID_EOF_STATE;
  return __real_llhttp_execute(parser, data, count);
}

namespace
{
using Status = HttpParser::Status;

std::string HeaderWithSize(std::size_t size)
{
  const std::string prefix = "GET / HTTP/1.1\r\nX-Padding: ";
  const std::string suffix = "\r\n\r\n";
  return prefix + std::string(size - prefix.size() - suffix.size(), 'x') + suffix;
}

TEST(HttpParser, AssemblesRequestSplitAtEveryByte)
{
  const std::string body("a\0b\n", 4);
  const std::string request = "POST /api/echo?item=1 HTTP/1.1\r\nHost: local\r\n"
                              "X-Ab9: Mixed value\r\nContent-Length: 4\r\n\r\n" + body;
  for (std::size_t split = 0; split <= request.size(); ++split)
  {
    SCOPED_TRACE(split);
    HttpParser parser;
    std::size_t consumed = 0;
    const std::string_view input(request);
    EXPECT_EQ(parser.Feed(input.substr(0, split), consumed),
              split == request.size() ? Status::Complete : Status::NeedMore);
    EXPECT_EQ(consumed, split);
    EXPECT_EQ(parser.Feed(input.substr(split), consumed), Status::Complete);
    EXPECT_EQ(consumed, input.size() - split);
    EXPECT_EQ(parser.Finish(), Status::Complete);
    EXPECT_EQ(parser.request().method, "POST");
    EXPECT_EQ(parser.request().path, "/api/echo?item=1");
    EXPECT_EQ(parser.request().body, body);
    const decltype(HttpRequest::headers) expected{
        {"host", "local"}, {"x-ab9", "Mixed value"}, {"content-length", "4"}};
    EXPECT_EQ(parser.request().headers, expected);
    EXPECT_EQ(parser.errorStatus(), 0);
  }
}

TEST(HttpParser, LeavesTheNextRequestForParsingAfterReset)
{
  HttpParser parser;
  std::size_t consumed = 0;
  const std::string_view first = "POST /first HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\n\r\nx";
  const std::string_view second = "GET /second HTTP/1.1\r\nConnection: close\r\n\r\n";
  const auto batch = std::string(first) + std::string(second);
  ASSERT_EQ(parser.Feed(batch, consumed), Status::Complete);
  ASSERT_EQ(consumed, first.size());
  auto pending = std::string_view(batch).substr(consumed);
  EXPECT_EQ(parser.request().path, "/first");
  EXPECT_EQ(parser.request().body, "x");
  EXPECT_TRUE(parser.shouldKeepAlive());

  EXPECT_EQ(parser.Feed(pending, consumed), Status::Complete);
  EXPECT_EQ(consumed, 0u);
  parser.Reset();
  EXPECT_TRUE(parser.empty());
  ASSERT_EQ(parser.Feed(pending, consumed), Status::Complete);
  EXPECT_EQ(consumed, second.size());
  EXPECT_EQ(parser.request().method, "GET");
  EXPECT_EQ(parser.request().path, "/second");
  EXPECT_TRUE(parser.request().body.empty());
  EXPECT_FALSE(parser.shouldKeepAlive());
}

TEST(HttpParser, CountsOnlyHeaderBytesAgainstTheHeaderLimit)
{
  constexpr std::size_t limit = 16388;
  std::size_t consumed = 0;
  HttpParser exact;
  EXPECT_EQ(exact.Feed(HeaderWithSize(limit), consumed), Status::Complete);

  HttpParser excessive;
  const auto input = HeaderWithSize(limit + 1);
  EXPECT_EQ(excessive.Feed(std::string_view(input).substr(0, limit - 1), consumed), Status::NeedMore);
  EXPECT_EQ(excessive.Feed(std::string_view(input).substr(limit - 1), consumed), Status::Error);
  EXPECT_EQ(excessive.errorStatus(), 431);

  const std::string prefix = "POST / HTTP/1.1\r\nContent-Length: 1\r\nX-Padding: ";
  const std::string headers = prefix + std::string(limit - prefix.size() - 4, 'x') + "\r\n\r\n";
  HttpParser body_at_boundary;
  EXPECT_EQ(body_at_boundary.Feed(headers + "y", consumed), Status::Complete);
  EXPECT_EQ(body_at_boundary.request().body, "y");
}

TEST(HttpParser, AcceptsTheBodyLimitAndRejectsADeclaredSizeAboveIt)
{
  std::size_t consumed = 0;
  HttpParser exact;
  EXPECT_EQ(exact.Feed("POST / HTTP/1.1\r\nContent-Length: 262144\r\n\r\n", consumed), Status::NeedMore);
  const std::string body(262144, 'b');
  EXPECT_EQ(exact.Feed(body, consumed), Status::Complete);
  EXPECT_EQ(exact.request().body, body);

  HttpParser excessive;
  EXPECT_EQ(excessive.Feed("POST / HTTP/1.1\r\nContent-Length: 262145\r\n\r\n", consumed), Status::Error);
  EXPECT_EQ(excessive.errorStatus(), 413);
  EXPECT_TRUE(excessive.request().body.empty());
}

TEST(HttpParser, UsesTheExactMethodAndPathForTheRegisteredBodyLimit)
{
  const std::string body(270000, '\0');
  std::size_t consumed = 0;
  HttpRouter routes;
  const auto handler = [](const auto &, const auto &) {};
  routes.Add("POST", "/upload", handler, body.size());
  HttpParser parser(&routes);
  EXPECT_EQ(parser.Feed("POST /upload?kind=file HTTP/1.1\r\nContent-Length: 270000\r\n\r\n", consumed),
            Status::NeedMore);
  EXPECT_EQ(parser.Feed(body, consumed), Status::Complete);
  EXPECT_TRUE(parser.request().body == body);

  for (const auto *header : {"POST /upload-other HTTP/1.1\r\nContent-Length: 270000\r\n\r\n",
                             "GET /upload HTTP/1.1\r\nContent-Length: 270000\r\n\r\n",
                             "POST /upload HTTP/1.1\r\nContent-Length: 270001\r\n\r\n"})
  {
    parser.Reset();
    EXPECT_EQ(parser.Feed(header, consumed), Status::Error);
    EXPECT_EQ(parser.errorStatus(), 413);
  }

  routes.Add("POST", "/upload", handler);
  parser.Reset();
  EXPECT_EQ(parser.Feed("POST /upload HTTP/1.1\r\nContent-Length: 270000\r\n\r\n", consumed), Status::Error);
  EXPECT_EQ(parser.errorStatus(), 413);
}

TEST(HttpParser, DistinguishesAnIncompleteHeaderFromAnIncompleteBodyOnEof)
{
  std::size_t consumed = 0;
  HttpParser partial_header;
  EXPECT_EQ(partial_header.Feed("GET / HTTP/1.1\r\nHost: local\r\n", consumed), Status::NeedMore);
  EXPECT_EQ(partial_header.Finish(), Status::Error);
  EXPECT_EQ(partial_header.errorStatus(), 400);
  EXPECT_STREQ(partial_header.errorMessage(), "请求头不完整。");

  HttpParser partial_body;
  EXPECT_EQ(partial_body.Feed("POST / HTTP/1.1\r\nContent-Length: 2\r\n\r\na", consumed), Status::NeedMore);
  EXPECT_EQ(partial_body.Finish(), Status::Error);
  EXPECT_EQ(partial_body.errorStatus(), 400);
  EXPECT_STREQ(partial_body.errorMessage(), "请求体不完整。");
  EXPECT_EQ(partial_body.Feed("b", consumed), Status::Error);
  EXPECT_EQ(partial_body.Finish(), Status::Error);
}

TEST(HttpParser, RejectsARequestWhenTheBodyParserReturnsAnUnexpectedError)
{
  HttpParser parser;
  std::size_t consumed = 0;
  ASSERT_EQ(parser.Feed("POST / HTTP/1.1\r\nContent-Length: 2\r\n\r\n", consumed), Status::NeedMore);
  fail_next_parser_execute = true;
  const auto status = parser.Feed("ab", consumed);
  const bool fault_triggered = !std::exchange(fail_next_parser_execute, false);
  EXPECT_TRUE(fault_triggered);
  EXPECT_EQ(status, Status::Error);
  EXPECT_EQ(parser.errorStatus(), 400);
  EXPECT_EQ(consumed, 0u);
  EXPECT_TRUE(parser.request().body.empty());

  parser.Reset();
  EXPECT_EQ(parser.Feed("GET /next HTTP/1.1\r\nHost: localhost\r\n\r\n", consumed), Status::Complete);
  EXPECT_EQ(parser.request().path, "/next");
}

TEST(HttpParser, RejectsRequestsOutsideTheSupportedHttpFraming)
{
  const struct
  {
    const char *request;
    int status;
  } cases[] = {
      {"GET / HTTP/1.0\r\n\r\n", 400},
      {"GET / HTTP/2.0\r\n\r\n", 400},
      {"GET / HTTP/1.1\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n", 400},
      {"POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", 400},
      {"POST / HTTP/1.1\r\nContent-Length: 2\r\nContent-Length: 1\r\n\r\n", 400},
      {"POST / HTTP/1.1\r\nContent-Length: -1\r\n\r\n", 400},
      {"GET / HTTP/1.1\r\nBad Header: x\r\n\r\n", 400},
      {"POST / HTTP/1.1\r\nHost: local\r\n\r\n", 411},
  };
  for (const auto &[request, status] : cases)
  {
    SCOPED_TRACE(request);
    HttpParser parser;
    std::size_t consumed = 0;
    EXPECT_EQ(parser.Feed(request, consumed), Status::Error);
    EXPECT_EQ(parser.errorStatus(), status);
    EXPECT_NE(parser.errorMessage()[0], '\0');
  }
}

TEST(HttpParser, AcceptsAnExplicitlyEmptyPost)
{
  HttpParser parser;
  std::size_t consumed = 0;
  EXPECT_EQ(parser.Feed("POST / HTTP/1.1\r\nContent-Length: 0\r\n\r\n", consumed), Status::Complete);
  EXPECT_TRUE(parser.request().body.empty());
}

TEST(HttpRouter, DispatchesByMethodAndPathAndPreservesTheQuery)
{
  HttpRouter router;
  const auto response = std::make_shared<HttpResponse>();
  int calls = 0;
  router.Add("GET", "/echo", [&](const HttpRequest &request, const auto &actual_response)
  {
    EXPECT_EQ(request.path, "/echo?x=1");
    EXPECT_EQ(actual_response, response);
    ++calls;
  });
  router.SetFallback([&](const HttpRequest &request, const auto &actual_response)
  {
    EXPECT_EQ(request.method, "POST");
    EXPECT_EQ(request.path, "/echo?x=1");
    EXPECT_EQ(actual_response, response);
    calls += 10;
  });

  router(HttpRequest{"GET", "/echo?x=1", {}, {}}, response);
  EXPECT_EQ(calls, 1);
  router(HttpRequest{"POST", "/echo?x=1", {}, {}}, response);
  EXPECT_EQ(calls, 11);
}

TEST(HttpRouter, ReplacingARouteDispatchesToTheLatestHandler)
{
  HttpRouter router;
  router.Add("GET", "/", [](const auto &, const auto &) { ADD_FAILURE() << "replaced handler called"; });
  bool called = false;
  router.Add("GET", "/", [&](const auto &, const auto &) { called = true; });
  router(HttpRequest{"GET", "/", {}, {}}, std::make_shared<HttpResponse>());
  EXPECT_TRUE(called);
}

TEST(HttpRouter, ReturnsJsonNotFoundWhenNoRouteOrFallbackExists)
{
  HttpRouter router;
  const auto response = std::make_shared<HttpResponse>();
  HttpResponseTestPeer::SetWake(*response);
  router(HttpRequest{"GET", "/unknown", {}, {}}, response);
  const auto wire = HttpResponseTestPeer::Output(*response);
  EXPECT_EQ(wire.find("HTTP/1.1 404 Not Found\r\n"), 0U);
  const auto separator = wire.find("\r\n\r\n");
  ASSERT_NE(separator, wire.npos);
  EXPECT_EQ(wire.substr(separator + 4), R"({"error":"Not Found"})");
}

TEST(HttpResponse, ValidatesHeadersBeforeAddingThem)
{
  HttpResponse response;
  EXPECT_NO_THROW(response.SetHeader("X-Header9", "value with spaces"));
  EXPECT_NO_THROW(response.SetHeader("X-Empty", ""));
  EXPECT_THROW(response.SetHeader("", "value"), std::invalid_argument);
  EXPECT_THROW(response.SetHeader("Bad Header", "value"), std::invalid_argument);
  EXPECT_THROW(response.SetHeader("X-Test:", "value"), std::invalid_argument);
  EXPECT_THROW(response.SetHeader("X-Test", "one\rtwo"), std::invalid_argument);
  EXPECT_THROW(response.SetHeader("X-Test", "one\ntwo"), std::invalid_argument);
  EXPECT_THROW(response.SetHeader("cOnNeCtIoN", "close"), std::invalid_argument);
  EXPECT_THROW(response.SetHeader("content-length", "1"), std::invalid_argument);
  EXPECT_THROW(response.SetHeader("Transfer-Encoding", "chunked"), std::invalid_argument);
}

TEST(HttpResponse, RejectsOversizedNonterminalOutputAndMarksOverload)
{
  HttpResponse response;
  EXPECT_FALSE(response.overloaded());
  EXPECT_FALSE(response.SendEvent("delta", std::string(1024 * 1024, 'x')));
  EXPECT_TRUE(response.overloaded());
  EXPECT_FALSE(response.cancelToken()->load());
}

TEST(HttpResponse, FramesFixedLengthRepliesAndRejectsSubsequentOutput)
{
  HttpResponse response;
  int wakes = 0;
  HttpResponseTestPeer::SetWake(response, [&] { ++wakes; });
  response.SetHeader("X-Request-Id", "fixture");
  const std::string body("a\0b", 3);
  response.Reply("201 Created", body, "application/octet-stream");
  EXPECT_EQ(HttpResponseTestPeer::Output(response),
            "HTTP/1.1 201 Created\r\nContent-Type: application/octet-stream\r\n"
            "X-Request-Id: fixture\r\nContent-Length: 3\r\nConnection: close\r\n\r\n" + body);
  EXPECT_FALSE(response.SendEvent("late", "{}"));
  EXPECT_FALSE(HttpResponseTestPeer::Heartbeat(response));
  EXPECT_EQ(wakes, 1);
}

TEST(HttpResponse, CoalescesWakeupsAndEndsStreamingErrorsWithTheTerminatingChunk)
{
  HttpResponse response;
  int wakes = 0;
  HttpResponseTestPeer::SetWake(response, [&] { ++wakes; });
  EXPECT_FALSE(HttpResponseTestPeer::Heartbeat(response));
  HttpResponseTestPeer::SetKeepAlive(response, true);
  response.StartStream();
  EXPECT_TRUE(HttpResponseTestPeer::IsStreamingActive(response));
  EXPECT_FALSE(HttpResponseTestPeer::Heartbeat(response, true));
  EXPECT_TRUE(HttpResponseTestPeer::Heartbeat(response));
  ASSERT_TRUE(response.SendEvent("delta", "{}"));
  response.Reply("503 Service Unavailable", "{}");
  EXPECT_FALSE(HttpResponseTestPeer::IsStreamingActive(response));
  EXPECT_FALSE(HttpResponseTestPeer::Heartbeat(response));
  EXPECT_FALSE(response.SendEvent("late", "{}"));
  EXPECT_EQ(wakes, 1);
  EXPECT_EQ(HttpResponseTestPeer::Output(response),
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream; charset=utf-8\r\n"
            "Cache-Control: no-cache\r\nX-Accel-Buffering: no\r\nTransfer-Encoding: chunked\r\n"
            "Connection: close\r\n\r\n"
            "d\r\n: connected\n\n\r\n"
            "8\r\n: ping\n\n\r\n"
            "17\r\nevent: delta\ndata: {}\n\n\r\n"
            "17\r\nevent: error\ndata: {}\n\n\r\n"
            "0\r\n\r\n");
}

TEST(HttpResponse, KeepsConnectionsOpenAndOmitsFramingForNoContent)
{
  HttpResponse response;
  HttpResponseTestPeer::SetWake(response);
  HttpResponseTestPeer::SetKeepAlive(response, true);
  response.Reply("204 No Content", "discarded");
  const auto wire = HttpResponseTestPeer::Output(response);
  EXPECT_EQ(wire.rfind("HTTP/1.1 204 No Content\r\n", 0), 0u);
  EXPECT_EQ(wire.find("Content-Length"), wire.npos);
  EXPECT_EQ(wire.find("Connection"), wire.npos);
  EXPECT_EQ(wire.find("\r\n\r\n"), wire.size() - 4);
}

TEST(HttpResponse, QueuesAnIdleHeartbeatOnlyAfterPendingOutputDrains)
{
  HttpResponse response;
  int wakes = 0;
  HttpResponseTestPeer::SetWake(response, [&] { ++wakes; });
  response.StartStream();
  EXPECT_FALSE(HttpResponseTestPeer::Heartbeat(response, true));
  HttpResponseTestPeer::Drain(response);
  ASSERT_TRUE(HttpResponseTestPeer::Heartbeat(response, true));
  EXPECT_EQ(HttpResponseTestPeer::Output(response), "8\r\n: ping\n\n\r\n");
  EXPECT_EQ(wakes, 2);
  EXPECT_FALSE(HttpResponseTestPeer::Heartbeat(response, true));
}

TEST(HttpResponse, PreservesFinalOutputAfterAFullQueue)
{
  HttpResponse response;
  HttpResponseTestPeer::SetWake(response);
  response.StartStream();
  const auto startup = HttpResponseTestPeer::Output(response);
  constexpr std::size_t limit = 1024 * 1024;
  constexpr auto chunk_overhead = std::string_view("fffff\r\nevent: delta\ndata: \n\n\r\n").size();
  ASSERT_TRUE(response.SendEvent("delta", std::string(limit - startup.size() - chunk_overhead, 'x')));
  EXPECT_EQ(HttpResponseTestPeer::Output(response).size(), limit);
  EXPECT_FALSE(response.SendEvent("delta", "x"));
  EXPECT_TRUE(response.overloaded());
  EXPECT_TRUE(response.SendEvent("done", "{}", true));
  EXPECT_EQ(HttpResponseTestPeer::Output(response).substr(limit),
            "16\r\nevent: done\ndata: {}\n\n\r\n0\r\n\r\n");
}

TEST(HttpResponse, InvokesCancellationHandlersOnceAndRejectsLateOutput)
{
  HttpResponse response;
  int calls = 0;
  response.SetCancelHandler([&]
  {
    EXPECT_TRUE(response.cancelToken()->load());
    ++calls;
  });
  HttpResponseTestPeer::Cancel(response);
  HttpResponseTestPeer::Cancel(response);
  EXPECT_EQ(calls, 1);
  response.SetCancelHandler([&] { ++calls; });
  EXPECT_EQ(calls, 2);
  EXPECT_FALSE(response.SendEvent("done", "{}", true));
  EXPECT_TRUE(HttpResponseTestPeer::Output(response).empty());
}
} // namespace
