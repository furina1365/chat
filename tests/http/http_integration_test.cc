#include "../support/streaming_http_client.hpp"
#include "http/Http.hpp"
#include "net/EventLoop.hpp"
#include "net/Runtime.hpp"
#include "net/TcpConnection.hpp"
#include "net/src/common/Socket.hpp"

#include <gtest/gtest.h>

#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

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
  chat::test::StreamingHttpConnection peer(TestPort(), 5);
  if (fragment)
  {
    const int no_delay = 1;
    chat::test::raw::CheckSocketCall(setsockopt(peer.Fd(), IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay)),
                                    "set TCP_NODELAY");
    for (const char &byte : bytes)
      peer.Send(std::string_view(&byte, 1));
  }
  else
    peer.Send(bytes);
  if (half_close)
    peer.HalfClose();
  auto response = peer.ReadFixedResponse();
  if (half_close || response.Header("Connection") == "close")
    EXPECT_TRUE(peer.ReadAvailable(1).empty());
  return response;
}

TEST(HttpServer, EnablesTcpNoDelayOnHttpSockets)
{
  EventLoop loop;
  ASSERT_TRUE(loop.Init());
  Socket socket_fd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  ASSERT_GE(socket_fd.fd(), 0);
  const HttpHandler handler = [](const auto &, const auto &) {};
  auto connection = http::detail::MakeConnection(&loop, socket_fd.Release(), handler);
  int enabled = 0;
  socklen_t size = sizeof(enabled);
  EXPECT_EQ(getsockopt(connection->fd(), IPPROTO_TCP, TCP_NODELAY, &enabled, &size), 0);
  EXPECT_EQ(enabled, 1);
  connection->Stop();
  loop.Shutdown();
}

