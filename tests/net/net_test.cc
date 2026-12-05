#include "net/Buffer.hpp"
#include "net/InetAddress.hpp"
#include "net/Runtime.hpp"
#include "net/TcpServer.hpp"
#include "net/TimerQueue.hpp"
#include "net/src/common/Codec.hpp"
#include "net/src/common/LoopBase.hpp"
#include "net/src/common/LoopThreadPool.hpp"
#include "net/src/common/Socket.hpp"

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <climits>
#include <cstddef>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <mutex>
#include <poll.h>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <vector>

namespace
{
bool DenySocketSyscall(unsigned int number, int fcntl_command = -1)
{
  // Restrict only the child and leave gcov's descriptor locks available on exit.
  sock_filter instructions[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, number, 0, 3),
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, args[1])),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, static_cast<unsigned int>(fcntl_command), 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  if (fcntl_command < 0)
    instructions[3] = BPF_STMT(BPF_JMP | BPF_JA, 0);
  sock_fprog program{static_cast<unsigned short>(sizeof(instructions) / sizeof(instructions[0])), instructions};
  return prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 &&
         prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0;
}

TEST(SocketDeathTest, ReturnsInvalidSocketsWhenTheProcessCannotAllocateDescriptors)
{
  EXPECT_EXIT({
    const InetAddress loopback(0, "127.0.0.1");
    if (!loopback.IsValid()) std::_Exit(2);
    struct rlimit original{};
    if (getrlimit(RLIMIT_NOFILE, &original) != 0) std::_Exit(2);
    auto exhausted = original;
    exhausted.rlim_cur = 0;
    if (setrlimit(RLIMIT_NOFILE, &exhausted) != 0) std::_Exit(2);

    bool connected = true;
    const auto listener = Socket::CreateListen(loopback);
    const auto blocking = Socket::CreateConnect(loopback);
    const auto nonblocking = Socket::CreateNonBlockingConnect(loopback, connected);
    const bool rejected = listener.fd() < 0 && blocking.fd() < 0 && nonblocking.fd() < 0 && !connected;
    if (setrlimit(RLIMIT_NOFILE, &original) != 0) std::_Exit(2);
    std::exit(rejected ? 0 : 1);
  }, ::testing::ExitedWithCode(0), "socket:");
}

TEST(SocketDeathTest, KeepsWorkingWhenTheReuseOptionsAreUnavailable)
{
  EXPECT_EXIT({
    const InetAddress loopback(0, "127.0.0.1");
    if (!loopback.IsValid() || !DenySocketSyscall(__NR_setsockopt)) std::_Exit(2);
    const auto listener = Socket::CreateListen(loopback);
    int accepting = 0;
    socklen_t length = sizeof(accepting);
    const bool listening = listener.fd() >= 0 &&
        getsockopt(listener.fd(), SOL_SOCKET, SO_ACCEPTCONN, &accepting, &length) == 0 && accepting == 1;
    std::exit(listening ? 0 : 1);
  }, ::testing::ExitedWithCode(0), "SO_REUSEADDR(.|\n)*SO_REUSEPORT");
}

TEST(SocketDeathTest, ReleasesTheDescriptorWhenNonblockingSetupFails)
{
  EXPECT_EXIT({
    const InetAddress loopback(0, "127.0.0.1");
    Socket probe(socket(AF_INET, SOCK_STREAM, 0));
    const int available = probe.fd();
    if (!loopback.IsValid() || available < 0 || !DenySocketSyscall(__NR_fcntl, F_SETFL)) std::_Exit(2);
    probe.Close();
    bool connected = true;
    const auto listener = Socket::CreateListen(loopback);
    const auto client = Socket::CreateNonBlockingConnect(loopback, connected);
    probe = Socket(socket(AF_INET, SOCK_STREAM, 0));
    const bool released = listener.fd() < 0 && client.fd() < 0 && !connected && probe.fd() == available;
    std::exit(released ? 0 : 1);
  }, ::testing::ExitedWithCode(0), "fcntl F_SETFL O_NONBLOCK");
}

