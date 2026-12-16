#include "net/Config.hpp"
#include "net/EventLoop.hpp"
#include "net/Runtime.hpp"
#include "net/TcpConnection.hpp"
#include "net/TcpServer.hpp"
#include "net/src/ServerAcceptor.hpp"
#include "net/src/common/Socket.hpp"
#include "net/src/common/TcpServerBase.hpp"
#include "support/syscall_fault.hpp"
#if CHAT_NET_PROACTOR
#include "net/src/Backend.hpp"
#include "net/src/proactor/Acceptor.hpp"
#include "net/src/proactor/Uring.hpp"
#endif

#include <gtest/gtest.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <future>
#include <iterator>
#include <poll.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <thread>
#include <vector>

#if CHAT_NET_PROACTOR
namespace
{
thread_local unsigned *held_submissions = nullptr;

class HoldSubmissions
{
public:
  explicit HoldSubmissions(unsigned &attempts) : previous_(held_submissions) { held_submissions = &attempts; }
  ~HoldSubmissions() { held_submissions = previous_; }
  HoldSubmissions(const HoldSubmissions &) = delete;
  HoldSubmissions &operator=(const HoldSubmissions &) = delete;

private:
  unsigned *const previous_;
};
}

extern "C" int __real_io_uring_submit(io_uring *ring);

extern "C" int __wrap_io_uring_submit(io_uring *ring)
{
  if (!held_submissions)
    return __real_io_uring_submit(ring);
  ++*held_submissions;
  return 0;
}
#endif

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

class PausingConnection final : public TcpConnection
{
public:
  PausingConnection(EventLoop &loop, int descriptor, int peer)
      : TcpConnection(&loop, descriptor), loop_(loop), peer_(peer) {}

  std::string received;

private:
  void HandleBusiness() override
  {
    if (!in_.readableBytes())
      return;
    received.append(in_.peek(), in_.readableBytes());
    in_.retrieveAll();
    if (received == "A")
    {
      PauseBusiness();
      EXPECT_EQ(send(peer_, "B", 1, MSG_NOSIGNAL), 1);
      loop_.timerQueue().AddTimer(NowMs() + 10, [this] {
        EXPECT_EQ(received, "A");
        ContinueHandling();
      });
      return;
    }
    Close();
  }

  EventLoop &loop_;
  int peer_;
};

class BoundedInputConnection final : public TcpConnection
{
public:
  BoundedInputConnection(EventLoop &loop, int descriptor) : TcpConnection(&loop, descriptor), loop_(loop) {}
  std::string received;
  bool reached_high_water = false;

private:
  void HandleBusiness() override
  {
    if (reading_paused_ && !reached_high_water)
    {
      reached_high_water = true;
      EXPECT_EQ(in_.readableBytes(), in_.maxBytes());
      loop_.timerQueue().AddTimer(NowMs(), [this] {
        EXPECT_EQ(in_.readableBytes(), in_.maxBytes());
        may_consume_ = true;
        ContinueHandling();
      });
    }
    if (!may_consume_ && !closing_)
      return;
    if (in_.readableBytes())
      received.append(in_.peek(), in_.readableBytes());
    in_.retrieveAll();
  }

