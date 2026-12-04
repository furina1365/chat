#include "../support/raw_http_client.hpp"

#include <gtest/gtest.h>

#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace
{
std::uint16_t TestPort()
{
  const auto *port = std::getenv("CHAT_TEST_PORT");
  if (!port)
    throw std::runtime_error("the HTTP integration fixture must set CHAT_TEST_PORT");
  const std::string_view value(port);
  std::uint16_t parsed_port = 0;
  const auto parsed = std::from_chars(value.data(), value.data() + value.size(), parsed_port);
  if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() || !parsed_port)
    throw std::runtime_error("CHAT_TEST_PORT must contain a valid nonzero port");
  return parsed_port;
}

chat::test::Response Request(std::string_view bytes, bool fragment = false, bool half_close = false)
{
  return chat::test::RequestRaw(TestPort(), bytes, fragment, half_close);
}

TEST(HttpServer, HTTP01_FragmentedEchoAndOneRequestPerConnection)
{
  const auto hello = Request("GET /api/hello HTTP/1.1\r\nHost: localhost\r\n\r\n"
                             "GET /api/hello HTTP/1.1\r\nHost: localhost\r\n\r\n");
  EXPECT_EQ(hello.status, 200);
  EXPECT_NE(hello.headers.find("\r\nConnection: close"), std::string::npos);
  EXPECT_NE(hello.headers.find("\r\nContent-Type: text/plain; charset=utf-8"), std::string::npos);
  EXPECT_EQ(hello.body, "Hello from C++ HTTP server\n");

  const std::string body = "你好\n第二行";
  const auto echo = Request("POST /api/echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
                            std::to_string(body.size()) + "\r\n\r\n" + body, true);
  EXPECT_EQ(echo.status, 200);
  EXPECT_EQ(echo.body, body);
}

TEST(HttpServer, HTTP02_RejectsUnsupportedAndAmbiguousRequestFraming)
{
  const std::pair<std::string_view, int> cases[] = {
      {"POST /api/echo HTTP/1.1\r\nHost: localhost\r\n\r\n", 411},
      {"POST /api/echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 262145\r\n\r\n", 413},
      {"POST /api/echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\nContent-Length: 1\r\n\r\n", 400},
      {"POST /api/echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", 400},
      {"GET /api/hello HTTP/1.0\r\nHost: localhost\r\n\r\n", 400},
      {"GET /api/hello HTTP/1.1\r\nHost: localhost\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n\r\n", 400},
  };
  for (const auto &[request, status] : cases)
  {
    SCOPED_TRACE(request);
    const auto rejected = Request(request);
    EXPECT_EQ(rejected.status, status);
    EXPECT_NE(rejected.headers.find("\r\nConnection: close"), std::string::npos);
  }
}

TEST(HttpServer, HTTP03_EnforcesHeaderAndBodyLimitsInBytes)
{
  const std::string body(262144, 'b');
  const auto at_body_limit = Request("POST /api/echo HTTP/1.1\r\nHost: localhost\r\n"
                                     "Content-Length: 262144\r\n\r\n" + body);
  EXPECT_EQ(at_body_limit.status, 200);
  EXPECT_TRUE(at_body_limit.body == body) << "echoed body has " << at_body_limit.body.size() << " bytes";
  EXPECT_EQ(Request("POST /api/echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 262145\r\n\r\n").status, 413);

  const std::string prefix = "POST /api/echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1\r\nX-Padding: ";
  const std::string padding(16384 - prefix.size(), 'p');
  const auto at_header_limit = Request(prefix + padding + "\r\n\r\na");
  EXPECT_EQ(at_header_limit.status, 200);
  EXPECT_EQ(at_header_limit.body, "a");
  EXPECT_EQ(Request(prefix + padding + "p\r\n\r\n").status, 431);
}

TEST(HttpServer, HTTP04_RejectsInvalidHeadersAndIncompleteRequestsAtHalfClose)
{
  const std::string_view invalid[] = {
      "GET /api/hello HTTP/1.1\r\nInvalid Header: x\r\n\r\n",
      "GET /api/hello HTTP/1.1\r\nHost: localhost\r\n",
      "POST /api/echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\n\r\na",
  };
  for (const auto request : invalid)
  {
    SCOPED_TRACE(request);
    const auto rejected = Request(request, false, true);
    EXPECT_EQ(rejected.status, 400);
    EXPECT_NE(rejected.headers.find("\r\nConnection: close"), std::string::npos);
  }
}
} // namespace