TEST(SocketDeathTest, ReleasesTheDescriptorWhenListenFails)
{
  EXPECT_EXIT({
    const InetAddress loopback(0, "127.0.0.1");
    Socket probe(socket(AF_INET, SOCK_STREAM, 0));
    const int available = probe.fd();
    if (!loopback.IsValid() || available < 0 || !DenySocketSyscall(__NR_listen)) std::_Exit(2);
    probe.Close();
    const auto listener = Socket::CreateListen(loopback);
    probe = Socket(socket(AF_INET, SOCK_STREAM, 0));
    std::exit(listener.fd() < 0 && probe.fd() == available ? 0 : 1);
  }, ::testing::ExitedWithCode(0), "listen:");
}

TEST(SocketDeathTest, RejectsImmediateNonblockingConnectErrors)
{
  EXPECT_EXIT({
    const InetAddress loopback(0, "127.0.0.1");
    if (!loopback.IsValid() || !DenySocketSyscall(__NR_connect)) std::_Exit(2);
    bool connected = true;
    const auto client = Socket::CreateNonBlockingConnect(loopback, connected);
    std::exit(client.fd() < 0 && !connected ? 0 : 1);
  }, ::testing::ExitedWithCode(0), "connect:");
}

TEST(SocketTest, ReportsFailuresReadingAndSettingDescriptorFlags)
{
  Socket invalid;
  EXPECT_EQ(invalid.SetNonBlocking(), -1);

  Socket path(open("/dev/null", O_PATH | O_CLOEXEC));
  ASSERT_GE(path.fd(), 0);
  ASSERT_GE(fcntl(path.fd(), F_GETFL), 0);
  EXPECT_EQ(path.SetNonBlocking(), -1);
}

TEST(SocketTest, MoveAssignmentClosesTheOldDescriptorAndTransfersOwnership)
{
  int pair[2];
  ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), 0);
  Socket target(pair[0]), source(pair[1]);
  target = std::move(source);
  EXPECT_EQ(source.fd(), -1);
  EXPECT_EQ(target.fd(), pair[1]);
  EXPECT_EQ(fcntl(pair[0], F_GETFD), -1);
  EXPECT_GE(fcntl(target.fd(), F_GETFD), 0);
}

TEST(SocketTest, EstablishesBlockingAndNonblockingLoopbackConnections)
{
  auto listener = Socket::CreateListen(InetAddress(0, "127.0.0.1"));
  ASSERT_GE(listener.fd(), 0);
  sockaddr_in bound{};
  socklen_t length = sizeof(bound);
  ASSERT_EQ(getsockname(listener.fd(), reinterpret_cast<sockaddr *>(&bound), &length), 0);
  InetAddress endpoint(bound);

  auto blocking = Socket::CreateConnect(endpoint);
  ASSERT_GE(blocking.fd(), 0);
  InetAddress first_peer;
  const auto first = listener.Accept(first_peer);
  ASSERT_GE(first.fd(), 0);

  bool connected = false;
  auto nonblocking = Socket::CreateNonBlockingConnect(endpoint, connected);
  ASSERT_GE(nonblocking.fd(), 0);
  if (!connected)
  {
    pollfd pending{nonblocking.fd(), POLLOUT, 0};
    ASSERT_EQ(poll(&pending, 1, 1000), 1);
    int status = -1;
    socklen_t size = sizeof(status);
    ASSERT_EQ(getsockopt(nonblocking.fd(), SOL_SOCKET, SO_ERROR, &status, &size), 0);
    ASSERT_EQ(status, 0);
  }
  InetAddress second_peer;
  const auto second = listener.Accept(second_peer);
  ASSERT_GE(second.fd(), 0);
}