  EventLoop &loop_;
  bool may_consume_ = false;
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

TEST_F(ConnectionLifecycle, WaitsUntilBusinessResumesBeforeReadingTheNextByte)
{
  ASSERT_EQ(send(peer_.fd(), "A", 1, MSG_NOSIGNAL), 1);
  PausingConnection connection(loop_, server_.Release(), peer_.fd());
  DrainUntilClosed(connection);
  EXPECT_EQ(connection.received, "AB");
}

TEST_F(ConnectionLifecycle, ResumesReadingAfterTheInputBufferFills)
{
  auto payload = std::string(Buffer::kDefaultMaxBytes, 'x') + "tail";
  ASSERT_EQ(send(peer_.fd(), payload.data(), payload.size(), MSG_NOSIGNAL),
            static_cast<ssize_t>(payload.size()));
  ASSERT_EQ(shutdown(peer_.fd(), SHUT_WR), 0);
  BoundedInputConnection connection(loop_, server_.Release());
  DrainUntilClosed(connection);
  EXPECT_TRUE(connection.reached_high_water);
  EXPECT_TRUE(connection.received == payload) << "Received " << connection.received.size() << " bytes";
}

TEST(EventLoopIntegration, DefersOutsideWorkAndExecutesNestedWorkInline)
{
  EventLoop loop;
  ASSERT_TRUE(loop.Init());
  EXPECT_FALSE(loop.IsInLoopThread());
  std::vector<int> order;
  ASSERT_TRUE(loop.RunInLoop([&] {
    EXPECT_TRUE(loop.IsInLoopThread());
    order.push_back(1);
    EXPECT_TRUE(loop.RunInLoop([&] { order.push_back(2); }));
    order.push_back(3);
    loop.Quit();
  }));
  EXPECT_TRUE(order.empty());
  loop.timerQueue().AddTimer(NowMs() + 2000, [&] { loop.Quit(); });
  loop.Loop();
  EXPECT_EQ(order, (std::vector<int>{1, 2, 3}));
  EXPECT_FALSE(loop.IsInLoopThread());
  EXPECT_FALSE(loop.RunInLoop([&] { ADD_FAILURE() << "The stopped loop accepted work"; }));
}

class TcpServerIntegration : public testing::Test
{
protected:
  void SetUp() override
  {
    reservation = Socket(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    ASSERT_GE(reservation.fd(), 0);
    const int reuse = 1;
    ASSERT_EQ(setsockopt(reservation.fd(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)), 0);
    ASSERT_EQ(setsockopt(reservation.fd(), SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof(reuse)), 0);
    const InetAddress initial(0, "127.0.0.1");
    ASSERT_EQ(bind(reservation.fd(), initial.GetSockAddrPtr(), initial.GetSockLen()), 0);
    sockaddr_in local{};
    socklen_t length = sizeof(local);
    ASSERT_EQ(getsockname(reservation.fd(), reinterpret_cast<sockaddr *>(&local), &length), 0);
    endpoint = InetAddress(local);
  }

  Socket reservation;
  InetAddress endpoint;
};

TEST_F(TcpServerIntegration, RunsItsMainLoopAndDispatchesConnectionsOnAWorker)
{
  bool dispatched = false;
  TcpServer server(endpoint, [&](EventLoop *worker, int descriptor) -> std::unique_ptr<TcpConnection> {
    const Socket connection(descriptor);
    dispatched = worker != &server.mainLoop() && worker->IsInLoopThread();
    server.mainLoop().Quit();
    return nullptr;
  });
  ASSERT_TRUE(server.Init(1));
  ASSERT_EQ(server.ioThreadCount(), 1u);
  const auto peer = Socket::CreateConnect(endpoint);
  ASSERT_GE(peer.fd(), 0);
  server.mainLoop().timerQueue().AddTimer(NowMs() + 2000, [&] { server.mainLoop().Quit(); });
  server.Loop();
  EXPECT_TRUE(dispatched);
  pollfd readable{peer.fd(), POLLIN, 0};
  ASSERT_EQ(poll(&readable, 1, 1000), 1);
  char byte;
  EXPECT_EQ(recv(peer.fd(), &byte, 1, 0), 0);
}

TEST_F(TcpServerIntegration, ShutsDownIoBeforePropagatingAMainLoopException)
{
  std::atomic<bool> stopped{false};
  TcpServer server(endpoint, [&](EventLoop *worker, int descriptor) -> std::unique_ptr<TcpConnection> {
    const Socket connection(descriptor);
    worker->SetShutdownCallback([&] { stopped.store(true); });
    server.mainLoop().QueueInLoop([] { throw std::runtime_error("main loop failed"); });
    return nullptr;
  });
  ASSERT_TRUE(server.Init(1));
  const auto peer = Socket::CreateConnect(endpoint);
  ASSERT_GE(peer.fd(), 0);
  server.mainLoop().timerQueue().AddTimer(NowMs() + 2000, [&] { server.mainLoop().Quit(); });
  auto loop = std::async(std::launch::async, [&] { server.Loop(); });
  EXPECT_THROW(loop.get(), std::runtime_error);
  EXPECT_TRUE(stopped.load());
}

TEST_F(TcpServerIntegration, UsesTheHardwareThreadCountWhenNoWorkerCountIsConfigured)
{
  TcpServer server(endpoint, [](EventLoop *loop, int descriptor) {
    return std::make_unique<EchoConnection>(loop, descriptor);
  });
  ASSERT_TRUE(server.Init());
  EXPECT_EQ(server.ioThreadCount(), std::max(1u, std::thread::hardware_concurrency()));
}

TEST_F(TcpServerIntegration, MaintainsAnActiveConnectionWhenTheWorkerRejectsAnotherAtCapacity)
{
  TcpServerBase<EventLoop, TcpConnection, net::detail::ServerAcceptor, 1> server(
      endpoint, [](EventLoop *loop, int descriptor) { return std::make_unique<EchoConnection>(loop, descriptor); });
  ASSERT_TRUE(server.Init(1));
  const auto first = Socket::CreateConnect(endpoint);
  const auto second = Socket::CreateConnect(endpoint);
  ASSERT_GE(first.fd(), 0);
  ASSERT_GE(second.fd(), 0);

  std::thread run([&] { server.LoopForever(); });
  pollfd rejected{second.fd(), POLLIN, 0};
  char echoed = '\0', unexpected = '\0';
  const auto second_read = poll(&rejected, 1, 2000) == 1 ? recv(second.fd(), &unexpected, 1, MSG_DONTWAIT) : -1;
  EXPECT_EQ(send(first.fd(), "x", 1, MSG_NOSIGNAL), 1);
  pollfd accepted{first.fd(), POLLIN, 0};
  const auto first_read = poll(&accepted, 1, 2000) == 1 ? recv(first.fd(), &echoed, 1, MSG_DONTWAIT) : -1;
  server.mainLoop().Quit();
  run.join();

  EXPECT_EQ(second_read, 0);
  EXPECT_EQ(first_read, 1);
  EXPECT_EQ(echoed, 'x');
}

std::ptrdiff_t OpenDescriptorCount()
{
  return std::distance(std::filesystem::directory_iterator("/proc/self/fd"),
                       std::filesystem::directory_iterator());
}

TEST(LoopStartupDeathTest, ReleasesTheKernelResourcesWhenWakeupDescriptorCreationFails)
{
  EXPECT_EXIT({
    {
      EventLoop ready;
      if (!ready.Init()) std::_Exit(2);
    }
    if (!chat::test::DenySyscall(__NR_eventfd2)) std::_Exit(2);
    if (eventfd(0, EFD_CLOEXEC) != -1 || errno != EPERM) std::_Exit(2);

    const auto before = OpenDescriptorCount();
    bool initialized;
    {
      EventLoop unavailable;
      initialized = unavailable.Init();
    }
    std::exit(!initialized && OpenDescriptorCount() == before ? 0 : 1);
  }, ::testing::ExitedWithCode(0), "");
}

TEST(LoopStartupDeathTest, ReleasesTheListenerAndPreparedWorkerWhenAnotherWorkerCannotStart)
{
  EXPECT_EXIT({
    const auto before = OpenDescriptorCount();
    std::ptrdiff_t descriptors_per_loop = 0;
    {
      EventLoop sample;
      if (!sample.Init()) std::_Exit(2);
      descriptors_per_loop = OpenDescriptorCount() - before;
    }
    if (descriptors_per_loop < 2 || OpenDescriptorCount() != before) std::_Exit(2);

    struct rlimit original{};
    if (getrlimit(RLIMIT_NOFILE, &original) != 0) std::_Exit(2);
    auto restricted = original;
    {
      // Leave exactly one descriptor missing for a listener and three loops.
      std::vector<Socket> available;
      for (std::ptrdiff_t i = 0; i < 3 * descriptors_per_loop; ++i)
      {
        available.emplace_back(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
        if (available.back().fd() < 0) std::_Exit(2);
      }
      restricted.rlim_cur = static_cast<rlim_t>(available.back().fd()) + 1;
    }
    if (setrlimit(RLIMIT_NOFILE, &restricted) != 0) std::_Exit(2);
    bool failed_after_first_worker;
    {
      TcpServer server(0, [](EventLoop *, int) { return nullptr; });
      failed_after_first_worker = !server.Init(2) && server.ioThreadCount() == 1;
    }
    if (setrlimit(RLIMIT_NOFILE, &original) != 0) std::_Exit(2);
    const bool released = OpenDescriptorCount() == before;
    bool recovered;
    {
      TcpServer server(0, [](EventLoop *, int) { return nullptr; });
      recovered = server.Init(2) && server.ioThreadCount() == 2;
    }
    std::exit(failed_after_first_worker && released && recovered && OpenDescriptorCount() == before ? 0 : 1);
  }, ::testing::ExitedWithCode(0), "");
}

#if CHAT_NET_PROACTOR
constexpr std::size_t kDataOperations = 4096;

bool FillDataOperations(net::proactor::Uring &ring, int descriptor, std::size_t occupied, bool extra_control)
{
  const auto poll_readable = [descriptor](io_uring_sqe *entry, net::proactor::Operation &) {
    io_uring_prep_poll_add(entry, descriptor, POLLIN);
  };
  const auto complete = [](int, net::proactor::Operation &) {};
  for (std::size_t i = occupied; i < kDataOperations; ++i)
    if (!ring.Submit(poll_readable, complete))
      return false;
  return !extra_control || ring.Submit(poll_readable, complete, 0, true) != 0;
}

TEST_F(TcpServerIntegration, ReleasesTheListenerAndWorkerWhenAcceptCannotBeSubmitted)
{
  class SaturatedAcceptor
  {
  public:
    bool Init(EventLoop *loop, int fd, std::function<void(int, const InetAddress &)> callback)
    {
      int descriptors[2];
      if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, descriptors) != 0)
        throw std::runtime_error("could not create the accept submission fixture");
      pending_ = Socket(descriptors[0]);
      peer_ = Socket(descriptors[1]);
      if (!FillDataOperations(net::detail::Access::Loop(*loop).ring(), pending_.fd(), 1, false))
        throw std::runtime_error("could not fill the accept submission fixture");
      return acceptor_.Init(loop, fd, std::move(callback));
    }
    void Stop() { acceptor_.Stop(); }

  private:
    Socket pending_, peer_;
    net::detail::ServerAcceptor acceptor_;
  };

