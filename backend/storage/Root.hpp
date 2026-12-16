#pragma once

#include "FileStore.hpp"
#include "db/MySql.hpp"
#include "db/Support.hpp"

#include <chrono>

namespace storage
{
// 共用数据库中的目录标识，各自持有独立的目录描述符。
struct Root
{
  Root(const std::filesystem::path &base, const std::string &id, bool has_library_files, bool has_attachments);
  FileStore library;
  FileStore attachments;
};

Root OpenRoot(db::MySql &mysql, const std::filesystem::path &base, std::chrono::seconds legacy_retention);
std::string Lock(db::MySql::Connection &connection);

// 调用方先开启事务并完成配额检查。写入行失败时清理新文件，提交结果未知时留给对账。
template<class Transaction>
db::WriteResult WriteAndCommit(Transaction &connection, const FileStore &files,
                               const std::string &key, const std::string &bytes, const char *sql,
                               const db::SqlParams &params, bool verify = false)
{
  files.Write(key, bytes);
  db::WriteResult result;
  try
  {
    if (verify && files.Read(key, bytes.size()) != bytes)
      throw StorageError("Library storage: moved file did not match its existing content");
    result = db::Take(connection.Execute(sql, params));
  }
  catch (...)
  {
    try { files.Remove(key); }
    catch (const StorageError &) {} // Reconciliation retries cleanup.
    throw;
  }
  // If commit fails with an unknown outcome, reconciliation checks whether the row owns the file.
  db::Take(connection.Commit());
  return result;
}
} // namespace storage
