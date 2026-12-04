#include "support/http_client.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <cstdlib>
#include <set>
#include <string>
#include <thread>

namespace
{
using chat::test::Request;
using chat::test::Response;
using chat::test::Session;
using nlohmann::json;
constexpr auto password = "isolated test password";

void ExpectError(const Response &response, long status, const char *code)
{
  ASSERT_EQ(response.status, status) << response.body;
  EXPECT_EQ(response.Json().at("code"), code);
}

Response Register(Session &session, const std::string &name, const std::string &secret = password)
{
  const auto response = session.Post("/api/auth/register", {{"username", name}, {"password", secret}});
  if (response.status == 201)
    session.SaveCookie(response);
  return response;
}

Response Login(Session &session, const std::string &name, const std::string &secret = password)
{
  const auto response = session.Post("/api/auth/login", {{"identifier", name}, {"password", secret}});
  if (response.status == 200)
    session.SaveCookie(response);
  return response;
}

TEST(AccountHttp, NormalizesUsernameAndEnforcesRegistrationBoundaries)
{
  Session first;
  const auto response = Register(first, "User_Normalized");
  ASSERT_EQ(response.status, 201) << response.body;
  EXPECT_EQ(response.Json().at("user").at("username"), "user_normalized");
  EXPECT_EQ(first.Get("/api/auth/me").Json(), json({
      {"session_id", response.Json().at("session_id")}, {"user", response.Json().at("user")}}));
  const auto cookie = response.Header("Set-Cookie");
  EXPECT_NE(cookie.find("HttpOnly"), cookie.npos);
  EXPECT_NE(cookie.find("SameSite=Lax"), cookie.npos);
  EXPECT_NE(cookie.find("Path=/"), cookie.npos);

  Session second;
  ExpectError(Register(second, "USER_NORMALIZED"), 409, "conflict");
  for (const auto &name : {"ab", "9user", "log in", "用户名"})
    ExpectError(Register(second, name), 400, "invalid_request");
  ExpectError(Register(second, std::string(33, 'z')), 400, "invalid_request");
  EXPECT_EQ(Register(second, "abc", "12345678").status, 201);
  EXPECT_EQ(Register(second, std::string(32, 'n'), std::string(128, 'p')).status, 201);
  ExpectError(Register(second, "short_password", "1234567"), 400, "invalid_request");
  ExpectError(Register(second, "long_password", std::string(129, 'p')), 400, "invalid_request");

  ASSERT_EQ(Register(second, "unicode_password", "  密码😀测试  x").status, 201);
  Session login;
  ExpectError(Login(login, "unicode_password", "密码😀测试  x"), 401, "invalid_credentials");
  ExpectError(Login(login, "absent_user"), 401, "invalid_credentials");
  const auto signed_in = Login(login, "UNICODE_PASSWORD", "  密码😀测试  x");
  ASSERT_EQ(signed_in.status, 200) << signed_in.body;
  EXPECT_EQ(signed_in.Json().size(), 2U);
  EXPECT_EQ(signed_in.Json().at("user").size(), 3U);
}

TEST(AccountHttp, RevokesOnlyTheRequestedAccountAndDevices)
{
  Session owner, other_device, outside;
  const auto registered = Register(owner, "device_owner");
  ASSERT_EQ(registered.status, 201);
  const auto other_login = Login(other_device, "device_owner");
  ASSERT_EQ(other_login.status, 200);
  const auto unrelated = Register(outside, "separate_account");
  ASSERT_EQ(unrelated.status, 201);
  const auto current_id = registered.Json().at("session_id");
  const auto second_id = other_login.Json().at("session_id");
  const auto unrelated_id = unrelated.Json().at("session_id");

  std::set<json> listed;
  std::string cursor = "0";
  for (int page = 0; page < 20; ++page)
  {
    const auto response = owner.Get("/api/auth/sessions?cursor=" + cursor);
    ASSERT_EQ(response.status, 200) << response.body;
    const auto result = response.Json();
    for (const auto &item : result.at("items"))
    {
      listed.insert(item.at("id"));
      EXPECT_EQ(item.at("current"), item.at("id") == current_id);
      EXPECT_TRUE(item.at("last_active_at").is_number_integer());
      EXPECT_FALSE(item.contains("token"));
    }
    cursor = result.at("next_cursor").get<std::string>();
    if (cursor == "0")
      break;
  }
  EXPECT_EQ(cursor, "0");
  EXPECT_EQ(listed, (std::set<json>{current_id, second_id}));
  ExpectError(owner.Post("/api/auth/sessions/revoke", {{"session_id", unrelated_id}}), 404, "not_found");
  ASSERT_EQ(owner.Post("/api/auth/sessions/revoke", {{"session_id", second_id}}).status, 200);
  ExpectError(owner.Post("/api/auth/sessions/revoke", {{"session_id", second_id}}), 404, "not_found");
  ExpectError(other_device.Get("/api/auth/me"), 401, "unauthenticated");
  EXPECT_EQ(owner.Get("/api/auth/me").status, 200);
  EXPECT_EQ(outside.Get("/api/auth/me").status, 200);
  ASSERT_EQ(Login(other_device, "device_owner").status, 200);

  const auto logout = owner.Post("/api/auth/logout", json::object());
  ASSERT_EQ(logout.status, 200);
  EXPECT_TRUE(logout.Header("Set-Cookie").empty());
  ExpectError(owner.Get("/api/auth/me"), 401, "unauthenticated");
  EXPECT_EQ(other_device.Get("/api/auth/me").status, 200);
  ASSERT_EQ(Login(owner, "device_owner").status, 200);
  ASSERT_EQ(owner.Post("/api/auth/logout/all", json::object()).status, 200);
  ExpectError(owner.Get("/api/auth/me"), 401, "unauthenticated");
  ExpectError(other_device.Get("/api/auth/me"), 401, "unauthenticated");
  EXPECT_EQ(outside.Get("/api/auth/me").status, 200);
  EXPECT_EQ(Login(owner, "device_owner").status, 200);
  const auto self = owner.Get("/api/auth/me").Json().at("session_id");
  ASSERT_EQ(owner.Post("/api/auth/sessions/revoke", {{"session_id", self}}).status, 200);
  ExpectError(owner.Get("/api/auth/me"), 401, "unauthenticated");
}

TEST(AccountHttp, PasswordChangeInvalidatesAllSessionsAndVerificationIsDeviceScoped)
{
  Session owner, other;
  ASSERT_EQ(Register(owner, "changing_password").status, 201);
  ASSERT_EQ(Login(other, "changing_password").status, 200);
  ExpectError(owner.Post("/api/auth/email/unbind", json::object()), 403, "reauthentication_required");
  const auto verified = owner.Post("/api/auth/password/verify", {{"password", password}});
  ASSERT_EQ(verified.status, 200) << verified.body;
  EXPECT_GT(verified.Json().at("expires_in").get<int>(), 0);
  ExpectError(other.Post("/api/auth/email/unbind", json::object()), 403, "reauthentication_required");

  const std::string new_password = "a newly configured password";
  ExpectError(owner.Post("/api/auth/password", {{"old_password", "wrong password"}, {"new_password", new_password}}),
              401, "invalid_credentials");
  const auto changed = owner.Post("/api/auth/password", {{"old_password", password}, {"new_password", new_password}});
  ASSERT_EQ(changed.status, 200) << changed.body;
  ExpectError(owner.Get("/api/auth/me"), 401, "unauthenticated");
  ExpectError(other.Get("/api/auth/me"), 401, "unauthenticated");
  ExpectError(Login(owner, "changing_password"), 401, "invalid_credentials");
  EXPECT_EQ(Login(owner, "changing_password", new_password).status, 200);
  ExpectError(owner.Post("/api/auth/email/unbind", json::object()), 403, "reauthentication_required");
}

TEST(ChatHttp, ConversationRequestsRespectOwnershipAndInputBoundaries)
{
  Session owner, outside, anonymous;
  ASSERT_EQ(Register(owner, "conversation_owner").status, 201);
  ASSERT_EQ(Register(outside, "conversation_outside").status, 201);
  ExpectError(anonymous.Get("/api/models"), 401, "unauthenticated");
  ExpectError(anonymous.Get("/api/conversations"), 401, "unauthenticated");
  const auto models = owner.Get("/api/models");
  ASSERT_EQ(models.status, 200);
  EXPECT_EQ(models.Json(), json({{"models", {{{"provider", "local-test"}, {"model", "fixture"}}}}}));

  ExpectError(owner.Post("/api/conversations", {{"title", ""}}), 400, "invalid_request");
  ExpectError(owner.Post("/api/conversations", {{"title", std::string(257, 'a')}}), 400, "invalid_request");
  auto created = owner.Post("/api/conversations", {{"title", std::string(256, 'a')}});
  ASSERT_EQ(created.status, 201) << created.body;
  const auto id = created.Json().at("conversation").at("id").get<std::string>();
  ExpectError(outside.Get("/api/conversation?id=" + id), 404, "not_found");
  ExpectError(outside.Post("/api/conversation/delete", {{"conversation_id", id}}), 404, "not_found");
  ExpectError(outside.Post("/api/conversation/rename", {{"conversation_id", id}, {"title", "hidden"}}),
              404, "not_found");
  ExpectError(outside.Get("/api/conversation/messages?conversation_id=" + id), 404, "not_found");
  ExpectError(outside.Get("/api/conversation/context?conversation_id=" + id + "&last_message_id=1"),
              404, "not_found");
  ExpectError(outside.Post("/api/chat", {{"conversation_id", id}, {"request_id", "unowned"},
      {"provider", "local-test"}, {"model", "fixture"}, {"content", "unowned prompt"}}), 404, "not_found");
  ExpectError(owner.Get("/api/conversations?limit=101"), 400, "invalid_request");
  ExpectError(owner.Get("/api/conversation/messages?limit=501&conversation_id=" + id), 400, "invalid_request");
  ExpectError(owner.Get("/api/conversation?id=0"), 400, "invalid_request");
  ExpectError(owner.Get("/api/conversation?id=" + id + "&id=" + id), 400, "invalid_request");
  ASSERT_EQ(owner.Post("/api/conversation/rename", {{"conversation_id", id}, {"title", "renamed title"}}).status, 200);
  EXPECT_EQ(owner.Get("/api/conversation?id=" + id).Json().at("conversation").at("title"), "renamed title");
  ASSERT_EQ(owner.Post("/api/conversation/delete", {{"conversation_id", id}}).status, 200);
  ExpectError(owner.Get("/api/conversation?id=" + id), 404, "not_found");
}

TEST(ChatHttp, RejectsChatActionAndFieldBoundariesBeforeGeneration)
{
  Session owner;
  ASSERT_EQ(Register(owner, "chat_input_owner").status, 201);
  const auto created = owner.Post("/api/conversations", {{"title", "validation"}});
  ASSERT_EQ(created.status, 201);
  const auto id = created.Json().at("conversation").at("id");
  const json valid{{"conversation_id", id}, {"request_id", std::string(80, 'a')},
                   {"provider", "local-test"}, {"model", "fixture"}, {"stream", false}, {"content", "valid"}};

  for (const auto &[field, bad] : std::vector<std::pair<std::string, json>>{
           {"request_id", ""}, {"request_id", "with spaces"}, {"request_id", std::string(81, 'a')},
           {"content", ""}, {"content", " \t\n"}, {"content", std::string(80001, 'a')},
           {"conversation_id", 1}, {"conversation_id", "0"}, {"model", "missing"},
           {"provider", "missing"}, {"stream", "false"}})
  {
    SCOPED_TRACE(field);
    auto body = valid;
    body[field] = bad;
    ExpectError(owner.Post("/api/chat", body), 400, "invalid_request");
  }
  auto ambiguous = valid;
  ambiguous["regenerate_message_id"] = "1";
  ExpectError(owner.Post("/api/chat", ambiguous), 400, "invalid_request");
  ambiguous.erase("content");
  ambiguous.erase("regenerate_message_id");
  ExpectError(owner.Post("/api/chat", ambiguous), 400, "invalid_request");
  ambiguous["continue_message_id"] = "1";
  ExpectError(owner.Post("/api/chat", ambiguous), 400, "invalid_request");
  ambiguous["continue_from"] = "stale";
  ExpectError(owner.Post("/api/chat", ambiguous), 400, "invalid_request");
  const auto view = owner.Get("/api/conversation?id=" + id.get<std::string>()).Json();
  EXPECT_TRUE(view.at("messages").empty());
  EXPECT_TRUE(view.at("conversation").at("active_message_id").is_null());
}

TEST(ApiHttp, ValidatesBrowserRequestGuardsAndRejectsUnknownFields)
{
  const auto missing_guard = Request("POST", "/api/auth/login", "{}",
                                     {"Content-Type: application/json"});
  ExpectError(missing_guard, 403, "csrf_rejected");
  ExpectError(Request("POST", "/api/auth/login", "{}", {"X-Chat-Request: 1", "Content-Type: text/plain"}),
              403, "csrf_rejected");
  ExpectError(Request("OPTIONS", "/api/auth/login", std::nullopt, {"Origin: https://outside.example"}),
              403, "origin_rejected");
  const auto ready = Request("OPTIONS", "/api/auth/login", std::nullopt,
                             {"Origin: https://chat.example", "Sec-Fetch-Site: same-origin"});
  ASSERT_EQ(ready.status, 204);
  EXPECT_EQ(ready.Header("Access-Control-Allow-Origin"), "https://chat.example");
  EXPECT_EQ(ready.Header("Access-Control-Allow-Credentials"), "true");
  const auto allowed = Request("OPTIONS", "/api/auth/login", std::nullopt,
                               {"Origin: https://allowed.example.test"});
  ASSERT_EQ(allowed.status, 204);
  EXPECT_EQ(allowed.Header("Access-Control-Allow-Origin"), "https://allowed.example.test");
  EXPECT_EQ(allowed.Header("Access-Control-Allow-Methods"), "GET, POST, OPTIONS");
  EXPECT_NE(allowed.Header("Access-Control-Allow-Headers").find("X-Chat-Request"), std::string::npos);

  Session client;
  for (const auto &body : {json::array(), json{{"identifier", 2}, {"password", "whatever"}},
                           json{{"ignored", "field"}}, json::object()})
    ExpectError(client.Post("/api/auth/login", body), 400, "invalid_request");
  const auto public_config = client.Get("/api/auth/config");
  EXPECT_EQ(public_config.Header("Cache-Control"), "no-store");
  EXPECT_EQ(client.Get("/config.json").status, 404);
}

TEST(MultiInstanceHttp, ObservesSharedHistoryAndDeviceRevocation)
{
  const char *position = std::getenv("CHAT_TEST_PEER_PORT");
  ASSERT_NE(position, nullptr);
  const auto peer_port = static_cast<std::uint16_t>(std::stoul(position));
  Session primary, peer(peer_port);
  const auto registered = Register(primary, "multi_instance_owner");
  ASSERT_EQ(registered.status, 201);
  peer.SaveCookie(registered);
  EXPECT_EQ(peer.Get("/api/auth/me").Json().at("session_id"), registered.Json().at("session_id"));
  const auto created = primary.Post("/api/conversations", {{"title", "shared conversation"}});
  ASSERT_EQ(created.status, 201);
  const auto id = created.Json().at("conversation").at("id").get<std::string>();
  EXPECT_EQ(peer.Get("/api/conversation?id=" + id).Json().at("conversation"), created.Json().at("conversation"));

  Session second_device(peer_port);
  ASSERT_EQ(Login(second_device, "multi_instance_owner").status, 200);
  ASSERT_EQ(second_device.Post("/api/auth/logout/all", json::object()).status, 200);
  ExpectError(primary.Get("/api/auth/me"), 401, "unauthenticated");
  ExpectError(peer.Get("/api/auth/me"), 401, "unauthenticated");
  ExpectError(second_device.Get("/api/auth/me"), 401, "unauthenticated");
}

TEST(IdleSessionHttp, RefreshesActiveSessionsAndOmitsExpiredDevices)
{
  using namespace std::chrono_literals;
  Session active, idle;
  ASSERT_EQ(Register(active, "idle_session_owner").status, 201);
  const auto stale = Login(idle, "idle_session_owner");
  ASSERT_EQ(stale.status, 200);
  for (int i = 0; i < 5; ++i)
  {
    std::this_thread::sleep_for(550ms);
    ASSERT_EQ(active.Get("/api/auth/me").status, 200);
  }
  ExpectError(idle.Get("/api/auth/me"), 401, "unauthenticated");
  const auto devices = active.Get("/api/auth/sessions").Json().at("items");
  ASSERT_EQ(devices.size(), 1U);
  EXPECT_NE(devices.at(0).at("id"), stale.Json().at("session_id"));
}

TEST(LoginWindowHttp, AllowsSignInOnceTheCaseInsensitiveWindowExpires)
{
  using namespace std::chrono_literals;
  Session owner, caller;
  ASSERT_EQ(Register(owner, "login_window_owner").status, 201);
  ExpectError(Login(caller, "login_window_owner", "incorrect password"), 401, "invalid_credentials");
  ExpectError(Login(caller, "LOGIN_WINDOW_OWNER", "incorrect password"), 401, "invalid_credentials");
  const auto denied = Login(caller, "Login_Window_Owner");
  ASSERT_EQ(denied.status, 429) << denied.body;
  EXPECT_EQ(denied.Json().at("code"), "rate_limited");
  const auto delay = std::stoi(denied.Header("Retry-After"));
  ASSERT_GE(delay, 1);
  ASSERT_LE(delay, 3);
  std::this_thread::sleep_for(std::chrono::seconds(delay) + 100ms);
  EXPECT_EQ(Login(caller, "login_window_owner").status, 200);
}
} // namespace