  const auto before = OpenDescriptorCount();
  {
    TcpServerBase<EventLoop, TcpConnection, SaturatedAcceptor> server(
        endpoint, [](EventLoop *, int descriptor) -> std::unique_ptr<TcpConnection> {
          const Socket connection(descriptor);
          ADD_FAILURE() << "The acceptor should not dispatch a connection";
          return nullptr;
        });
    EXPECT_FALSE(server.Init(1));
    EXPECT_EQ(server.ioThreadCount(), 1u);
  }
  EXPECT_EQ(OpenDescriptorCount(), before);

  TcpServer recovered(endpoint, [](EventLoop *, int descriptor) -> std::unique_ptr<TcpConnection> {
    const Socket connection(descriptor);
    return nullptr;
  });
  EXPECT_TRUE(recovered.Init(1));
}

TEST_F(ConnectionLifecycle, RetiresAConnectionWhenNoReceiveCanBeSubmitted)
{
  ASSERT_TRUE(FillDataOperations(net::detail::Access::Loop(loop_).ring(), peer_.fd(), 1, false));
  EchoConnection connection(&loop_, server_.Release());
  EXPECT_TRUE(connection.IsClosed());
  EXPECT_TRUE(connection.CanDestroy());
  connection.Stop();
  DrainUntilClosed(connection);
  char byte;
  EXPECT_EQ(recv(peer_.fd(), &byte, 1, 0), 0);
}

TEST_F(ConnectionLifecycle, RetiresAConnectionWhenNoSendCanBeSubmitted)
{
  // One control operation keeps the data slots exhausted after the receive completes.
  int descriptors[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, descriptors), 0);
  const Socket pending(descriptors[0]), peer(descriptors[1]);
  EchoConnection connection(&loop_, server_.Release());
  EXPECT_TRUE(FillDataOperations(net::detail::Access::Loop(loop_).ring(), pending.fd(), 2, true));
  EXPECT_EQ(send(peer_.fd(), "request", 7, MSG_NOSIGNAL), 7);
  DrainUntilClosed(connection);
  char byte;
  EXPECT_EQ(recv(peer_.fd(), &byte, 1, 0), 0);
}

