#include "net/Buffer.hpp"
#include "net/src/common/Runtime.hpp"
#include "support/streaming_http_client.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iterator>

namespace
{
using chat::test::Response;
using chat::test::SseReader;
using chat::test::StreamingHttpConnection;
using nlohmann::json;
using namespace std::chrono_literals;

constexpr auto hello_body = "Hello from C++ HTTP server\n";
constexpr auto asset_url = "/vendor/markdown.js";

std::string Env(const char *name)
{
  if (const auto *value = std::getenv(name))
    return value;
  throw std::runtime_error(std::string("missing keep-alive fixture environment: ") + name);
}

std::string Get(std::string_view path = "/api/hello", std::string_view headers = "")
{
  return "GET " + std::string(path) + " HTTP/1.1\r\nHost: localhost\r\n" + std::string(headers) + "\r\n";
}

std::string Post(std::string_view path, std::string_view body, std::string_view headers = "")
{
  return "POST " + std::string(path) + " HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
      std::to_string(body.size()) + "\r\n" + std::string(headers) + "\r\n" + std::string(body);
}

Response Exchange(StreamingHttpConnection &peer, std::string_view bytes)
{
  peer.Send(bytes);
  return peer.ReadFixedResponse();
}

void ExpectReusable(const Response &response, long status)
{
  EXPECT_EQ(response.status, status) << response.headers;
  EXPECT_TRUE(response.Header("Connection").empty()) << response.headers;
}

std::string ReadStaticAsset()
{
  std::ifstream file("frontend/vendor/markdown.js", std::ios::binary);
  if (!file)
    throw std::runtime_error("cannot load the keep-alive static asset");
  return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

class HttpKeepAlive : public testing::Test
{
protected:
  const std::uint16_t port_ = static_cast<std::uint16_t>(std::stoul(Env("CHAT_TEST_PORT")));
  const std::string cookie_header_ = "Cookie: " + Env("CHAT_TEST_COOKIE") + "\r\n";
  const std::string json_headers_ = cookie_header_ + "X-Chat-Request: 1\r\nContent-Type: application/json\r\n";
};

TEST_F(HttpKeepAlive, ReusesOneSocketAcrossFragmentedStaticAndAuthenticatedRequests)
{
  StreamingHttpConnection peer(port_);
  const int no_delay = 1;
  chat::test::raw::CheckSocketCall(setsockopt(peer.Fd(), IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay)),
                                   "set TCP_NODELAY");
  const auto hello = Get();
  for (const char &byte : hello)
    peer.Send(std::string_view(&byte, 1));
  const auto first = peer.ReadFixedResponse();
  ExpectReusable(first, 200);
  EXPECT_EQ(first.body, hello_body);

  const auto echo = Exchange(peer, Post("/api/echo", "reuse-payload"));
  ExpectReusable(echo, 200);
  EXPECT_EQ(echo.body, "reuse-payload");
  const auto asset = Exchange(peer, Get(asset_url));
  ExpectReusable(asset, 200);
  EXPECT_TRUE(asset.body == ReadStaticAsset()) << asset.body.size();

  const auto me = Exchange(peer, Get("/api/auth/me", cookie_header_));
  ExpectReusable(me, 200);
  EXPECT_TRUE(me.Json().contains("user"));
  const auto created = Exchange(peer, Post("/api/conversations", R"({"title":"keepalive"})", json_headers_));
  ExpectReusable(created, 201);
  EXPECT_EQ(created.Json().at("conversation").at("title"), "keepalive");
  EXPECT_EQ(Exchange(peer, hello).body, hello_body);
}

TEST_F(HttpKeepAlive, ReusesTheConnectionAfterRequestsAtTheParserLimits)
{
  StreamingHttpConnection peer(port_);
  const std::string body(256 * 1024, 'a');
  const auto echo = Exchange(peer, Post("/api/echo", body));
  ExpectReusable(echo, 200);
  EXPECT_TRUE(echo.body == body) << echo.body.size();

  const std::string prefix = "GET /api/hello HTTP/1.1\r\nHost: localhost\r\nX-Pad: ";
  const auto max_header = Exchange(peer, prefix + std::string(16384 - prefix.size(), 'h') + "\r\n\r\n");
  ExpectReusable(max_header, 200);
  EXPECT_EQ(max_header.body, hello_body);
  EXPECT_EQ(Exchange(peer, Get()).body, hello_body);
}

TEST_F(HttpKeepAlive, PreservesResponseOrderAcrossPipelinedSyncAndAsyncRequests)
{
  StreamingHttpConnection peer(port_);
  const auto batch = Get() + Post("/api/echo", "alpha") + Post("/api/echo", "beta-gamma") +
      Get("/api/auth/config") + Post("/api/conversations", R"({"title":"pipe-async"})", json_headers_) +
      Get() + Post("/api/echo", "after-async");
  const auto split = batch.size() / 2;
  peer.Send(std::string_view(batch).substr(0, split));
  peer.Send(std::string_view(batch).substr(split));
  for (const auto *body : {hello_body, "alpha", "beta-gamma"})
  {
    const auto response = peer.ReadFixedResponse();
    ExpectReusable(response, 200);
    EXPECT_EQ(response.body, body);
  }
  const auto config = peer.ReadFixedResponse();
  ExpectReusable(config, 200);
  EXPECT_TRUE(config.Json().contains("registration_enabled"));
  const auto created = peer.ReadFixedResponse();
  ExpectReusable(created, 201);
  EXPECT_EQ(created.Json().at("conversation").at("title"), "pipe-async");
  EXPECT_EQ(peer.ReadFixedResponse().body, hello_body);
  EXPECT_EQ(peer.ReadFixedResponse().body, "after-async");
  EXPECT_EQ(Exchange(peer, Get()).body, hello_body);
}

TEST_F(HttpKeepAlive, ResumesPipeliningAfterInputAndOutputBackpressure)
{
  {
    const auto expected = ReadStaticAsset();
    ASSERT_GT(expected.size(), 64u * 1024);
    StreamingHttpConnection peer(port_, 10, 4096);
    peer.Send(Get(asset_url) + Get() + Post("/api/echo", "after-large"));
    const auto asset = peer.ReadFixedResponse();
    ExpectReusable(asset, 200);
    EXPECT_TRUE(asset.body == expected) << asset.body.size();
    EXPECT_EQ(peer.ReadFixedResponse().body, hello_body);
    EXPECT_EQ(peer.ReadFixedResponse().body, "after-large");
  }
  const std::string payload(4096, 'p');
  std::string batch;
  for (int index = 0; index < 20; ++index)
    batch += Post("/api/echo", std::to_string(index) + payload);
  ASSERT_GT(batch.size(), 80u * 1024);
  StreamingHttpConnection peer(port_, 10);
  auto sender = std::async(std::launch::async, [&] { peer.Send(batch); });
  for (int index = 0; index < 20; ++index)
  {
    SCOPED_TRACE(index);
    const auto response = peer.ReadFixedResponse();
    ExpectReusable(response, 200);
    EXPECT_TRUE(response.body == std::to_string(index) + payload) << response.body.size();
  }
  sender.get();
}

TEST_F(HttpKeepAlive, ResumesThePipelineWhenOneResponseExactlyFillsTheSendBuffer)
{
  constexpr std::string_view header = "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\n"
                                      "Content-Length: 00000\r\n\r\n";
  const std::string payload(Buffer::kDefaultMaxBytes - header.size(), 'p');
  StreamingHttpConnection peer(port_, 10, 4096);
  peer.Send(Post("/api/echo", payload) + Get());

  const auto echo = peer.ReadFixedResponse();
  ExpectReusable(echo, 200);
  EXPECT_EQ(echo.headers.size() + std::string_view("\r\n").size() + echo.body.size(), Buffer::kDefaultMaxBytes);
  EXPECT_TRUE(echo.body == payload) << echo.body.size();
  const auto next = peer.ReadFixedResponse();
  ExpectReusable(next, 200);
  EXPECT_EQ(next.body, hello_body);
}

TEST_F(HttpKeepAlive, ExplicitCloseDiscardsTheTrailingPipeline)
{
  StreamingHttpConnection peer(port_);
  ExpectReusable(Exchange(peer, Get()), 200);
  const auto response = Exchange(peer, Get("/api/hello", "Connection: close\r\n") + Get());
  EXPECT_EQ(response.status, 200);
  EXPECT_EQ(response.body, hello_body);
  EXPECT_EQ(response.Header("Connection"), "close");
  EXPECT_TRUE(peer.ReadAvailable(1).empty());
}

TEST_F(HttpKeepAlive, HalfCloseDeliversCompleteRequestsAndRejectsPartialOnes)
{
  {
    StreamingHttpConnection peer(port_);
    peer.HalfClose();
    EXPECT_TRUE(peer.ReadAvailable(1).empty());
  }
  {
    StreamingHttpConnection peer(port_);
    ExpectReusable(Exchange(peer, Get()), 200);
    peer.HalfClose();
    EXPECT_TRUE(peer.ReadAvailable(1).empty());
  }
  {
    StreamingHttpConnection peer(port_);
    peer.Send(Get("/api/auth/me", cookie_header_));
    peer.HalfClose();
    const auto response = peer.ReadFixedResponse();
    EXPECT_EQ(response.status, 200);
    EXPECT_TRUE(response.Json().contains("user"));
    EXPECT_TRUE(response.Header("Connection").empty() || response.Header("Connection") == "close");
    EXPECT_TRUE(peer.ReadAvailable(1).empty());
  }
  {
    StreamingHttpConnection peer(port_);
    peer.Send(Get() + Post("/api/echo", "second-before-fin"));
    peer.HalfClose();
    EXPECT_EQ(peer.ReadFixedResponse().body, hello_body);
    const auto response = peer.ReadFixedResponse();
    EXPECT_EQ(response.status, 200);
    EXPECT_EQ(response.body, "second-before-fin");
    EXPECT_TRUE(response.Header("Connection").empty() || response.Header("Connection") == "close");
    EXPECT_TRUE(peer.ReadAvailable(1).empty());
  }
  {
    StreamingHttpConnection peer(port_);
    ExpectReusable(Exchange(peer, Get()), 200);
    peer.Send("POST /api/echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 10\r\n\r\nabc");
    peer.HalfClose();
    const auto response = peer.ReadFixedResponse();
    EXPECT_EQ(response.status, 400);
    EXPECT_TRUE(response.Json().contains("error"));
    EXPECT_EQ(response.Header("Connection"), "close");
    EXPECT_TRUE(peer.ReadAvailable(1).empty());
  }
}

TEST_F(HttpKeepAlive, ParserErrorsCloseAPreviouslyReusableConnection)
{
  const std::string prefix = "GET /api/hello HTTP/1.1\r\nHost: localhost\r\nX-Pad: ";
  const std::pair<std::string, long> cases[] = {
      {"GET /api/hello HTTP/1.0\r\nHost: localhost\r\nConnection: keep-alive\r\n\r\n", 400},
      {"POST /api/echo HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n", 400},
      {"POST /api/echo HTTP/1.1\r\nHost: localhost\r\n\r\n", 411},
      {"POST /api/echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 262145\r\n\r\n", 413},
      {prefix + std::string(16385 - prefix.size(), 'h') + "\r\n\r\n", 431},
  };
  for (const auto &[request, status] : cases)
  {
    SCOPED_TRACE(status);
    StreamingHttpConnection peer(port_);
    ExpectReusable(Exchange(peer, Get()), 200);
    const auto response = Exchange(peer, request);
    EXPECT_EQ(response.status, status);
    EXPECT_TRUE(response.Json().contains("error"));
    EXPECT_EQ(response.Header("Connection"), "close");
    EXPECT_TRUE(peer.ReadAvailable(1).empty());
  }
}

TEST_F(HttpKeepAlive, PreflightAndBusinessErrorsKeepTheConnectionReusable)
{
  StreamingHttpConnection peer(port_);
  const auto preflight = Exchange(peer, "OPTIONS /api/conversations HTTP/1.1\r\nHost: 127.0.0.1:" +
      std::to_string(port_) + "\r\nOrigin: http://127.0.0.1:" + std::to_string(port_) + "\r\n\r\n");
  ExpectReusable(preflight, 204);
  EXPECT_TRUE(preflight.Header("Content-Length").empty());
  EXPECT_TRUE(preflight.body.empty());
  const auto forbidden = Exchange(peer, Post("/api/conversations", "{}", "Content-Type: application/json\r\n"));
  ExpectReusable(forbidden, 403);
  EXPECT_EQ(forbidden.Json().at("code"), "csrf_rejected");
  const auto unauthenticated = Exchange(peer, Get("/api/auth/me"));
  ExpectReusable(unauthenticated, 401);
  EXPECT_EQ(unauthenticated.Json().at("code"), "unauthenticated");
  const auto failure = Exchange(peer, Get("/api/test/error"));
  ExpectReusable(failure, 500);
  EXPECT_EQ(failure.Json().at("code"), "internal");
  ExpectReusable(Exchange(peer, Get("/does-not-exist")), 404);
  EXPECT_EQ(Exchange(peer, Get()).body, hello_body);
}

TEST_F(HttpKeepAlive, SseClosesAReusedConnectionAfterTheFinalEvent)
{
  StreamingHttpConnection peer(port_);
  const auto created = Exchange(peer, Post("/api/conversations", R"({"title":"sse-close"})", json_headers_));
  ExpectReusable(created, 201);
  const auto id = created.Json().at("conversation").at("id");
  const json body{{"conversation_id", id}, {"request_id", "keepalive-sse-close"}, {"provider", "local-test"},
                  {"model", "fixture"}, {"stream", true}, {"content", "answer before close"}};
  peer.Send(Post("/api/chat", body.dump(), json_headers_) + Get());
  const auto headers = peer.ReadHeaders();
  EXPECT_EQ(headers.Header("Connection"), "close");
  SseReader stream(peer, headers);
  std::vector<std::string> events;
  while (const auto frame = stream.Next())
    if (const auto event = frame->find("event"); event != frame->end())
      events.push_back(event->second);
  EXPECT_EQ(events, (std::vector<std::string>{"meta", "delta", "done"}));
  EXPECT_TRUE(peer.ReadAvailable(1).empty());
}

TEST(HttpKeepAliveIdle, ClosesAnIdleReusedConnectionAtTheNetworkDeadline)
{
  const auto port = static_cast<std::uint16_t>(std::stoul(Env("CHAT_TEST_PORT")));
  StreamingHttpConnection peer(port, kIdleTimeout + 5);
  const auto response = Exchange(peer, Get());
  ExpectReusable(response, 200);
  EXPECT_EQ(response.body, hello_body);
  const auto start = std::chrono::steady_clock::now();
  EXPECT_TRUE(peer.ReadAvailable(1).empty());
  const auto elapsed = std::chrono::steady_clock::now() - start;
  EXPECT_GE(elapsed, std::chrono::seconds(kIdleTimeout) - 500ms);
  EXPECT_LE(elapsed, std::chrono::seconds(kIdleTimeout) + 3s);
}
} // namespace
