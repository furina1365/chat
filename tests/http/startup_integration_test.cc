#include "ServerConfig.hpp"
#include "common/BuildInfo.hpp"
#include "net/Config.hpp"
#include "../support/http_client.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <fcntl.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace
{
using namespace std::chrono_literals;
using Json = nlohmann::json;

const char *RequiredEnvironment(const char *key)
{
  if (const auto *value = std::getenv(key))
    return value;
  throw std::runtime_error(std::string("missing startup fixture variable ") + key);
}

class ReservedPort
{
public:
  explicit ReservedPort(bool ipv6 = false)
  {
    const int family = ipv6 ? AF_INET6 : AF_INET;
    fd_ = socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd_ < 0)
      throw std::system_error(errno, std::generic_category(), "reserve test socket");
    sockaddr_in v4{};
    v4.sin_family = AF_INET;
    v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sockaddr_in6 v6{};
    v6.sin6_family = AF_INET6;
    v6.sin6_addr = in6addr_loopback;
    auto *address = ipv6 ? reinterpret_cast<sockaddr *>(&v6) : reinterpret_cast<sockaddr *>(&v4);
    socklen_t length = ipv6 ? sizeof(v6) : sizeof(v4);
    if (bind(fd_, address, length) < 0 || getsockname(fd_, address, &length) < 0)
    {
      const int error = errno;
      close(fd_);
      throw std::system_error(error, std::generic_category(), "reserve test port");
    }
    port_ = ntohs(ipv6 ? v6.sin6_port : v4.sin_port);
  }

  ~ReservedPort() { close(fd_); }
  ReservedPort(const ReservedPort &) = delete;
  ReservedPort &operator=(const ReservedPort &) = delete;
  std::uint16_t port() const { return port_; }

private:
  int fd_ = -1;
  std::uint16_t port_ = 0;
};

#if CHAT_NET_PROACTOR
bool DenyIoUringSetup()
{
  sock_filter instructions[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_io_uring_setup, 0, 1),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  sock_fprog program{static_cast<unsigned short>(sizeof(instructions) / sizeof(instructions[0])), instructions};
  return prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 &&
         prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0;
}
#endif

class StartedProcess
{
public:
  StartedProcess(const std::filesystem::path &directory, const Json &config, bool deny_uring = false,
                 const char *option = nullptr)
      : output_(directory / "server-output.txt")
  {
    const auto *executable = RequiredEnvironment("CHAT_TEST_SERVER");
    std::ofstream file(directory / "config.json");
    file.exceptions(std::ios::failbit | std::ios::badbit);
    file << config.dump();
    file.close();

    const int log = open(output_.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (log < 0)
      throw std::system_error(errno, std::generic_category(), "open startup test log");
    pid_ = fork();
    if (pid_ == 0)
    {
      if (dup2(log, STDOUT_FILENO) < 0 || dup2(log, STDERR_FILENO) < 0 || chdir(directory.c_str()) < 0)
        _exit(125);
#if CHAT_NET_PROACTOR
      if (deny_uring && !DenyIoUringSetup())
        _exit(124);
#else
      (void)deny_uring;
#endif
      execl(executable, executable, option, nullptr);
      _exit(126);
    }
    const int error = errno;
    close(log);
    if (pid_ < 0)
      throw std::system_error(error, std::generic_category(), "fork startup test server");
  }

  ~StartedProcess()
  {
    if (pid_ <= 0)
      return;
    kill(pid_, SIGTERM);
    for (int attempt = 0; attempt < 20; ++attempt)
    {
      int status = 0;
      if (waitpid(pid_, &status, WNOHANG) == pid_)
        return;
      std::this_thread::sleep_for(20ms);
    }
    kill(pid_, SIGKILL);
    while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR)
    {}
  }

  StartedProcess(const StartedProcess &) = delete;
  StartedProcess &operator=(const StartedProcess &) = delete;