TEST(AcceptorDeathTest, AcceptsAWaitingPeerAfterDescriptorCapacityReturns)
{
  EXPECT_EXIT({
    auto listener = Socket::CreateListen(InetAddress(0, "127.0.0.1"));
    if (listener.fd() < 0) std::_Exit(2);
    sockaddr_in local{};
    socklen_t length = sizeof(local);
    if (getsockname(listener.fd(), reinterpret_cast<sockaddr *>(&local), &length) != 0) std::_Exit(2);
    auto peer = Socket::CreateConnect(InetAddress(local));
    if (peer.fd() < 0) std::_Exit(2);

    net::proactor::Acceptor acceptor;
    net::proactor::UringLoop loop;
    if (!loop.Init()) std::_Exit(2);
    bool accepted = false;
    loop.SetShutdownCallback([&] { acceptor.Stop(); });
    struct rlimit original{};
    if (getrlimit(RLIMIT_NOFILE, &original) != 0) std::_Exit(2);
    auto exhausted = original;
    exhausted.rlim_cur = 0;
    if (setrlimit(RLIMIT_NOFILE, &exhausted) != 0) std::_Exit(2);

    if (!acceptor.Init(&loop, listener.fd(), [&](int fd, const InetAddress &address) {
          const Socket client(fd);
          accepted = address.GetIp() == "127.0.0.1";
          loop.Quit();
        })) std::_Exit(2);
    const auto deadline = NowMs() + 2000;
    while (!accepted && !loop.timerQueue().NextDeadline() && NowMs() < deadline)
      loop.ring().Wait(50);
    const bool deferred = !accepted && loop.timerQueue().NextDeadline().has_value();
    if (setrlimit(RLIMIT_NOFILE, &original) != 0) std::_Exit(2);
    loop.timerQueue().AddTimer(NowMs() + 3000, [&] { loop.Quit(); });
    loop.Loop();
    std::exit(deferred && accepted ? 0 : 1);
  }, ::testing::ExitedWithCode(0), "");
}

