#include "net/EventLoop.hpp"
#include "net/Runtime.hpp"
#include "net/TcpConnection.hpp"
#include "net/src/common/Socket.hpp"

#include <gtest/gtest.h>

#include <array>
#include <csignal>
#include <string_view>
#include <sys/socket.h>

namespace
{
class EchoConnection final : public TcpConnection
{
public:
  using TcpConnection::TcpConnection;

private:
  void HandleBusiness() override
  {
    if (const auto bytes = in_.readableBytes())
    {
      if (out_.append(in_.peek(), bytes))
        in_.retrieveAll();
    }
  }
};

class ConnectionLifecycle : public testing::Test
{
protected:
  void SetUp() override
  {
    // Match the server's SIGPIPE policy when running the event loop directly.
    previous_sigpipe_ = std::signal(SIGPIPE, SIG_IGN);
    ASSERT_NE(previous_sigpipe_, SIG_ERR);
    ASSERT_TRUE(loop_.Init());
    int descriptors[2];
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, descriptors), 0);
    server_ = Socket(descriptors[0]);
    peer_ = Socket(descriptors[1]);
  }

  void TearDown() override
  {
    if (previous_sigpipe_ != SIG_ERR)
      EXPECT_NE(std::signal(SIGPIPE, previous_sigpipe_), SIG_ERR);
  }

  void DrainUntilClosed(TcpConnection &connection)
  {
    const auto stop = loop_.timerQueue().AddTimer(NowMs() + 2000, [&] { loop_.Quit(); });
    loop_.SetEveryLoopCallback([&] {
      if (connection.CanDestroy())
        loop_.Quit();
    });
    loop_.Loop();
    loop_.timerQueue().Cancel(stop);
    loop_.SetEveryLoopCallback({});
    EXPECT_TRUE(connection.CanDestroy());
  }

  EventLoop loop_;
  Socket server_, peer_;

private:
  void (*previous_sigpipe_)(int) = SIG_ERR;
};

TEST_F(ConnectionLifecycle, DrainsAnEchoBeforeClosingOnPeerEof)
{
  constexpr std::string_view request = "drain before EOF";
  ASSERT_EQ(send(peer_.fd(), request.data(), request.size(), MSG_NOSIGNAL),
            static_cast<ssize_t>(request.size()));
  ASSERT_EQ(shutdown(peer_.fd(), SHUT_WR), 0);
  const int descriptor = server_.fd();
  EchoConnection connection(&loop_, server_.Release());
  EXPECT_EQ(connection.fd(), descriptor);
  EXPECT_FALSE(connection.IsClosed());
  EXPECT_FALSE(connection.CanDestroy());
  DrainUntilClosed(connection);

  std::array<char, request.size()> reply{};
  ASSERT_EQ(recv(peer_.fd(), reply.data(), reply.size(), MSG_WAITALL), static_cast<ssize_t>(request.size()));
  EXPECT_EQ(std::string_view(reply.data(), reply.size()), request);
  char extra;
  EXPECT_EQ(recv(peer_.fd(), &extra, 1, 0), 0);
  EXPECT_TRUE(connection.IsClosed());
  EXPECT_EQ(connection.fd(), -1);
}

TEST_F(ConnectionLifecycle, StopRetiresAnIdleConnectionAndIsIdempotent)
{
  EchoConnection connection(&loop_, server_.Release());
  EXPECT_FALSE(connection.IsClosed());
  connection.Stop();
  connection.Stop();
  EXPECT_TRUE(connection.IsClosed());
  DrainUntilClosed(connection);
  connection.HandleIdleTimeout();
  EXPECT_TRUE(connection.CanDestroy());
}

TEST_F(ConnectionLifecycle, RetiresAConnectionWhenThePeerStopsReading)
{
  ASSERT_EQ(shutdown(peer_.fd(), SHUT_RD), 0);
  ASSERT_EQ(send(peer_.fd(), "request", 7, MSG_NOSIGNAL), 7);
  EchoConnection connection(&loop_, server_.Release());
  EXPECT_FALSE(connection.IsClosed());
  DrainUntilClosed(connection);
  EXPECT_TRUE(connection.IsClosed());
  EXPECT_EQ(send(peer_.fd(), "more", 4, MSG_NOSIGNAL), -1);
}
} // namespace
