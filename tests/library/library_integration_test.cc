#include "auth/auth_http_client.hpp"
#include "common/Crypto.hpp"
#include "db/src/Support.hpp"
#include "ServerConfig.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace
{
using chat::test::AuthClient;
using chat::test::CookieValue;
using chat::test::Request;
using chat::test::Response;
using nlohmann::json;
namespace fs = std::filesystem;
constexpr auto password = "isolated library password";

Response Upload(const AuthClient &client, const std::string &kind, const std::string &name,
                const std::string &id, const std::string &data)
{
  auto path = "/api/library/items?kind=" + kind + "&request_id=" + id;
  if (!name.empty()) path += "&name=" + name;
  return Request("POST", path, data,
                 {"Cookie: " + client.cookie, "X-Chat-Request: 1", "Content-Type: application/octet-stream",
                  "Expect:"});
}

void ExpectError(const Response &response, long status, const char *code)
{
  ASSERT_EQ(response.status, status) << response.body;
  EXPECT_EQ(response.Json().at("code"), code);
}

ServerConfig IsolatedConfig()
{
  const auto *path = std::getenv("CHAT_TEST_CONFIG");
  if (!path) throw std::runtime_error("CHAT_TEST_CONFIG is required");
  auto config = LoadServerConfig(path);
  if (config.mysql.database.rfind("chatregression_", 0) != 0)
    throw std::runtime_error("An isolated regression database is required");
  return config;
}

fs::path StorageDirectory()
{
  if (const auto *directory = std::getenv("CHAT_TEST_STORAGE_DIR")) return directory;
  const auto *pid = std::getenv("CHAT_TEST_SERVER_PID");
  if (!pid) throw std::runtime_error("CHAT_TEST_SERVER_PID is required");
  return fs::path("/proc") / pid / "cwd/data/library";
}

std::vector<fs::path> StoredFiles()
{
  const auto directory = StorageDirectory();
  std::vector<fs::path> files;
  if (fs::exists(directory))
    for (const auto &entry : fs::recursive_directory_iterator(directory))
      if (entry.is_regular_file()) files.push_back(entry.path());
  std::sort(files.begin(), files.end());
  return files;
}

std::vector<fs::path> NewFiles(const std::vector<fs::path> &before)
{
  const auto after = StoredFiles();
  std::vector<fs::path> files;
  std::set_difference(after.begin(), after.end(), before.begin(), before.end(), std::back_inserter(files));
  return files;
}

TEST(LibraryHttp, StoresBinaryBytesAndReusesIdenticalUploadRequests)
{
  using namespace std::chrono_literals;
  AuthClient owner;
  const auto name = "lib_" + crypto::Random(8);
  const auto registered = owner.Register(name, password, false);
  ASSERT_EQ(registered.status, 201) << registered.body;
  owner.cookie = CookieValue(registered.Header("Set-Cookie"));

  std::string content(300000, '\0');
  content.replace(3, 5, "bytes");
  content.back() = static_cast<char>(0xff);
  const auto before = StoredFiles();
  const auto upload = Upload(owner, "file", "%E6%96%87%E4%BB%B6.bin", "file-key", content);
  ASSERT_EQ(upload.status, 201) << upload.body;
  const auto written = NewFiles(before);
  ASSERT_EQ(written.size(), 1u) << "Expected a payload under the default data/library directory";
  const auto payload = written.front();
  const auto storage_id = payload.parent_path().filename().string();
  const auto storage_key = payload.filename().string();
  constexpr auto lowercase_hex = "0123456789abcdef";
  EXPECT_EQ(storage_id.size(), 32u);
  EXPECT_EQ(storage_id.find_first_not_of(lowercase_hex), std::string::npos);
  EXPECT_EQ(storage_key.size(), 64u);
  EXPECT_EQ(storage_key.find_first_not_of(lowercase_hex), std::string::npos);
  EXPECT_EQ(payload.parent_path().parent_path(), StorageDirectory());
  std::ifstream bytes(payload, std::ios::binary);
  ASSERT_TRUE(bytes.is_open());
  const std::string stored{std::istreambuf_iterator<char>(bytes), std::istreambuf_iterator<char>()};
  EXPECT_TRUE(stored == content);
  bytes.close();
  const auto item = upload.Json().at("item");
  EXPECT_EQ(item.at("name"), "文件.bin");
  EXPECT_EQ(item.at("size"), content.size());
  EXPECT_EQ(item.at("expires_at"), item.at("created_at").get<std::int64_t>() + 600000);
  EXPECT_TRUE(item.at("access_override").is_null());
  db::MySql mysql(IsolatedConfig().mysql);
  auto database = db::Take(mysql.Acquire());
  const auto locations = db::Take(database.Query(
      "SELECT q.storage_id,l.storage_key FROM library_items l JOIN library_quota_guard q ON q.id=1 WHERE l.id=?",
      {std::stoull(item.at("id").get<std::string>())}));
  ASSERT_EQ(locations.values.size(), 1u);
  EXPECT_EQ(db::Text(locations.values.front(), 0), storage_id);
  EXPECT_EQ(db::Text(locations.values.front(), 1), storage_key);
  ExpectError(Upload(owner, "file", "", "unnamed-file", content), 400, "invalid_request");
  const auto repeat = Upload(owner, "file", "%E6%96%87%E4%BB%B6.bin", "file-key", content);
  ASSERT_EQ(repeat.status, 201) << repeat.body;
  EXPECT_EQ(repeat.Json().at("item"), item);
  ExpectError(Upload(owner, "file", "%E6%96%87%E4%BB%B6.bin", "file-key", "different"), 409, "conflict");
  EXPECT_EQ(NewFiles(before), written);

  const auto path = "/api/library/content?id=" + item.at("id").get<std::string>();
  AuthClient device;
  const auto signed_in = device.Login(name, password);
  ASSERT_EQ(signed_in.status, 200) << signed_in.body;
  device.cookie = CookieValue(signed_in.Header("Set-Cookie"));
  const auto list = device.Get("/api/library/items?q=%E6%96%87%E4%BB%B6");
  ASSERT_EQ(list.status, 200) << list.body;
  EXPECT_EQ(list.Json().at("items"), json::array({item}));
  EXPECT_EQ(list.Json().at("used_bytes"), content.size());
  EXPECT_EQ(list.Json().at("quota_bytes"), 256 * 1024 * 1024);
  EXPECT_EQ(list.Json().at("default_access"), "owner");
  EXPECT_EQ(list.Json().at("retention_seconds"), 600);
  EXPECT_GE(list.Json().at("server_now"), item.at("created_at"));
  const auto download = device.Get(path);
  ASSERT_EQ(download.status, 200);
  EXPECT_EQ(download.Header("Content-Type"), "application/octet-stream");
  EXPECT_EQ(download.Header("X-Content-Type-Options"), "nosniff");
  EXPECT_TRUE(download.body == content);
  EXPECT_NE(download.Header("Content-Disposition").find("filename*=UTF-8''%E6%96%87%E4%BB%B6.bin"),
            std::string::npos);
  ExpectError(AuthClient{}.Get(path), 401, "unauthenticated");

  AuthClient other;
  const auto other_user = other.Register("lib_" + crypto::Random(8), password, false);
  ASSERT_EQ(other_user.status, 201) << other_user.body;
  other.cookie = CookieValue(other_user.Header("Set-Cookie"));
  ExpectError(other.Get(path), 404, "not_found");
  ExpectError(other.Post("/api/library/share", {{"id", item.at("id")}}), 404, "not_found");
  ExpectError(other.Post("/api/library/delete", {{"id", item.at("id")}}), 404, "not_found");
  const auto removed = owner.Post("/api/library/delete", {{"id", item.at("id")}});
  ASSERT_EQ(removed.status, 200) << removed.body;
  ExpectError(owner.Get(path), 404, "not_found");
  const auto deadline = std::chrono::steady_clock::now() + 5s;
  while (fs::exists(payload) && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(50ms);
  EXPECT_FALSE(fs::exists(payload));
}

TEST(LibraryHttp, SharesExactTextAndRejectsExpiredOrDeletedLinks)
{
  AuthClient owner;
  const auto registered = owner.Register("lib_" + crypto::Random(8), password, false);
  ASSERT_EQ(registered.status, 201) << registered.body;
  owner.cookie = CookieValue(registered.Header("Set-Cookie"));
  const std::string plain = "  preserved\r\n\t文本\n";
  const auto upload = Upload(owner, "text", "note", "text-key", plain);
  ASSERT_EQ(upload.status, 201) << upload.body;
  const auto item = upload.Json().at("item");
  const auto id = item.at("id").get<std::string>();
  const auto found = owner.Get("/api/library/items?q=preserved");
  ASSERT_EQ(found.status, 200) << found.body;
  EXPECT_EQ(found.Json().at("items"), json::array({item}));

  const auto share = owner.Post("/api/library/share", {{"id", id}, {"access", "public"}});
  ASSERT_EQ(share.status, 200) << share.body;
  const auto token = share.Json().at("token").get<std::string>();
  const auto expires = share.Json().at("expires_at").get<std::int64_t>();
  ASSERT_TRUE(share.Json().contains("share_base_url"));
  EXPECT_TRUE(share.Json().at("share_base_url").is_null());
  EXPECT_EQ(share.Json().at("lan_origins"), json::array());
  EXPECT_EQ(token.size(), 64u);
  const auto server_now = share.Json().at("server_now").get<std::int64_t>();
  EXPECT_GT(expires - server_now, 590000);
  EXPECT_LE(expires - server_now, 600000);
  const auto repeated = owner.Post("/api/library/share", {{"id", id}});
  ASSERT_EQ(repeated.status, 200) << repeated.body;
  auto stable_share = share.Json();
  auto stable_repeat = repeated.Json();
  EXPECT_GE(stable_repeat.at("server_now"), stable_share.at("server_now"));
  stable_share.erase("server_now");
  stable_repeat.erase("server_now");
  EXPECT_EQ(stable_repeat, stable_share);

  const auto path = "/api/library/shared?token=" + token;
  AuthClient anonymous;
  const auto meta = anonymous.Get(path);
  ASSERT_EQ(meta.status, 200) << meta.body;
  EXPECT_EQ(meta.Json().at("item"), (json{{"name", "note"}, {"kind", "text"}, {"size", plain.size()}}));
  EXPECT_GE(meta.Json().at("server_now"), server_now);
  EXPECT_EQ(meta.Json().at("expires_at"), expires);
  const auto download = anonymous.Get(path + "&download=1");
  ASSERT_EQ(download.status, 200) << download.body;
  EXPECT_EQ(download.Header("Content-Type"), "text/plain; charset=utf-8");
  EXPECT_EQ(download.body, plain);
  EXPECT_EQ(download.Header("Cache-Control"), "no-store");

  const auto config = IsolatedConfig();
  db::MySql mysql(config.mysql);
  auto connection = db::Take(mysql.Acquire());
  db::Take(connection.Execute("UPDATE library_items SET share_expires_at=0 WHERE id=?", {std::stoull(id)}));
  ExpectError(anonymous.Get(path), 404, "not_found");
  const auto item_expiry = db::NowMs() + 300000;
  db::Take(connection.Execute("UPDATE library_items SET expires_at=? WHERE id=?", {item_expiry, std::stoull(id)}));
  const auto renewed = owner.Post("/api/library/share", {{"id", id}});
  ASSERT_EQ(renewed.status, 200) << renewed.body;
  EXPECT_NE(renewed.Json().at("token"), token);
  EXPECT_EQ(renewed.Json().at("expires_at"), item_expiry);
  const auto deleted = owner.Post("/api/library/delete", {{"id", id}});
  ASSERT_EQ(deleted.status, 200) << deleted.body;
  ExpectError(anonymous.Get("/api/library/shared?token=" + renewed.Json().at("token").get<std::string>()),
              404, "not_found");
}

TEST(LibraryHttp, SharesPubliclyOrWithTheOwnerAndRotatesTokensWhenAccessChanges)
{
  AuthClient owner, other;
  const AuthClient anonymous;
  const auto registered = owner.Register("lib_" + crypto::Random(8), password, false);
  const auto other_user = other.Register("lib_" + crypto::Random(8), password, false);
  ASSERT_EQ(registered.status, 201) << registered.body;
  ASSERT_EQ(other_user.status, 201) << other_user.body;
  owner.cookie = CookieValue(registered.Header("Set-Cookie"));
  other.cookie = CookieValue(other_user.Header("Set-Cookie"));

  const std::string title = "private-note";
  const std::string content = "Private library text";
  const auto upload = Upload(owner, "text", title, "share-access-note", content);
  ASSERT_EQ(upload.status, 201) << upload.body;
  const auto id = upload.Json().at("item").at("id").get<std::string>();
  const std::string manage = "/api/library/share";
  const auto settings = manage + "?id=" + id;
  const auto before = owner.Get(settings);
  ASSERT_EQ(before.status, 200) << before.body;
  EXPECT_TRUE(before.Json().at("share").is_null());
  ExpectError(anonymous.Get(settings), 401, "unauthenticated");
  ExpectError(other.Get(settings), 404, "not_found");

  const auto expect_shared = [&](const AuthClient &client, const std::string &path) {
    const auto meta = client.Get(path);
    ASSERT_EQ(meta.status, 200) << meta.body;
    EXPECT_EQ(meta.Json().at("item"), (json{{"name", title}, {"kind", "text"}, {"size", content.size()}}));
    const auto download = client.Get(path + "&download=1");
    ASSERT_EQ(download.status, 200) << download.body;
    EXPECT_EQ(download.body, content);
  };
  const auto expect_denied = [&](const AuthClient &client, const std::string &path, long status, const char *code) {
    for (const auto &request : {path, path + "&download=1"})
    {
      const auto denied = client.Get(request);
      ASSERT_EQ(denied.status, status) << denied.body;
      const auto body = denied.Json();
      EXPECT_EQ(body.at("code"), code);
      EXPECT_FALSE(body.contains("item"));
      EXPECT_EQ(denied.body.find(title), std::string::npos);
      EXPECT_EQ(denied.body.find(content), std::string::npos);
    }
  };

  const auto published = owner.Post(manage, {{"id", id}, {"access", "public"}});
  ASSERT_EQ(published.status, 200) << published.body;
  const auto published_share = published.Json();
  EXPECT_EQ(published_share.at("access"), "public");
  EXPECT_FALSE(published_share.contains("recipients"));
  const auto public_token = published_share.at("token").get<std::string>();
  const std::string shared = "/api/library/shared?token=";
  const auto public_path = shared + public_token;
  expect_shared(anonymous, public_path);
  expect_shared(other, public_path);

  const auto same_public = owner.Post(manage, {{"id", id}, {"access", "public"}});
  ASSERT_EQ(same_public.status, 200) << same_public.body;
  EXPECT_EQ(same_public.Json().at("token"), public_token);
  EXPECT_EQ(same_public.Json().at("expires_at"), published_share.at("expires_at"));

  const auto made_private = owner.Post(manage, {{"id", id}, {"access", "owner"}});
  ASSERT_EQ(made_private.status, 200) << made_private.body;
  const auto private_share = made_private.Json();
  EXPECT_EQ(private_share.at("access"), "owner");
  EXPECT_FALSE(private_share.contains("recipients"));
  const auto private_token = private_share.at("token").get<std::string>();
  const auto private_path = shared + private_token;
  EXPECT_NE(private_token, public_token);
  expect_denied(anonymous, public_path, 404, "not_found");
  expect_denied(owner, public_path, 404, "not_found");
  expect_denied(anonymous, private_path, 401, "share_login_required");
  expect_denied(other, private_path, 403, "share_access_denied");
  expect_shared(owner, private_path);

  const auto same_owner = owner.Post(manage, {{"id", id}, {"access", "owner"}});
  ASSERT_EQ(same_owner.status, 200) << same_owner.body;
  EXPECT_EQ(same_owner.Json().at("token"), private_token);
  EXPECT_EQ(same_owner.Json().at("expires_at"), private_share.at("expires_at"));
  const auto legacy = owner.Post(manage, {{"id", id}});
  ASSERT_EQ(legacy.status, 200) << legacy.body;
  EXPECT_EQ(legacy.Json().at("token"), private_token);
  EXPECT_EQ(legacy.Json().at("access"), "owner");
  ExpectError(owner.Post(manage, {{"id", id}, {"access", "restricted"}}), 400, "invalid_request");
  ExpectError(owner.Post(manage, {{"id", id}, {"access", "owner"}, {"recipients", json::array()}}),
              400, "invalid_request");

  const auto saved = owner.Get(settings);
  ASSERT_EQ(saved.status, 200) << saved.body;
  auto saved_share = saved.Json().at("share");
  auto expected_share = private_share;
  EXPECT_GE(saved_share.at("server_now"), private_share.at("server_now"));
  saved_share.erase("server_now");
  expected_share.erase("server_now");
  EXPECT_EQ(saved_share, expected_share);

  const auto republished = owner.Post(manage, {{"id", id}, {"access", "public"}});
  ASSERT_EQ(republished.status, 200) << republished.body;
  const auto republished_share = republished.Json();
  EXPECT_EQ(republished_share.at("access"), "public");
  const auto republished_token = republished_share.at("token").get<std::string>();
  EXPECT_NE(republished_token, public_token);
  EXPECT_NE(republished_token, private_token);
  expect_denied(owner, private_path, 404, "not_found");
  expect_shared(anonymous, shared + republished_token);
}

TEST(LibraryHttp, AppliesAccountDefaultAndItemOverridesToExistingShares)
{
  AuthClient owner, other;
  const AuthClient anonymous;
  const auto registered = owner.Register("lib_" + crypto::Random(8), password, false);
  const auto other_user = other.Register("lib_" + crypto::Random(8), password, false);
  ASSERT_EQ(registered.status, 201) << registered.body;
  ASSERT_EQ(other_user.status, 201) << other_user.body;
  owner.cookie = CookieValue(registered.Header("Set-Cookie"));
  other.cookie = CookieValue(other_user.Header("Set-Cookie"));

  const auto inherited = Upload(owner, "text", "inherited", "inherited-key", "first memo");
  const auto pinned = Upload(owner, "text", "pinned", "pinned-key", "second memo");
  ASSERT_EQ(inherited.status, 201) << inherited.body;
  ASSERT_EQ(pinned.status, 201) << pinned.body;
  const auto inherited_item = inherited.Json().at("item");
  const auto pinned_item = pinned.Json().at("item");
  ASSERT_TRUE(inherited_item.contains("access_override"));
  EXPECT_TRUE(inherited_item.at("access_override").is_null());
  EXPECT_TRUE(pinned_item.at("access_override").is_null());
  const auto inherited_id = inherited_item.at("id").get<std::string>();
  const auto pinned_id = pinned_item.at("id").get<std::string>();
  const std::string manage = "/api/library/share";
  const std::string override_access = "/api/library/item/access";
  const std::string settings = "/api/library/settings";
  const std::string shared = "/api/library/shared?token=";

  const auto inherited_share = owner.Post(manage, {{"id", inherited_id}});
  const auto pinned_share = owner.Post(manage, {{"id", pinned_id}});
  ASSERT_EQ(inherited_share.status, 200) << inherited_share.body;
  ASSERT_EQ(pinned_share.status, 200) << pinned_share.body;
  EXPECT_EQ(inherited_share.Json().at("access"), "owner");
  EXPECT_EQ(pinned_share.Json().at("access"), "owner");
  const auto inherited_path = shared + inherited_share.Json().at("token").get<std::string>();
  const auto pinned_path = shared + pinned_share.Json().at("token").get<std::string>();
  ExpectError(anonymous.Get(inherited_path), 401, "share_login_required");

  ExpectError(other.Post(override_access, {{"id", inherited_id}, {"access", "public"}}), 404, "not_found");
  ExpectError(anonymous.Post(settings, {{"default_access", "public"}}), 401, "unauthenticated");
  const auto pinned_override = owner.Post(override_access, {{"id", pinned_id}, {"access", "owner"}});
  ASSERT_EQ(pinned_override.status, 200) << pinned_override.body;
  EXPECT_EQ(pinned_override.Json().at("access_override"), "owner");
  const auto pinned_unchanged = owner.Post(manage, {{"id", pinned_id}});
  ASSERT_EQ(pinned_unchanged.status, 200) << pinned_unchanged.body;
  EXPECT_EQ(pinned_unchanged.Json().at("token"), pinned_share.Json().at("token"));

  const auto changed = owner.Post(settings, {{"default_access", "public"}});
  ASSERT_EQ(changed.status, 200) << changed.body;
  EXPECT_EQ(changed.Json().at("default_access"), "public");
  const auto listed = owner.Get("/api/library/items");
  ASSERT_EQ(listed.status, 200) << listed.body;
  EXPECT_EQ(listed.Json().at("default_access"), "public");
  EXPECT_EQ(listed.Json().at("items").at(0).at("access_override"), "owner");
  EXPECT_TRUE(listed.Json().at("items").at(1).at("access_override").is_null());
  const auto other_settings = other.Get("/api/library/items");
  ASSERT_EQ(other_settings.status, 200) << other_settings.body;
  EXPECT_EQ(other_settings.Json().at("default_access"), "owner");
  ExpectError(owner.Get(inherited_path), 404, "not_found");
  ExpectError(anonymous.Get(pinned_path), 401, "share_login_required");
  EXPECT_EQ(owner.Get(pinned_path).status, 200);

  const auto published = owner.Post(manage, {{"id", inherited_id}});
  ASSERT_EQ(published.status, 200) << published.body;
  EXPECT_EQ(published.Json().at("access"), "public");
  const auto public_path = shared + published.Json().at("token").get<std::string>();
  EXPECT_EQ(anonymous.Get(public_path).status, 200);

  const auto same_access = owner.Post(override_access, {{"id", inherited_id}, {"access", "public"}});
  ASSERT_EQ(same_access.status, 200) << same_access.body;
  EXPECT_EQ(same_access.Json().at("access_override"), "public");
  const auto follow = owner.Post(override_access, {{"id", inherited_id}, {"access", nullptr}});
  ASSERT_EQ(follow.status, 200) << follow.body;
  EXPECT_TRUE(follow.Json().at("access_override").is_null());
  const auto unchanged = owner.Post(manage, {{"id", inherited_id}});
  ASSERT_EQ(unchanged.status, 200) << unchanged.body;
  EXPECT_EQ(unchanged.Json().at("token"), published.Json().at("token"));
  EXPECT_EQ(unchanged.Json().at("expires_at"), published.Json().at("expires_at"));

  const auto clear_override = owner.Post(override_access, {{"id", pinned_id}, {"access", nullptr}});
  ASSERT_EQ(clear_override.status, 200) << clear_override.body;
  EXPECT_TRUE(clear_override.Json().at("access_override").is_null());
  ExpectError(owner.Get(pinned_path), 404, "not_found");
  const auto republished = owner.Post(manage, {{"id", pinned_id}});
  ASSERT_EQ(republished.status, 200) << republished.body;
  EXPECT_EQ(republished.Json().at("access"), "public");
  EXPECT_NE(republished.Json().at("token"), pinned_share.Json().at("token"));
  EXPECT_EQ(anonymous.Get(shared + republished.Json().at("token").get<std::string>()).status, 200);

  const auto private_override = owner.Post(override_access, {{"id", inherited_id}, {"access", "owner"}});
  ASSERT_EQ(private_override.status, 200) << private_override.body;
  EXPECT_EQ(private_override.Json().at("access_override"), "owner");
  ExpectError(anonymous.Get(public_path), 404, "not_found");
  const auto private_share = owner.Post(manage, {{"id", inherited_id}});
  ASSERT_EQ(private_share.status, 200) << private_share.body;
  EXPECT_EQ(private_share.Json().at("access"), "owner");
  ExpectError(anonymous.Get(shared + private_share.Json().at("token").get<std::string>()), 401, "share_login_required");
}

TEST(LibraryHttp, UsesTheFirstNonemptyTextLineAsTheNameAndPreservesTheBody)
{
  AuthClient owner;
  const auto registered = owner.Register("lib_" + crypto::Random(8), password, false);
  ASSERT_EQ(registered.status, 201) << registered.body;
  owner.cookie = CookieValue(registered.Header("Set-Cookie"));
  const std::string content = "\r\n \t\r\n资料库文本\r\n\tCrème brûlée\n";
  const auto upload = Upload(owner, "text", "", "unnamed-note", content);
  ASSERT_EQ(upload.status, 201) << upload.body;
  const auto item = upload.Json().at("item");
  EXPECT_EQ(item.at("name"), "资料库文本");
  const auto id = item.at("id").get<std::string>();
  const auto download = owner.Get("/api/library/content?id=" + id);
  ASSERT_EQ(download.status, 200) << download.body;
  EXPECT_EQ(download.body, content);
  const auto found = owner.Get("/api/library/items?q=CREME%20BRULEE");
  ASSERT_EQ(found.status, 200) << found.body;
  EXPECT_EQ(found.Json().at("items"), json::array({item}));
  const auto replay = Upload(owner, "text", "", "unnamed-note", content);
  ASSERT_EQ(replay.status, 201) << replay.body;
  EXPECT_EQ(replay.Json().at("item"), item);

  std::string long_line;
  for (int i = 0; i < 400; ++i) long_line += "记";
  const auto long_note = Upload(owner, "text", "", "long-unnamed-note", long_line);
  ASSERT_EQ(long_note.status, 201) << long_note.body;
  const auto preview = long_note.Json().at("item").at("name").get<std::string>();
  EXPECT_EQ(preview.rfind("记", 0), 0u);
  EXPECT_LT(preview.size(), long_line.size());
}

TEST(LibraryLimits, EnforcesTheSiteQuotaAcrossSimultaneousUploads)
{
  AuthClient a, b;
  const auto first = a.Register("lib_" + crypto::Random(8), password, false);
  const auto second = b.Register("lib_" + crypto::Random(8), password, false);
  ASSERT_EQ(first.status, 201) << first.body;
  ASSERT_EQ(second.status, 201) << second.body;
  a.cookie = CookieValue(first.Header("Set-Cookie"));
  b.cookie = CookieValue(second.Header("Set-Cookie"));

  const std::string content(640 * 1024, 'q');
  auto parallel = std::async(std::launch::async, [&] { return Upload(a, "file", "a", "one", content); });
  const auto b_upload = Upload(b, "file", "b", "one", content);
  const auto a_upload = parallel.get();
  const auto a_won = a_upload.status == 201;
  auto &winner = a_won ? a : b;
  const auto &loser = a_won ? b : a;
  const auto &winner_upload = a_won ? a_upload : b_upload;
  const auto &loser_upload = a_won ? b_upload : a_upload;
  ASSERT_EQ(winner_upload.status, 201) << winner_upload.body;
  ExpectError(loser_upload, 409, "library_site_quota_exceeded");
  ExpectError(Upload(winner, "file", "over-account-quota", "two", content), 409, "library_quota_exceeded");
  const auto deleted = winner.Post("/api/library/delete", {{"id", winner_upload.Json().at("item").at("id")}});
  ASSERT_EQ(deleted.status, 200) << deleted.body;

  const auto recovered = Upload(loser, "file", "retry", "one", content);
  ASSERT_EQ(recovered.status, 201) << recovered.body;
  const auto freed = loser.Post("/api/library/delete", {{"id", recovered.Json().at("item").at("id")}});
  ASSERT_EQ(freed.status, 200) << freed.body;
}

TEST(LibraryLimits, UsesTheConfiguredShareTimeAndHidesExpiredItems)
{
  AuthClient owner;
  const auto registered = owner.Register("lib_" + crypto::Random(8), password, false);
  ASSERT_EQ(registered.status, 201) << registered.body;
  owner.cookie = CookieValue(registered.Header("Set-Cookie"));
  const std::string text(640 * 1024, 'x');
  const auto uploaded = Upload(owner, "text", "expiring-note", "expire-key", text);
  ASSERT_EQ(uploaded.status, 201) << uploaded.body;
  const auto new_item = uploaded.Json().at("item");
  const auto id = new_item.at("id").get<std::string>();
  ASSERT_TRUE(new_item.contains("expires_at"));
  const auto expires_at = new_item.at("created_at").get<std::int64_t>() + 24 * 60 * 60 * 1000;
  EXPECT_EQ(new_item.at("expires_at"), expires_at);
  const auto listed = owner.Get("/api/library/items");
  ASSERT_EQ(listed.status, 200) << listed.body;
  EXPECT_EQ(listed.Json().at("retention_seconds"), 86400);
  EXPECT_EQ(listed.Json().at("items").at(0).at("expires_at"), expires_at);
  EXPECT_LT(listed.Json().at("server_now"), expires_at);
  const auto issued = owner.Post("/api/library/share", {{"id", id}});
  ASSERT_EQ(issued.status, 200) << issued.body;
  const auto ttl = issued.Json().at("expires_at").get<std::int64_t>() - db::NowMs();
  EXPECT_GT(ttl, 0);
  EXPECT_LE(ttl, 3000);
  const auto token = issued.Json().at("token").get<std::string>();

  db::MySql mysql(IsolatedConfig().mysql);
  auto connection = db::Take(mysql.Acquire());
  db::Take(connection.Execute("UPDATE library_items SET expires_at=? WHERE id=?",
                              {db::NowMs() - 1, static_cast<std::uint64_t>(std::stoull(id))}));
  ExpectError(owner.Get("/api/library/content?id=" + id), 404, "not_found");
  ExpectError(AuthClient{}.Get("/api/library/shared?token=" + token), 404, "not_found");
  const auto list = owner.Get("/api/library/items");
  ASSERT_EQ(list.status, 200) << list.body;
  EXPECT_TRUE(list.Json().at("items").empty());
  EXPECT_EQ(list.Json().at("used_bytes"), 0);
  const auto next = Upload(owner, "text", "new-note", "next-key", text);
  ASSERT_EQ(next.status, 201) << next.body;
  EXPECT_NE(next.Json().at("item").at("id"), id);
  const auto removed = db::Take(connection.Query("SELECT COUNT(*) FROM library_items WHERE id=?", {std::stoull(id)}));
  EXPECT_EQ(db::Number(removed.values.at(0), 0), 0);

  const auto next_id = next.Json().at("item").at("id").get<std::string>();
  db::Take(connection.Execute("UPDATE library_items SET expires_at=? WHERE id=?",
                              {db::NowMs() - 1, static_cast<std::uint64_t>(std::stoull(next_id))}));
  const auto retry = Upload(owner, "text", "new-note", "next-key", text);
  ASSERT_EQ(retry.status, 201) << retry.body;
  EXPECT_NE(retry.Json().at("item").at("id"), next_id);
}

TEST(LibraryLongRetention, StoresItemsWithoutAnExpirationWhenRetentionIsDisabled)
{
  AuthClient owner;
  const auto registered = owner.Register("lib_" + crypto::Random(8), password, false);
  ASSERT_EQ(registered.status, 201) << registered.body;
  owner.cookie = CookieValue(registered.Header("Set-Cookie"));
  const auto uploaded = Upload(owner, "text", "long-lived-note", "long-lived-key", "keep this text");
  ASSERT_EQ(uploaded.status, 201) << uploaded.body;
  const auto item = uploaded.Json().at("item");
  ASSERT_TRUE(item.contains("expires_at"));
  EXPECT_TRUE(item.at("expires_at").is_null());

  const auto id = item.at("id").get<std::string>();
  db::MySql mysql(IsolatedConfig().mysql);
  auto connection = db::Take(mysql.Acquire());
  db::Take(connection.Execute("UPDATE library_items SET created_at=? WHERE id=?",
                              {db::NowMs() - 2 * 24 * 60 * 60 * 1000LL, std::stoull(id)}));
  const auto listed = owner.Get("/api/library/items");
  ASSERT_EQ(listed.status, 200) << listed.body;
  EXPECT_EQ(listed.Json().at("retention_seconds"), 0);
  ASSERT_EQ(listed.Json().at("items").size(), 1u);
  EXPECT_TRUE(listed.Json().at("items").at(0).at("expires_at").is_null());
  EXPECT_EQ(owner.Get("/api/library/content?id=" + id).body, "keep this text");
}

TEST(LibraryScheduledRetention, RemovesExpiredRowsWithoutAnotherUpload)
{
  using namespace std::chrono_literals;
  AuthClient owner;
  const auto registered = owner.Register("lib_" + crypto::Random(8), password, false);
  ASSERT_EQ(registered.status, 201) << registered.body;
  owner.cookie = CookieValue(registered.Header("Set-Cookie"));
  const auto before = StoredFiles();
  const auto uploaded = Upload(owner, "text", "short-lived-note", "short-lived-key", "expire this text");
  ASSERT_EQ(uploaded.status, 201) << uploaded.body;
  const auto written = NewFiles(before);
  ASSERT_EQ(written.size(), 1u);
  const auto payload = written.front();
  const auto item = uploaded.Json().at("item");
  EXPECT_EQ(item.at("expires_at"), item.at("created_at").get<std::int64_t>() + 2000);

  const auto id = item.at("id").get<std::string>();
  db::MySql mysql(IsolatedConfig().mysql);
  auto connection = db::Take(mysql.Acquire());
  const auto exists = [&] {
    const auto rows = db::Take(connection.Query("SELECT COUNT(*) FROM library_items WHERE id=?", {std::stoull(id)}));
    return db::Number(rows.values.at(0), 0) != 0;
  };
  const auto deadline = std::chrono::steady_clock::now() + 8s;
  while ((exists() || fs::exists(payload)) && std::chrono::steady_clock::now() < deadline)
    std::this_thread::sleep_for(50ms);
  EXPECT_FALSE(exists());
  EXPECT_FALSE(fs::exists(payload));
  ExpectError(owner.Get("/api/library/content?id=" + id), 404, "not_found");
}
} // namespace