  std::optional<int> ExitCode()
  {
    if (pid_ <= 0)
      return exit_code_;
    int status = 0;
    const auto ready = waitpid(pid_, &status, WNOHANG);
    if (ready < 0 && errno != EINTR)
      throw std::system_error(errno, std::generic_category(), "wait for startup test server");
    if (ready == pid_)
    {
      pid_ = -1;
      exit_code_ = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
    return exit_code_;
  }

  std::optional<int> WaitForExit()
  {
    const auto end = std::chrono::steady_clock::now() + 6s;
    while (std::chrono::steady_clock::now() < end)
    {
      if (const auto code = ExitCode())
        return code;
      std::this_thread::sleep_for(20ms);
    }
    return std::nullopt;
  }

  std::string Output() const
  {
    std::ifstream log(output_);
    return {std::istreambuf_iterator<char>(log), {}};
  }

private:
  std::filesystem::path output_;
  pid_t pid_ = -1;
  std::optional<int> exit_code_;
};

std::string Url(const std::string &address, int port, const std::string &path)
{
  return "http://" + address + ":" + std::to_string(port) + path;
}

void WaitForHttp(StartedProcess &server, const std::string &url)
{
  const auto end = std::chrono::steady_clock::now() + 5s;
  while (!server.ExitCode() && std::chrono::steady_clock::now() < end)
  {
    try
    {
      chat::test::RequestUrl("GET", url, std::nullopt, {}, 400L);
      return;
    }
    catch (const std::runtime_error &)
    {
      std::this_thread::sleep_for(20ms);
    }
  }
  throw std::runtime_error("startup test received no HTTP response. " + server.Output());
}

std::vector<std::string> ListeningAddresses(std::uint16_t port)
{
  std::vector<std::string> endpoints;
  for (const auto *table : {"/proc/net/tcp", "/proc/net/tcp6"})
  {
    std::ifstream net(table);
    if (!net && std::string_view(table) == "/proc/net/tcp")
      throw std::runtime_error("cannot read IPv4 TCP listeners");
    for (std::string line; std::getline(net, line);)
    {
      std::istringstream row(line);
      std::string slot, local, remote, state;
      row >> slot >> local >> remote >> state;
      if (state != "0A")
        continue;
      const auto separator = local.find(':');
      if (separator == std::string::npos)
        continue;
      unsigned int local_port = 0;
      const auto parsed = std::from_chars(local.data() + separator + 1, local.data() + local.size(), local_port, 16);
      if (parsed.ec != std::errc{} || local_port != port)
        continue;
      if (separator != 8)
      {
        endpoints.push_back(local);
        continue;
      }
      std::uint32_t address = 0;
      if (std::from_chars(local.data(), local.data() + separator, address, 16).ec != std::errc{})
        throw std::runtime_error("unexpected IPv4 listener address");
      std::array<char, INET_ADDRSTRLEN> text{};
      if (!inet_ntop(AF_INET, &address, text.data(), text.size()))
        throw std::runtime_error("cannot format IPv4 listener address");
      endpoints.emplace_back(text.data());
    }
  }
  return endpoints;
}

class ServerStartup : public testing::Test
{
protected:
  void SetUp() override
  {
    auto location = (std::filesystem::temp_directory_path() / "chat-startup-XXXXXX").string();
    ASSERT_NE(mkdtemp(location.data()), nullptr);
    directory_ = location;
    std::ifstream input(RequiredEnvironment("CHAT_TEST_CONFIG"));
    base_ = Json::parse(input);
    const auto frontend = std::filesystem::path(build::SourceRoot()) / "frontend";
    std::filesystem::create_directory_symlink(frontend, directory_ / "frontend");
  }

  void TearDown() override
  {
    if (!directory_.empty())
    {
      std::error_code error;
      std::filesystem::remove_all(directory_, error);
      EXPECT_FALSE(error) << error.message();
    }
  }

  Json Config(std::uint16_t port)
  {
    auto config = base_;
    config["server"]["port"] = port;
    return config;
  }

  void ExpectStartupFailure(const Json &config, const std::string &diagnostic, const std::string &secret = "")
  {
    StartedProcess server(directory_, config);
    EXPECT_EQ(server.WaitForExit(), 1) << server.Output();
    const auto output = server.Output();
    EXPECT_NE(output.find(diagnostic), std::string::npos) << output;
    if (!secret.empty())
    {
      EXPECT_EQ(output.find(secret), std::string::npos);
    }
  }

