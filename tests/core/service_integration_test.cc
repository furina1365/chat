#include "ServerConfig.hpp"
#include "attachments/Store.hpp"
#include "auth/Auth.hpp"
#include "library/Library.hpp"
#include "notify/Notify.hpp"
#include "storage/Root.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>

namespace
{
constexpr auto password = "isolated test password";

ServerConfig FixtureConfig()
{
  const auto *path = std::getenv("CHAT_TEST_CONFIG");
  if (!path) throw std::runtime_error("CHAT_TEST_CONFIG is required for SQL fixtures");
  auto config = LoadServerConfig(path);
  if (config.mysql.database.rfind("chatregression_", 0) != 0)
    throw std::runtime_error("SQL fixtures require an isolated regression database");
  return config;
}

TEST(StorageService, OpensAnEmptyRootAndRestartsWithOnlyAttachmentRows)
{
  const auto config = FixtureConfig();
  const auto base = std::filesystem::path(std::getenv("CHAT_TEST_CONFIG")).parent_path() / "storage";
  db::MySql mysql(config.mysql);
  db::Redis redis(config.redis);
  auth::Auth auth(mysql, redis, config.auth);
  notify::Service notifications({}, "127.0.0.1", 8080);
  const auto registration = auth.Register("storage_restart", password, std::nullopt, "", "", {});
  const auto user = std::get<auth::Registration>(registration).user.id;
  std::uint64_t attachment = 0;
  {
    const auto files = storage::OpenRoot(mysql, base, config.library.legacy_retention);
    attachments::Store store(mysql, files.attachments);
    library::Library library(mysql, config.library, notifications, files.library);
    const std::atomic<bool> cancel{false};
    attachment = store.Upload(user, "first-file", "example.txt", "draft", cancel).id;
    EXPECT_TRUE(files.library.Keys().empty());
    EXPECT_EQ(files.attachments.Keys().size(), 1u);
  }
  // With no Library rows its empty directory can be recreated. The attachment directory must survive.
  const auto directory = std::filesystem::directory_iterator(base / "chat-attachments")->path();
  const auto id = directory.filename();
  ASSERT_EQ(id.string().size(), 32u);
  ASSERT_TRUE(std::filesystem::remove(base / id));
  {
    const auto files = storage::OpenRoot(mysql, base, config.library.legacy_retention);
    library::Library library(mysql, config.library, notifications, files.library);
    attachments::Store store(mysql, files.attachments);
    EXPECT_EQ(store.Read(user, attachment).second, "draft");
    EXPECT_TRUE(std::filesystem::is_directory(base / id));
  }
  std::filesystem::rename(directory, base / "unmounted");
  EXPECT_THROW(storage::OpenRoot(mysql, base, config.library.legacy_retention), storage::StorageError);
  EXPECT_FALSE(std::filesystem::exists(directory));
}
} // namespace
