#include "ServerConfig.hpp"
#include "ai/ModelManager.hpp"
#include "attachments/Store.hpp"
#include "auth/Auth.hpp"
#include "generation/Generation.hpp"
#include "history/History.hpp"
#include "library/Library.hpp"
#include "notify/Notify.hpp"
#include "quota/Ledger.hpp"
#include "storage/Root.hpp"
#include "support/generation_output.hpp"
#include "support/loopback_http.hpp"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>

namespace
{
using nlohmann::json;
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

TEST(GenerationService, StreamsAndReplaysGenerationWithoutAnHttpResponse)
{
  const auto config = FixtureConfig();
  const auto root = std::filesystem::path(std::getenv("CHAT_TEST_CONFIG")).parent_path();
  db::MySql mysql(config.mysql);
  db::Redis redis(config.redis);
  auth::Auth auth(mysql, redis, config.auth);
  history::History history(mysql, config.generation_lease);
  const auto files = storage::OpenRoot(mysql, root, config.library.legacy_retention);
  attachments::Store store(mysql, files.attachments);
  const quota::Ledger quota(redis, config.auth.key_namespace + ":token-quota",
                            config.personal_token_quota, config.site_token_quota);
  const auto user = std::get<auth::Registration>(auth.Register("generation_events", password, std::nullopt, "", "", {}));
  const auto actor = std::get<auth::SessionTicket>(user.session).context;
  const auto conversation = std::get<history::Conversation>(history.Create(actor.user_id, "Events"));
  const auto interrupted = std::get<history::Conversation>(history.Create(actor.user_id, "Cancel"));
  chat::test::LoopbackHttp upstream({
      "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"answer\"}}]}\n\n"
      "data: {\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]}\n\n"
      "data: [DONE]\n\n", 200, "text/event-stream"});
  const auto path = root / "recording-model.json";
  const json model{{"provider", "local-test"}, {"model", "fixture"}, {"api", "openai-completions"},
                   {"base_url", upstream.Url("/v1")}, {"api_key", "test"}, {"timeout_ms", 5000}};
  std::ofstream(path) << json{{"models", json::array({model})}};
  const ai::ModelManager models(path.string());
  unsigned submitted = 0;
  generation::Generation service(auth, history, models, quota, store, [&](auto run, auto reserved, const auto &) {
    ++submitted;
    if (reserved) reserved();
    run();
    return true;
  });
  const generation::Command command{conversation.id, "record-events",
      generation::Send{{"local-test", "fixture", std::nullopt}, "question", std::nullopt}};
  struct CancelOnStart : chat::test::RecordingOutput
  {
    CancelOnStart() : RecordingOutput(true) {}
    void Started(const history::Turn &turn) override
    {
      RecordingOutput::Started(turn);
      cancellation.token->store(true);
    }
  };
  const auto cancelled = std::make_shared<CancelOnStart>();
  service.Start(actor, {interrupted.id, "cancel-on-start",
                        generation::Send{{"local-test", "fixture", std::nullopt}, "cancelled", std::nullopt}}, cancelled);
  EXPECT_EQ(cancelled->events, "open started finished ");
  EXPECT_EQ(cancelled->completion.state, history::MessageState::Interrupted);
  EXPECT_TRUE(cancelled->completion.content.empty());

  // The one-shot upstream must still be available for the first non-cancelled turn.
  const auto output = std::make_shared<chat::test::RecordingOutput>(true);
  service.Start(actor, command, output);
  ASSERT_EQ(output->events, "open started delta finished ");
  EXPECT_EQ(json::parse(upstream.Request().body).at("messages").back().at("content"), "question");
  EXPECT_NE(output->assistant_id, 0u);
  EXPECT_EQ(output->content, "answer");
  EXPECT_EQ(output->completion.content, output->content);
  EXPECT_EQ(output->completion.state, history::MessageState::Completed);
  const auto view = std::get<history::ConversationView>(history.GetView(actor.user_id, conversation.id));
  ASSERT_EQ(view.messages.size(), 2u);
  EXPECT_FALSE(view.conversation.active_message_id);
  EXPECT_EQ(view.messages.back().id, output->assistant_id);
  EXPECT_EQ(view.messages.back().content, output->content);

  const auto replay = std::make_shared<chat::test::RecordingOutput>(true);
  service.Start(actor, command, replay);
  EXPECT_EQ(replay->events, "replay ");
  EXPECT_EQ(replay->assistant_id, output->assistant_id);
  EXPECT_EQ(replay->content, output->content);
  EXPECT_EQ(submitted, 2u);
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
