#include "auth/auth_http_client.hpp"
#include "chat/chat_test_client.hpp"
#include "notify/webhook_test.hpp"

#include <future>

namespace
{
using namespace chat::test;
using namespace std::chrono_literals;

class MySqlIdleTest : public webhook::WebhookTest
{
protected:
  std::uint16_t StartServer(int wait_timeout, int idle_timeout, int pool_size = 4)
  {
    const Json notifications = {
      {"instance", "mysql-idle-test"}, {"timeout_ms", 2000}, {"queue_size", 64},
      {"critical_cooldown_seconds", 0}, {"warning_cooldown_seconds", 0},
      {"summary_interval_seconds", 3600}, {"summary_send_when_empty", false},
      {"channels", {
        {"critical", Channel("/hook/critical", "crit-sec")},
        {"warning", Channel("/hook/warning", "warn-sec")},
        {"summary", Channel()},
      }},
    };
    return Control({{"action", "start"}, {"notifications", notifications},
                    {"server", {{"business_threads", 4}, {"business_queue_size", 32}}},
                    {"wait_timeout", wait_timeout}, {"idle_timeout", idle_timeout},
                    {"pool_size", pool_size}}).at("port").get<std::uint16_t>();
  }

  std::vector<int> Connections() const
  {
    return Control({{"action", "connections"}}).get<std::vector<int>>();
  }

  void KillConnections() const
  {
    EXPECT_FALSE(Control({{"action", "kill_connections"}}).empty());
    ASSERT_TRUE(Wait([this] { return Connections().empty(); }, 5s));
  }

  void WarmPool(const ChatClient &client) const
  {
    std::vector<std::future<Json>> requests;
    for (int i = 0; i < 6; ++i)
      requests.push_back(std::async(std::launch::async, [&client] { return client.Get(conversations); }));
    for (auto &request : requests)
      EXPECT_TRUE(request.get().contains("items"));
  }

  void ExpectNoAlerts() const
  {
    std::this_thread::sleep_for(300ms);
    EXPECT_TRUE(Requests().empty());
  }

  static constexpr auto conversations = "/api/conversations?limit=10";
};

TEST_F(MySqlIdleTest, RecoversWhenMySql84ClosesAllIdleConnections)
{
  const auto port = StartServer(2, 600);
  const auto username = "idle_" + crypto::Random(6);
  const std::string password = "isolated MySQL idle regression password";
  ChatClient first(port);
  first.Post("/api/auth/register", {{"username", username}, {"password", password}}, 201);
  first.Login(username, password);
  EXPECT_FALSE(first.Conversation("before-idle-timeout").empty());
  WarmPool(first);
  ASSERT_FALSE(Connections().empty());
  ASSERT_TRUE(Wait([this] { return Connections().empty(); }, 8s));

  ChatClient recovered(port);
  recovered.Login(username, password);
  EXPECT_EQ(recovered.Get("/api/auth/me").at("user").at("username"), username);
  EXPECT_FALSE(recovered.Conversation("after-idle-timeout").empty());
  WarmPool(recovered);
  ExpectNoAlerts();
}

TEST_F(MySqlIdleTest, EvictsEveryExpiredConnectionBeforeTheDatabaseClosesIt)
{
  ChatClient client(StartServer(28800, 1));
  client.Login();
  WarmPool(client);
  const auto previous = Connections();
  ASSERT_FALSE(previous.empty());
  std::this_thread::sleep_for(1400ms);
  EXPECT_EQ(Connections(), previous);
  client.Get(conversations);
  const auto current = Connections();
  ASSERT_FALSE(current.empty());
  for (const auto id : current)
    EXPECT_EQ(std::find(previous.begin(), previous.end(), id), previous.end());
  ExpectNoAlerts();
}

TEST_F(MySqlIdleTest, ReplacesServerKilledConnectionsOnValidationOrAfterTheFirstRequest)
{
  AuthClient client(StartServer(28800, 600, 1));
  const auto username = "idle_" + crypto::Random(6);
  const std::string password = "isolated MySQL killed connection regression";
  ASSERT_EQ(client.Register(username, password, false).status, 201);
  const auto login = client.Login(username, password);
  ASSERT_EQ(login.status, 200) << login.body;
  client.cookie = CookieValue(login.Header("Set-Cookie"));
  ASSERT_FALSE(client.cookie.empty());
  ASSERT_EQ(client.Get(conversations).status, 200);
  KillConnections();
  ASSERT_FALSE(HasFatalFailure());
  std::this_thread::sleep_for(1100ms);
  EXPECT_EQ(client.Get(conversations).status, 200);
  EXPECT_TRUE(Requests().empty());

  KillConnections();
  ASSERT_FALSE(HasFatalFailure());
  const auto interrupted = client.Get(conversations);
  EXPECT_TRUE(interrupted.status == 200 || interrupted.status == 503) << interrupted.body;
  EXPECT_EQ(client.Get(conversations).status, 200);
}
} // namespace