TEST(HttpServer, HTTP01_FragmentedEchoAndHello)
{
  const auto hello = Request("GET /api/hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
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

TEST(HttpServer, AppliesEachUploadLimitOnlyToItsOwnRequest)
{
  const auto header = [](const std::string &path, std::size_t size) {
    return "POST " + path + " HTTP/1.1\r\nHost: localhost\r\nContent-Length: " +
           std::to_string(size) + "\r\n\r\n";
  };
  const std::pair<const char *, std::size_t> uploads[] = {
      {"/api/library/items?kind=file", 8 * 1024 * 1024},
      {"/api/chat/attachments?name=test.txt", 5 * 1024 * 1024},
  };
  for (const auto &[path, limit] : uploads)
  {
    SCOPED_TRACE(path);
    EXPECT_EQ(Request(header(path, limit + 1)).status, 413);
    chat::test::StreamingHttpConnection peer(TestPort(), 10);
    peer.Send(header(path, limit));
    peer.Send(std::string(limit, 'a'));
    // Omit X-Chat-Request to stop at the real route's CSRF check without storing files.
    const auto accepted = peer.ReadFixedResponse();
    ASSERT_EQ(accepted.status, 403);
    EXPECT_EQ(accepted.Json().at("code"), "csrf_rejected");
    peer.Send(header("/api/echo", 256 * 1024 + 1));
    EXPECT_EQ(peer.ReadFixedResponse().status, 413);
  }
}

TEST(HttpServer, SEC04_RejectsPrivateFilesAndLiteralDotSegments)
{
  for (const auto *path : {"/config.json", "/../config.json", "/src/../config.json", "/backend/main.cc"})
  {
    SCOPED_TRACE(path);
    const auto response = Request(std::string("GET ") + path +
                                  " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    EXPECT_EQ(response.status, 404);
    EXPECT_EQ(response.body.find("api_key"), response.body.npos);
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

TEST(HttpServer, TruncatedRegistrationDoesNotCreateAnAccount)
{
  const std::string body = R"({"username":"truncated_registration","password":"local framing fixture password"})";
  const auto registration = [&](std::size_t length) {
    return "POST /api/auth/register HTTP/1.1\r\nHost: localhost\r\n"
           "Content-Type: application/json\r\nX-Chat-Request: 1\r\nContent-Length: " +
           std::to_string(length) + "\r\n\r\n" + body;
  };
  const auto rejected = Request(registration(body.size() + 1), false, true);
  ASSERT_EQ(rejected.status, 400) << rejected.body;
  EXPECT_TRUE(rejected.Header("Set-Cookie").empty());
  const auto retried = Request(registration(body.size()));
  ASSERT_EQ(retried.status, 201) << retried.body;
  EXPECT_EQ(retried.Json().at("user").at("username"), "truncated_registration");
}

class HttpConnectionLifecycle : public testing::Test
{
protected:
  void SetUp() override
  {
    ASSERT_TRUE(loop.Init());
    int descriptors[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, descriptors), 0);
    client = Socket(descriptors[0]);
    Socket server(descriptors[1]);
    constexpr std::string_view request = "GET /stream HTTP/1.1\r\nHost: localhost\r\n\r\n";
    ASSERT_EQ(send(client.fd(), request.data(), request.size(), MSG_NOSIGNAL), static_cast<ssize_t>(request.size()));
    connection = http::detail::MakeConnection(&loop, server.Release(), handler);
    loop.SetShutdownCallback([&] { connection->Stop(); });
    loop.timerQueue().AddTimer(NowMs() + 2000, [&] { loop.Quit(); });
  }

  void Run()
  {
    loop.Loop();
    loop.Shutdown();
    EXPECT_TRUE(connection->CanDestroy());
  }

  EventLoop loop;
  Socket client;
  std::shared_ptr<HttpResponse> stream;
  unsigned cancellations = 0;
  const HttpHandler handler = [this](const HttpRequest &, const auto &response) {
    stream = response;
    stream->SetCancelHandler([this] { ++cancellations; });
    stream->StartStream();
  };
  std::unique_ptr<TcpConnection> connection;
};

TEST_F(HttpConnectionLifecycle, CancelsAStreamWhenItsEventLoopRejectsTheWakeup)
{
  bool cancelled_before_close = false;
  loop.SetEveryLoopCallback([&] {
    if (!stream)
      return;
    EXPECT_FALSE(stream->cancelToken()->load());
    loop.Quit();
    EXPECT_TRUE(stream->SendEvent("delta", "pending wakeup"));
    cancelled_before_close = stream->cancelToken()->load();
  });
  Run();

  ASSERT_NE(stream, nullptr);
  EXPECT_TRUE(cancelled_before_close);
  EXPECT_EQ(cancellations, 1u);
}

TEST_F(HttpConnectionLifecycle, DiscardsAQueuedWakeupAfterTheConnectionCloses)
{
  bool continued = false;
  loop.SetEveryLoopCallback([&] {
    if (!stream)
      return;
    EXPECT_TRUE(stream->SendEvent("delta", "pending wakeup"));
    const std::weak_ptr<HttpResponse> pending = stream;
    connection->Stop();
    stream.reset();
    EXPECT_TRUE(pending.expired());
    EXPECT_TRUE(loop.QueueInLoop([&] {
      continued = true;
      loop.Quit();
    }));
  });
  Run();

  EXPECT_TRUE(continued);
  EXPECT_EQ(cancellations, 1u);
}

std::size_t OpenDescriptors(const std::filesystem::path &process)
{
  return std::distance(std::filesystem::directory_iterator(process / "fd"), std::filesystem::directory_iterator{});
}

struct Resources
{
  std::size_t threads = 0;
  std::size_t resident_kib = 0;
};

Resources ReadResources(const std::filesystem::path &process)
{
  std::ifstream status(process / "status");
  Resources resources;
  for (std::string field; status >> field;)
  {
    if (field == "Threads:")
      status >> resources.threads;
    else if (field == "VmRSS:")
      status >> resources.resident_kib;
    status.ignore(std::numeric_limits<std::streamsize>::max(), '\n');
  }
  if (!resources.threads || !resources.resident_kib)
    throw std::runtime_error("failed to read server thread and RSS counts");
  return resources;
}

TEST(HttpServer, FAIL06_ReturnsToBaselineAfterRepeatedConnectionBursts)
{
  using namespace std::chrono_literals;
  using chat::test::StreamingHttpConnection;
  const auto *pid = std::getenv("CHAT_TEST_SERVER_PID");
  ASSERT_NE(pid, nullptr);
  const auto process = std::filesystem::path("/proc") / pid;
  constexpr char hello[] = "GET /api/hello HTTP/1.1\r\nHost: localhost\r\n\r\n";
  ASSERT_EQ(Request(hello).status, 200);
  const auto baseline_fds = OpenDescriptors(process);
  const auto baseline_threads = ReadResources(process).threads;
  const auto wait_for_fds = [&](auto reached) {
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (std::chrono::steady_clock::now() < deadline)
    {
      if (reached(OpenDescriptors(process)))
        return true;
      std::this_thread::sleep_for(10ms);
    }
    return false;
  };
  const std::string incomplete = "POST /api/echo HTTP/1.1\r\nHost: localhost\r\nContent-Length: 262144\r\n\r\nx";
  const auto echo = incomplete + std::string(262143, 'x');
  Resources warm;
  for (int wave = 0; wave < 4; ++wave)
  {
    SCOPED_TRACE(wave);
    std::vector<std::unique_ptr<StreamingHttpConnection>> peers;
    for (int i = 0; i < 48; ++i)
      peers.push_back(std::make_unique<StreamingHttpConnection>(TestPort(), 3, 4096));
    ASSERT_TRUE(wait_for_fds([&](auto count) { return count >= baseline_fds + 40; }));
    for (std::size_t i = 0; i < peers.size(); ++i)
    {
      auto &peer = *peers[i];
      switch (i % 3)
      {
      case 0:
        peer.Close();
        break;
      case 1:
        peer.Send(incomplete);
        peer.Reset();
        break;
      case 2:
        peer.Send(echo);
        ASSERT_EQ(peer.ReadHeaders().status, 200);
        peer.Reset();
        break;
      }
    }
    ASSERT_TRUE(wait_for_fds([&](auto count) { return count <= baseline_fds + 1; }));
    const auto resources = ReadResources(process);
    EXPECT_EQ(resources.threads, baseline_threads);
    if (wave == 0)
      warm = resources;
    else
    {
      EXPECT_LE(resources.resident_kib, warm.resident_kib + 8192U);
    }
    EXPECT_EQ(Request(hello).status, 200);
  }
}
} // namespace
