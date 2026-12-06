#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace library
{
class StorageError : public std::runtime_error
{
public:
  using std::runtime_error::runtime_error;
};

class FileStore
{
public:
  FileStore(const std::filesystem::path &base, const std::string &storage_id, bool require_existing);
  ~FileStore();

  FileStore(const FileStore &) = delete;
  FileStore &operator=(const FileStore &) = delete;

  void Write(const std::string &key, std::string_view bytes) const;
  std::optional<std::string> Read(const std::string &key, std::uint64_t expected_size) const;
  void Remove(const std::string &key) const;
  std::vector<std::string> Keys() const;

private:
  int directory_;
};
} // namespace library