TEST(SocketTest, ReportsInvalidAddressesAndRefusedConnections)
{
  const InetAddress invalid("malformed endpoint");
  bool connected = true;
  EXPECT_LT(Socket::CreateListen(invalid).fd(), 0);
  EXPECT_LT(Socket::CreateConnect(invalid).fd(), 0);
  EXPECT_LT(Socket::CreateNonBlockingConnect(invalid, connected).fd(), 0);
  EXPECT_FALSE(connected);

  Socket bound(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  ASSERT_GE(bound.fd(), 0);
  const InetAddress loopback(0, "127.0.0.1");
  ASSERT_TRUE(loopback.IsValid());
  ASSERT_EQ(bind(bound.fd(), loopback.GetSockAddrPtr(), loopback.GetSockLen()), 0);
  sockaddr_in address{};
  socklen_t length = sizeof(address);
  ASSERT_EQ(getsockname(bound.fd(), reinterpret_cast<sockaddr *>(&address), &length), 0);
  const InetAddress endpoint(address);
  EXPECT_LT(Socket::CreateConnect(endpoint).fd(), 0);
  connected = true;
  const auto pending = Socket::CreateNonBlockingConnect(endpoint, connected);
  EXPECT_FALSE(connected);
  if (pending.fd() >= 0)
  {
    pollfd completion{pending.fd(), POLLOUT, 0};
    ASSERT_EQ(poll(&completion, 1, 1000), 1);
    int status = 0;
    socklen_t size = sizeof(status);
    ASSERT_EQ(getsockopt(pending.fd(), SOL_SOCKET, SO_ERROR, &status, &size), 0);
    EXPECT_EQ(status, ECONNREFUSED);
  }
}

TEST(TcpServerTest, RejectsNegativeWorkerCountAndCannotListenOnAnOccupiedPort)
{
  const auto factory = [](EventLoop *, int) -> std::unique_ptr<TcpConnection> {
    ADD_FAILURE() << "A failed server must not dispatch a connection";
    return nullptr;
  };
  TcpServer invalid_workers(0, factory);
  EXPECT_FALSE(invalid_workers.Init(-1));
  EXPECT_EQ(invalid_workers.ioThreadCount(), 0u);

  Socket occupied(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  ASSERT_GE(occupied.fd(), 0);
  const InetAddress loopback(0, "127.0.0.1");
  ASSERT_TRUE(loopback.IsValid());
  ASSERT_EQ(bind(occupied.fd(), loopback.GetSockAddrPtr(), loopback.GetSockLen()), 0);
  sockaddr_in bound{};
  socklen_t length = sizeof(bound);
  ASSERT_EQ(getsockname(occupied.fd(), reinterpret_cast<sockaddr *>(&bound), &length), 0);
  TcpServer collision(InetAddress(bound), factory);
  EXPECT_FALSE(collision.Init(1));
  EXPECT_EQ(collision.ioThreadCount(), 0u);
}

std::string_view Readable(const Buffer &buffer)
{
  return buffer.peek() ? std::string_view(buffer.peek(), buffer.readableBytes()) : std::string_view{};
}

TEST(Buffer, FillsAnExactCapacityAndRejectsFurtherWritesWithoutConsumingData)
{
  Buffer buffer(4);
  EXPECT_EQ(buffer.maxBytes(), 4U);
  EXPECT_EQ(buffer.readableBytes(), 0U);
  EXPECT_EQ(buffer.writableBytes(), 0U);
  EXPECT_FALSE(buffer.overLimit());
  EXPECT_EQ(buffer.peek(), nullptr);
  EXPECT_EQ(buffer.prepareWrite(0), nullptr);
  EXPECT_TRUE(buffer.append(nullptr, 0));
  EXPECT_TRUE(buffer.append(std::string("a\0bc", 4)));
  EXPECT_TRUE(buffer.overLimit());
  EXPECT_FALSE(buffer.append("!", 1));
  EXPECT_EQ(buffer.prepareWrite(1), nullptr);
  EXPECT_EQ(Readable(buffer), std::string_view("a\0bc", 4));
  buffer.retrieve(2);
  EXPECT_FALSE(buffer.overLimit());
  EXPECT_EQ(Readable(buffer), "bc");
  buffer.retrieve(2);
  EXPECT_EQ(buffer.readableBytes(), 0U);
  EXPECT_EQ(buffer.peek(), nullptr);
  EXPECT_TRUE(buffer.append(std::string("rest")));
  buffer.retrieveAll();
  EXPECT_EQ(buffer.peek(), nullptr);
}

TEST(Buffer, ReusesConsumedSpaceWithoutChangingUnreadBytes)
{
  Buffer buffer(1024);
  ASSERT_TRUE(buffer.append(std::string(1022, 'a') + "bc"));
  buffer.retrieve(1022);
  ASSERT_TRUE(buffer.append("def", 3));
  EXPECT_EQ(Readable(buffer), "bcdef");
  EXPECT_EQ(buffer.writableBytes(), 1019U);
}

TEST(Buffer, ExpandsToFitAndCommitsOnlyTheActualWriteLength)
{
  Buffer buffer;
  ASSERT_TRUE(buffer.append(std::string(900, 'a')));
  char *write = buffer.prepareWrite(2000);
  ASSERT_NE(write, nullptr);
  std::memcpy(write, "end", 3);
  buffer.commitWrite(3);
  EXPECT_EQ(buffer.readableBytes(), 903U);
  buffer.retrieve(900);
  EXPECT_EQ(Readable(buffer), "end");

  Buffer first_large_write;
  EXPECT_TRUE(first_large_write.append(std::string(2048, 'z')));
  EXPECT_EQ(first_large_write.readableBytes(), 2048U);
  EXPECT_EQ(first_large_write.writableBytes(), 0U);
}

TEST(InetAddress, ParsesAndFormatsIpv4AndBracketedIpv6)
{
  InetAddress ipv4("127.0.0.1:65535");
  ASSERT_TRUE(ipv4.IsValid());
  EXPECT_TRUE(ipv4.IsIpv4());
  EXPECT_FALSE(ipv4.IsIpv6());
  EXPECT_EQ(ipv4.GetFamily(), AF_INET);
  EXPECT_EQ(ipv4.GetSockLen(), sizeof(sockaddr_in));
  EXPECT_EQ(ipv4.GetSockAddrPtr()->sa_family, AF_INET);
  EXPECT_EQ(ipv4.GetIpAndPort(), "127.0.0.1:65535");
  EXPECT_EQ(ipv4.GetIp(), "127.0.0.1");
  EXPECT_EQ(ipv4.GetPort(), 65535);
  ipv4.SetPort(9000);
  EXPECT_EQ(ipv4, InetAddress(9000, "127.0.0.1"));
  EXPECT_NE(ipv4, InetAddress(9000, "127.0.0.2"));
  EXPECT_NE(ipv4, InetAddress(9001, "127.0.0.1"));

  InetAddress ipv6("[::1]:80");
  ASSERT_TRUE(ipv6.IsValid());
  EXPECT_FALSE(ipv6.IsIpv4());
  EXPECT_TRUE(ipv6.IsIpv6());
  EXPECT_EQ(ipv6.GetFamily(), AF_INET6);
  EXPECT_EQ(ipv6.GetSockLen(), sizeof(sockaddr_in6));
  EXPECT_EQ(ipv6.GetIpAndPort(), "[::1]:80");
  EXPECT_EQ(ipv6.GetIp(), "::1");
  ipv6.SetPort(9000);
  EXPECT_EQ(ipv6, InetAddress(9000, "0:0:0:0:0:0:0:1"));
  EXPECT_NE(ipv6, InetAddress(9000, "::2"));
  EXPECT_NE(ipv6, ipv4);
  std::ostringstream out;
  out << ipv6;
  EXPECT_EQ(out.str(), "[::1]:9000");
}

TEST(InetAddress, AcceptsNativeSocketAddressesAndASeparateEphemeralPort)
{
  sockaddr_in v4{};
  v4.sin_family = AF_INET;
  v4.sin_port = htons(123);
  v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  const InetAddress ipv4(v4);
  EXPECT_EQ(ipv4.GetSockAddrPtr()->sa_family, AF_INET);
  EXPECT_EQ(ipv4.GetIpAndPort(), "127.0.0.1:123");

  sockaddr_in6 v6{};
  v6.sin6_family = AF_INET6;
  v6.sin6_port = htons(456);
  v6.sin6_addr = in6addr_loopback;
  const InetAddress ipv6(v6);
  EXPECT_EQ(ipv6.GetIpAndPort(), "[::1]:456");

  InetAddress ephemeral(0, "127.0.0.1");
  EXPECT_TRUE(ephemeral.IsValid());
  EXPECT_EQ(ephemeral.GetPort(), 0);
  EXPECT_EQ(*ephemeral.GetSockLenPtr(), sizeof(sockaddr_storage));
}

TEST(InetAddress, RejectsMalformedEndpointsAndReportsAnUnresolvableAddress)
{
  for (const auto *endpoint : {"", "127.0.0.1", ":80", "127.0.0.1:", "127.0.0.1:0",
                               "127.0.0.1:65536", "127.0.0.1:http", "127.0.0.1:+80", "::1:80", "[::1",
                               "[::1]", "[::1]x:80", "[::1]:", "[?]:80"})
  {
    SCOPED_TRACE(endpoint);
    InetAddress invalid(endpoint);
    EXPECT_FALSE(invalid.IsValid());
    EXPECT_FALSE(invalid.IsIpv4());
    EXPECT_FALSE(invalid.IsIpv6());
    EXPECT_TRUE(invalid.GetIp().empty());
    EXPECT_EQ(invalid.GetPort(), 0);
    invalid.SetPort(99);
    EXPECT_EQ(invalid.GetPort(), 0);
    EXPECT_NE(invalid, InetAddress(std::string{}));
  }
}

TEST(TimerQueue, KeepsDeadlineOrderAndInsertionOrderAtTheSameDeadline)
{
  TimerQueue queue;
  std::vector<int> calls;
  EXPECT_EQ(queue.NextDeadline(), std::nullopt);
  EXPECT_EQ(queue.NextTimeoutMs(), -1);
  queue.RunExpired();
  queue.AddTimer(2, [&] { calls.push_back(3); });
  queue.AddTimer(1, [&] { calls.push_back(1); });
  queue.AddTimer(1, [&] { calls.push_back(2); });
  const auto future = NowMs() + 100000;
  queue.AddTimer(future, [&] { ADD_FAILURE() << "future timer ran"; });
  EXPECT_EQ(queue.NextDeadline(), 1U);
  EXPECT_EQ(queue.NextTimeoutMs(), 0);
  queue.RunExpired();
  EXPECT_EQ(calls, (std::vector<int>{1, 2, 3}));
  EXPECT_EQ(queue.NextDeadline(), future);
  EXPECT_GT(queue.NextTimeoutMs(), 0);
}

TEST(TimerQueue, NotifiesOnlyWhenTheEarliestDeadlineChanges)
{
  TimerQueue queue;
  int changes = 0;
  queue.SetChangedCallback([&] { ++changes; });
  const auto first = queue.AddTimer(1, [] {});
  const auto at_same_deadline = queue.AddTimer(1, [] {});
  const auto later = queue.AddTimer(2, [] {});
  const auto removed = queue.AddTimer(3, [] {});
  EXPECT_EQ(changes, 1);
  queue.Cancel(removed);
  queue.Cancel(removed);
  queue.Cancel(first);
  EXPECT_EQ(changes, 1);
  queue.Cancel(at_same_deadline);
  EXPECT_EQ(changes, 2);
  queue.Cancel(later);
  EXPECT_EQ(changes, 3);
}

TEST(TimerQueue, CancelsCallbacksAlreadyDueAndDefersNewCallbacksToTheNextRun)
{
  TimerQueue queue;
  TimerId cancelled = 0;
  int calls = 0;
  queue.AddTimer(0, [&]
  {
    queue.Cancel(cancelled);
    queue.AddTimer(0, [&] { ++calls; });
  });
  cancelled = queue.AddTimer(0, [] { ADD_FAILURE() << "cancelled timer ran"; });
  queue.RunExpired();
  EXPECT_EQ(calls, 0);
  queue.RunExpired();
  EXPECT_EQ(calls, 1);

  queue.AddTimer(NowMs() + static_cast<std::uint64_t>(INT_MAX) + 100000, [] {});
  EXPECT_EQ(queue.NextTimeoutMs(), INT_MAX);
}

TEST(TimerQueue, RetainsDeadlineOrderAfterCancellingATimerInsideTheQueue)
{
  TimerQueue queue;
  std::vector<int> calls;
  TimerId cancelled = 0;
  for (const int deadline : {1, 5, 2, 6, 7, 3, 4})
  {
    const auto id = queue.AddTimer(deadline, [&, deadline] { calls.push_back(deadline); });
    if (deadline == 7)
      cancelled = id;
  }
  queue.Cancel(cancelled);
  queue.RunExpired();
  EXPECT_EQ(calls, (std::vector<int>{1, 2, 3, 4, 5, 6}));
}

TEST(NetworkCodec, EncodesBigEndianAndRoundTripsAdjacentFields)
{
  std::string encoded;
  codec::AppendUint32(encoded, 0xfedcba98);
  EXPECT_EQ(encoded, std::string("\xfe\xdc\xba\x98", 4));
  EXPECT_EQ(codec::ReadUint32(encoded.data()), 0xfedcba98);

  std::string fields;
  codec::AppendField(fields, 0xa8, std::string("a\0b", 3));
  codec::AppendField(fields, 0x00, "");
  EXPECT_EQ(fields, std::string("\xa8\0\0\0\x03" "a\0b\0\0\0\0\0", 13));
  std::size_t position = 0;
  std::uint8_t type = 0;
  std::string value;
  ASSERT_TRUE(codec::ReadField(fields, position, type, value));
  EXPECT_EQ(type, 0xa8);
  EXPECT_EQ(value, std::string("a\0b", 3));
  ASSERT_TRUE(codec::ReadField(fields, position, type, value));
  EXPECT_EQ(type, 0);
  EXPECT_TRUE(value.empty());
  EXPECT_EQ(position, fields.size());
}

TEST(NetworkCodec, RejectsIncompleteFieldLengths)
{
  std::uint8_t type = 0;
  std::string value;
  std::size_t position = 5;
  EXPECT_FALSE(codec::ReadField("", position, type, value));
  position = 0;
  EXPECT_FALSE(codec::ReadField(std::string("\x01\0\0\0", 4), position, type, value));
  EXPECT_FALSE(codec::ReadField(std::string("\x01\0\0\0\x02" "x", 6), position, type, value));
}

class ManualLoop : public LoopBase<ManualLoop>
{
public:
  using LoopBase::EnterLoop;
  using LoopBase::FinishIteration;
  using LoopBase::FinishLoop;
  using LoopBase::Quitting;

  void Wakeup() { ++wakeups; }
  int wakeups = 0;
};

TEST(LoopTasks, RunsQueuedCallbacksBeforeTimersAndDefersRequeuedWork)
{
  ManualLoop loop, another;
  std::vector<int> calls;
  EXPECT_FALSE(loop.IsInLoopThread());
  EXPECT_TRUE(loop.RunInLoop([&] {
    calls.push_back(1);
    EXPECT_TRUE(loop.QueueInLoop([&] { calls.push_back(5); }));
  }));
  EXPECT_TRUE(calls.empty());
  loop.timerQueue().AddTimer(0, [&] { calls.push_back(2); });
  loop.SetEveryLoopCallback([&] { calls.push_back(3); });
  loop.SetShutdownCallback([&] { calls.push_back(6); });
  loop.EnterLoop();
  EXPECT_TRUE(loop.IsInLoopThread());
  EXPECT_FALSE(another.IsInLoopThread());
  loop.FinishIteration();
  EXPECT_EQ(calls, (std::vector<int>{1, 2, 3}));
  EXPECT_TRUE(loop.RunInLoop([&] { calls.push_back(4); }));
  EXPECT_EQ(calls, (std::vector<int>{1, 2, 3, 4}));
  loop.Quit();
  EXPECT_TRUE(loop.Quitting());
  EXPECT_FALSE(loop.QueueInLoop([] {}));
  loop.FinishLoop();
  EXPECT_FALSE(loop.IsInLoopThread());
  EXPECT_EQ(calls, (std::vector<int>{1, 2, 3, 4, 5, 6}));
  EXPECT_EQ(loop.wakeups, 3);
}

TEST(LoopTasks, RejectsQueueOverflowAndAcceptsNewWorkAfterDraining)
{
  ManualLoop loop;
  constexpr int capacity = 65535;
  int executed = 0;
  for (int index = 0; index < capacity; ++index)
    ASSERT_TRUE(loop.QueueInLoop([&] { ++executed; }));
  EXPECT_FALSE(loop.QueueInLoop([&] { ADD_FAILURE() << "queue accepted overflow"; }));
  EXPECT_EQ(loop.wakeups, capacity);
  loop.FinishIteration();
  EXPECT_EQ(executed, capacity);
  EXPECT_TRUE(loop.QueueInLoop([&] { ++executed; }));
  loop.FinishLoop();
  EXPECT_EQ(executed, capacity + 1);
}

class PoolLoop
{
public:
  bool Init() { return ++init_attempts != fail_on_attempt; }
  void Loop()
  {
    std::unique_lock<std::mutex> lock(mutex_);
    ran = true;
    changed_.wait(lock, [&] { return quitting_; });
  }
  void Quit()
  {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      quitting_ = true;
    }
    changed_.notify_one();
  }

  bool ran = false;
  static inline int init_attempts = 0;
  static inline int fail_on_attempt = 0;

private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool quitting_ = false;
};

TEST(LoopThreads, CyclesThroughPreparedLoopsAndJoinsEveryStartedWorker)
{
  PoolLoop::init_attempts = 0;
  PoolLoop::fail_on_attempt = 0;
  LoopThreadPool<PoolLoop> pool;
  EXPECT_EQ(pool.GetNextIndex(), SIZE_MAX);
  EXPECT_FALSE(pool.Prepare(0));
  ASSERT_TRUE(pool.Prepare(3));
  for (const auto expected : {0U, 1U, 2U, 0U})
    EXPECT_EQ(pool.GetNextIndex(), expected);
  pool.StartThreads();
  pool.Stop();
  ASSERT_EQ(pool.loops().size(), 3U);
  for (const auto *loop : pool.loops())
    EXPECT_TRUE(loop->ran);
}

TEST(LoopThreads, StopsPreparingWhenALoopCannotInitialize)
{
  PoolLoop::init_attempts = 0;
  PoolLoop::fail_on_attempt = 2;
  LoopThreadPool<PoolLoop> pool;
  EXPECT_FALSE(pool.Prepare(3));
  EXPECT_EQ(PoolLoop::init_attempts, 2);
  ASSERT_EQ(pool.loops().size(), 1U);
  EXPECT_FALSE(pool.loops().front()->ran);
}
} // namespace