  std::filesystem::path directory_;
  Json base_;
};

TEST_F(ServerStartup, CFG02_BindsIpv4Ipv6AndResolvedHostname)
{
  const std::pair<std::string, std::string> addresses[] = {
      {"127.0.0.1", "127.0.0.1"}, {"::1", "[::1]"}, {"localhost", "localhost"},
  };
  for (const auto &[host, url_host] : addresses)
  {
    SCOPED_TRACE(host);
    const auto port = ReservedPort(host == "::1").port();
    auto config = Config(port);
    config["server"]["host"] = host;
    StartedProcess server(directory_, config);
    const auto url = Url(url_host, port, "/api/hello");
    ASSERT_NO_THROW(WaitForHttp(server, url));
    EXPECT_EQ(chat::test::RequestUrl("GET", url).status, 200);
  }
}

TEST_F(ServerStartup, SafeDefaults_UsesLoopbackUnlessWildcardIsExplicit)
{
  const struct
  {
    const char *setting;
    const char *bind;
    const char *access;
  } addresses[] = {
      {nullptr, "127.0.0.1", "127.0.0.1"},
      {"0.0.0.0", "0.0.0.0", "127.0.0.2"},
  };
  for (const auto &[setting, bind, access] : addresses)
  {
    SCOPED_TRACE(bind);
    const auto port = ReservedPort().port();
    auto config = Config(port);
    if (setting)
      config["server"]["host"] = setting;
    else
      config["server"].erase("host");
    StartedProcess server(directory_, config);
    const auto root = Url(access, port, "/");
    ASSERT_NO_THROW(WaitForHttp(server, root));
    const auto index = chat::test::RequestUrl("GET", root);
    EXPECT_EQ(index.status, 200);
    EXPECT_EQ(index.Header("Content-Type"), "text/html; charset=utf-8");
    EXPECT_EQ(ListeningAddresses(port), (std::vector<std::string>{bind}));
  }
}

TEST_F(ServerStartup, SafeDefaults_UsesTheConfiguredNetworkBackend)
{
  StartedProcess server(directory_, base_, false, "--network-backend");
  ASSERT_EQ(server.WaitForExit(), 0) << server.Output();
  EXPECT_EQ(server.Output(), CHAT_NET_PROACTOR ? "proactor\n" : "reactor\n");
}

TEST_F(ServerStartup, SafeDefaults_TestRoutesUseFallbackWhenOmittedOrFalse)
{
  for (const bool omit : {true, false})
  {
    SCOPED_TRACE(omit ? "switch absent" : "switch explicitly false");
    const auto port = ReservedPort().port();
    auto config = Config(port);
    if (omit)
      config["server"].erase("enable_test_routes");
    else
      config["server"]["enable_test_routes"] = false;
    StartedProcess server(directory_, config);
    const auto root = Url("127.0.0.1", port, "/");
    ASSERT_NO_THROW(WaitForHttp(server, root));
    const auto index = chat::test::RequestUrl("GET", root);
    ASSERT_EQ(index.status, 200);
    EXPECT_EQ(index.Header("Content-Type"), "text/html; charset=utf-8");
    for (const auto method : {"GET", "POST"})
    {
      const bool get = std::string_view(method) == "GET";
      const auto path = get ? "/api/hello" : "/api/echo";
      const auto body = get ? std::nullopt : std::optional<std::string>("echo");
      const auto response = chat::test::RequestUrl(method, Url("127.0.0.1", port, path), body);
      const auto fallback = chat::test::RequestUrl(method, Url("127.0.0.1", port, "/api/unmatched"), body);
      EXPECT_EQ(response.status, get ? 404 : 405);
      EXPECT_EQ(response.status, fallback.status);
      EXPECT_EQ(response.Header("Content-Type"), fallback.Header("Content-Type"));
      EXPECT_EQ(response.body, fallback.body);
    }
  }
}

TEST_F(ServerStartup, SafeDefaults_EnablesHelloAndBinarySafeEchoOnlyWhenRequested)
{
  const auto port = ReservedPort().port();
  auto config = Config(port);
  config["server"]["enable_test_routes"] = true;
  StartedProcess server(directory_, config);
  const auto root = Url("127.0.0.1", port, "/");
  ASSERT_NO_THROW(WaitForHttp(server, root));
  const auto index = chat::test::RequestUrl("GET", root);
  ASSERT_EQ(index.status, 200);
  EXPECT_EQ(index.Header("Content-Type"), "text/html; charset=utf-8");

  const auto hello = chat::test::RequestUrl("GET", Url("127.0.0.1", port, "/api/hello"));
  EXPECT_EQ(hello.status, 200);
  EXPECT_EQ(hello.Header("Content-Type"), "text/plain; charset=utf-8");
  EXPECT_EQ(hello.body, "Hello from C++ HTTP server\n");

  const std::string body = "你好，echo\n第二行\n";
  const auto echo = chat::test::RequestUrl("POST", Url("127.0.0.1", port, "/api/echo"), body);
  EXPECT_EQ(echo.status, 200);
  EXPECT_EQ(echo.Header("Content-Type"), "text/plain; charset=utf-8");
  EXPECT_EQ(echo.body, body);
}

TEST_F(ServerStartup, SafeDefaults_RejectsAnInvalidTestRouteSwitch)
{
  auto config = Config(ReservedPort().port());
  config["server"]["enable_test_routes"] = "true";
  ExpectStartupFailure(config, "server.enable_test_routes must be a boolean");
}

TEST_F(ServerStartup, CFG02_RejectsInvalidHostAndOccupiedPort)
{
  const ReservedPort occupied;
  auto invalid = Config(occupied.port());
  invalid["server"]["host"] = "?";
  ExpectStartupFailure(invalid, "getaddrinfo failed");
  ExpectStartupFailure(Config(occupied.port()), "bind:");
}

TEST_F(ServerStartup, CFG02_RejectsAnUnknownOptionWithUsage)
{
  StartedProcess server(directory_, Json::object(), false, "--unknown-option");
  ASSERT_EQ(server.WaitForExit(), 1) << server.Output();
  EXPECT_EQ(server.Output(),
            "Usage: server [--network-backend | --version] (edit config.json to configure startup)\n");
}

TEST_F(ServerStartup, CFG04_RejectsUnavailableDependenciesAndInvalidCredentials)
{
  const auto server_port = ReservedPort().port();
  const ReservedPort unavailable;
  auto config = Config(server_port);
  config["mysql"]["port"] = unavailable.port();
  ExpectStartupFailure(config, "Database unavailable; startup failed.");
  config = Config(server_port);
  config["redis"]["port"] = unavailable.port();
  ExpectStartupFailure(config, "Database unavailable; startup failed.");
  config = Config(server_port);
  constexpr auto wrong_password = "wrong-startup-test-password-should-not-be-logged";
  config["mysql"]["password"] = wrong_password;
  ExpectStartupFailure(config, "Database unavailable; startup failed.", wrong_password);
}

TEST_F(ServerStartup, CFG04_ReportsHowToRestoreMissingHistorySchema)
{
  const auto fixture = LoadServerConfig(RequiredEnvironment("CHAT_TEST_CONFIG"));
  ASSERT_EQ(fixture.mysql.database.rfind("chatregression_", 0), 0U);
  db::MySql mysql(fixture.mysql);
  auto acquired = mysql.Acquire();
  ASSERT_TRUE(std::holds_alternative<db::MySql::Connection>(acquired));
  auto &connection = std::get<db::MySql::Connection>(acquired);
  ASSERT_TRUE(std::holds_alternative<db::WriteResult>(
      connection.Execute("RENAME TABLE turn_requests TO fixture_turn_requests")));
  EXPECT_NO_THROW(ExpectStartupFailure(Config(ReservedPort().port()),
                                      "Database schema is not ready; import backend/db/schema.sql first"));
  EXPECT_TRUE(std::holds_alternative<db::WriteResult>(
      connection.Execute("RENAME TABLE fixture_turn_requests TO turn_requests")));
}

TEST_F(ServerStartup, CFG04_ReportsMissingAdminAndContinuationMigrations)
{
  const auto fixture = LoadServerConfig(RequiredEnvironment("CHAT_TEST_CONFIG"));
  ASSERT_EQ(fixture.mysql.database.rfind("chatregression_", 0), 0U);
  db::MySql mysql(fixture.mysql);
  auto acquired = mysql.Acquire();
  ASSERT_TRUE(std::holds_alternative<db::MySql::Connection>(acquired));
  auto &connection = std::get<db::MySql::Connection>(acquired);

  struct MissingColumn
  {
    const char *table;
    const char *column;
    const char *message;
  };
  for (const auto &missing : {
      MissingColumn{"users", "disabled", "Import backend/db/migrations/20261114-admin.sql before starting"},
      MissingColumn{"messages", "generation_id", "Import backend/db/migrations/20261128-continue-reply.sql before starting"},
      MissingColumn{"turn_requests", "replay_content_bytes",
                    "Import backend/db/migrations/20261128-continue-reply.sql before starting"},
  })
  {
    SCOPED_TRACE(missing.column);
    const auto rename = std::string("ALTER TABLE ") + missing.table + " RENAME COLUMN ";
    ASSERT_TRUE(std::holds_alternative<db::WriteResult>(
        connection.Execute(rename + missing.column + " TO fixture_missing_column")));
    EXPECT_NO_THROW(ExpectStartupFailure(Config(ReservedPort().port()), missing.message));
    ASSERT_TRUE(std::holds_alternative<db::WriteResult>(
        connection.Execute(rename + "fixture_missing_column TO " + missing.column)));
  }
}

#if CHAT_NET_PROACTOR
TEST_F(ServerStartup, CFG04_ReportsUnavailableIoUring)
{
  StartedProcess server(directory_, Config(ReservedPort().port()), true);
  const auto code = server.WaitForExit();
  if (code == 124)
    GTEST_SKIP() << "test runtime denied installing a process-local seccomp filter";
  EXPECT_EQ(code, 1) << server.Output();
  EXPECT_NE(server.Output().find("io_uring_queue_init error"), std::string::npos) << server.Output();
}
#endif
} // namespace