TEST(AcceptorIntegration, RetriesAcceptWhenDataOperationsReachCapacity)
{
  const auto listener = Socket::CreateListen(InetAddress(0, "127.0.0.1"));
  ASSERT_GE(listener.fd(), 0);
  sockaddr_in local{};
  socklen_t length = sizeof(local);
  ASSERT_EQ(getsockname(listener.fd(), reinterpret_cast<sockaddr *>(&local), &length), 0);
  const InetAddress endpoint(local);
  const auto first = Socket::CreateConnect(endpoint);
  const auto waiting = Socket::CreateConnect(endpoint);
  ASSERT_GE(first.fd(), 0);
  ASSERT_GE(waiting.fd(), 0);

  int descriptors[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, descriptors), 0);
  const Socket pending(descriptors[0]), trigger(descriptors[1]);
  net::proactor::Acceptor acceptor;
  net::proactor::UringLoop loop;
  ASSERT_TRUE(loop.Init());
  loop.SetShutdownCallback([&] { acceptor.Stop(); });
  std::size_t accepted = 0;
  ASSERT_TRUE(acceptor.Init(&loop, listener.fd(), [&](int fd, const InetAddress &peer) {
    const Socket connection(fd);
    EXPECT_EQ(peer.GetIp(), "127.0.0.1");
    if (++accepted == 1)
    {
      // The wakeup is the sole outstanding operation after accepting the first peer.
      EXPECT_TRUE(FillDataOperations(loop.ring(), pending.fd(), 1, false));
      EXPECT_EQ(send(trigger.fd(), "x", 1, MSG_NOSIGNAL), 1);
    }
    else
      loop.Quit();
  }));

  const auto deadline = NowMs() + 2000;
  while (!accepted && NowMs() < deadline)
    loop.ring().Wait(50);
  EXPECT_EQ(accepted, 1u);
  EXPECT_TRUE(loop.timerQueue().NextDeadline());

  loop.timerQueue().AddTimer(NowMs() + 3000, [&] { loop.Quit(); });
  loop.Loop();
  EXPECT_EQ(accepted, 2u);
}

TEST(UringFaultDeathTest, ReportsKernelFailuresForSubmissionAndWaiting)
{
  EXPECT_EXIT({
    net::proactor::Uring submit_ring;
    net::proactor::Uring wait_ring;
    if (!submit_ring.Init() || !wait_ring.Init()) std::_Exit(2);
    if (!chat::test::DenySyscall(__NR_io_uring_enter)) std::_Exit(2);
    if (!submit_ring.Submit([](io_uring_sqe *entry, net::proactor::Operation &) {
          io_uring_prep_nop(entry);
        }, {})) std::_Exit(2);

    bool submit_failed = false;
    bool wait_failed = false;
    try { submit_ring.Flush(); }
    catch (const std::runtime_error &error)
    {
      submit_failed = std::string_view(error.what()).rfind("io_uring_submit:", 0) == 0;
    }
    try { wait_ring.Wait(50); }
    catch (const std::runtime_error &error)
    {
      wait_failed = std::string_view(error.what()).rfind("io_uring_wait:", 0) == 0;
    }
    std::exit(submit_failed && wait_failed ? 0 : 1);
  }, ::testing::ExitedWithCode(0), "");
}

