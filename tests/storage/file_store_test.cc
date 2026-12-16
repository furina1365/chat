#include "storage/Root.hpp"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>

namespace
{
class StorageRoot : public testing::Test
{
protected:
  void SetUp() override
  {
    char path[] = "/tmp/chat-files-XXXXXX";
    ASSERT_NE(::mkdtemp(path), nullptr);
    base = path;
  }
  void TearDown() override
  {
    if (!base.empty()) std::filesystem::remove_all(base);
  }
  std::filesystem::path base;
  const std::string id = std::string(32, 'a');
  const std::string key = std::string(64, 'b');
};

TEST_F(StorageRoot, SameIdentityAndKeyUseIndependentDirectories)
{
  {
    storage::Root files(base, id, false, false);
    files.attachments.Write(key, "draft");
    files.library.Write(key, "library");
  }
  ASSERT_TRUE(std::filesystem::is_regular_file(base / id / key));
  ASSERT_TRUE(std::filesystem::is_regular_file(base / "chat-attachments" / id / key));
  storage::Root reopened(base, id, true, true);
  EXPECT_EQ(reopened.attachments.Read(key, 5), "draft");
  reopened.attachments.Remove(key);
  EXPECT_EQ(reopened.library.Read(key, 7), "library");
}

TEST_F(StorageRoot, NeverRecreatesAMissingDirectoryWithReferencedFiles)
{
  EXPECT_THROW(storage::Root(base, id, true, false), storage::StorageError);
  EXPECT_THROW(storage::Root(base, id, false, true), storage::StorageError);
  EXPECT_FALSE(std::filesystem::exists(base / "chat-attachments" / id));
  EXPECT_THROW(storage::Root(base, "../invalid", false, false), storage::StorageError);
}

TEST_F(StorageRoot, RemovesFailedWritesButPreservesFilesWhenCommitIsUncertain)
{
  struct Transaction
  {
    bool fail_insert;
    int commits = 0;

    db::Result<db::WriteResult> Execute(const char *, const db::SqlParams &)
    {
      if (fail_insert) return db::Error{db::ErrorCode::Query, "insert failed"};
      return db::WriteResult{1, 42};
    }
    db::Status Commit()
    {
      ++commits;
      return db::Error{db::ErrorCode::OutcomeUnknown, "commit response lost"};
    }
  };
  storage::Root root(base, id, false, false);
  for (auto *files : {&root.library, &root.attachments})
  {
    Transaction failed{true};
    EXPECT_THROW(storage::WriteAndCommit(failed, *files, key, "data", "insert", {}), db::Error);
    EXPECT_EQ(failed.commits, 0);
    EXPECT_TRUE(files->Keys().empty());

    Transaction uncertain{false};
    EXPECT_THROW(storage::WriteAndCommit(uncertain, *files, key, "data", "insert", {}, true), db::Error);
    EXPECT_EQ(uncertain.commits, 1);
    EXPECT_EQ(files->Read(key, 4), "data");
  }
}
} // namespace