TEST(UringCapacity, ReservesRoomForCancellationWhenTheIoLimitIsReached)
{
  int descriptors[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, descriptors), 0);
  Socket socket(descriptors[0]), peer(descriptors[1]);
  std::size_t completed = 0;
  std::size_t cancelled = 0;
  net::proactor::Uring ring;
  ASSERT_TRUE(ring.Init());
  const auto poll_readable = [&](io_uring_sqe *entry, net::proactor::Operation &) {
    io_uring_prep_poll_add(entry, socket.fd(), POLLIN);
  };
  const auto receive = [&](int result, net::proactor::Operation &) {
    if (result == -ECANCELED)
      ++cancelled;
    else
    {
      EXPECT_GT(result, 0);
      EXPECT_NE(result & POLLIN, 0);
      ++completed;
    }
  };

  const auto first = ring.Submit(poll_readable, receive);
  ASSERT_NE(first, 0u);
  for (std::size_t i = 1; i < kDataOperations; ++i)
    ASSERT_NE(ring.Submit(poll_readable, receive), 0u) << i;
  EXPECT_EQ(ring.Submit(poll_readable, receive), 0u);

  ASSERT_NO_THROW(ring.Cancel(first));
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!cancelled && std::chrono::steady_clock::now() < deadline)
    ring.Wait(50);
  ASSERT_EQ(cancelled, 1u);
  EXPECT_EQ(completed, 0u);
  EXPECT_NE(ring.Submit(poll_readable, receive), 0u);
  ASSERT_EQ(send(peer.fd(), "x", 1, MSG_NOSIGNAL), 1);

  deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!ring.empty() && std::chrono::steady_clock::now() < deadline)
    ring.Wait(50);
  EXPECT_TRUE(ring.empty());
  EXPECT_EQ(cancelled, 1u);
  EXPECT_EQ(completed, kDataOperations);
}

TEST(UringCapacity, CancelsEveryPendingPollAtTheDataLimit)
{
  int descriptors[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, descriptors), 0);
  const Socket receiver(descriptors[0]), quiet_peer(descriptors[1]);
  net::proactor::Uring ring;
  ASSERT_TRUE(ring.Init());
  std::size_t cancelled = 0;
  for (std::size_t i = 0; i < kDataOperations; ++i)
  {
    const auto operation = ring.Submit([&](io_uring_sqe *entry, net::proactor::Operation &) {
      io_uring_prep_poll_add(entry, receiver.fd(), POLLIN);
    }, [&](int result, net::proactor::Operation &) {
      EXPECT_EQ(result, -ECANCELED);
      ++cancelled;
    });
    ASSERT_NE(operation, 0u) << i;
  }

  ASSERT_NO_THROW(ring.CancelAll());
  EXPECT_TRUE(ring.empty());
  EXPECT_EQ(cancelled, kDataOperations);
}

TEST(UringCapacity, ReportsUnavailableSubmissionSlotsAndRecoversAfterAFlush)
{
  int descriptors[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, descriptors), 0);
  const Socket receiver(descriptors[0]), trigger(descriptors[1]);
  net::proactor::Uring ring;
  ASSERT_TRUE(ring.Init());
  const auto poll_readable = [&](io_uring_sqe *entry, net::proactor::Operation &) {
    io_uring_prep_poll_add(entry, receiver.fd(), POLLIN);
  };
  std::size_t completed = 0;
  const auto receive = [&](int result, net::proactor::Operation &) {
    EXPECT_GT(result, 0);
    EXPECT_NE(result & POLLIN, 0);
    ++completed;
  };

  unsigned blocked_flushes = 0;
  const auto first = ring.Submit(poll_readable, receive);
  ASSERT_NE(first, 0u);
  std::size_t submitted = 1;
  {
    const HoldSubmissions blocked(blocked_flushes);
    while (submitted < kDataOperations && ring.Submit(poll_readable, receive))
      ++submitted;
    EXPECT_LT(submitted, kDataOperations);
    EXPECT_EQ(blocked_flushes, 1u);
    EXPECT_THROW(ring.Cancel(first), std::runtime_error);
    EXPECT_EQ(blocked_flushes, 2u);
  }

  ASSERT_NO_THROW(ring.Flush());
  ASSERT_EQ(send(trigger.fd(), "x", 1, MSG_NOSIGNAL), 1);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (!ring.empty() && std::chrono::steady_clock::now() < deadline)
    ring.Wait(50);
  EXPECT_TRUE(ring.empty());
  EXPECT_EQ(completed, submitted);
}
#endif
} // namespace
