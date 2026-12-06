#include "FileStore.hpp"

#include <algorithm>
#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>

namespace library
{
namespace
{
constexpr int directory_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
constexpr std::size_t max_io_size = std::numeric_limits<ssize_t>::max();

class FileDescriptor
{
public:
  explicit FileDescriptor(int fd) : fd_(fd) {}
  ~FileDescriptor() { if (fd_ >= 0) ::close(fd_); }

  FileDescriptor(const FileDescriptor &) = delete;
  FileDescriptor &operator=(const FileDescriptor &) = delete;

  int Get() const { return fd_; }
  int Release() { return std::exchange(fd_, -1); }

private:
  int fd_;
};

template <class Operation>
auto Retry(Operation operation)
{
  auto result = operation();
  while (result == -1 && errno == EINTR) result = operation();
  return result;
}

[[noreturn]] void Fail(const char *operation)
{
  const auto error = errno;
  throw StorageError(std::string(operation) + ": " + std::generic_category().message(error));
}

bool IsHexName(std::string_view name, std::size_t size)
{
  return name.size() == size && name.find_first_not_of("0123456789abcdef") == name.npos;
}

void ValidateKey(const std::string &key)
{
  if (!IsHexName(key, 64)) throw StorageError("Invalid Library storage key");
}

void Sync(int fd)
{
  if (Retry([&] { return ::fsync(fd); }) == -1) Fail("Sync Library storage");
}

int OpenDirectoryAt(int parent, const char *name, bool require_existing)
{
  if (!require_existing)
  {
    if (Retry([&] { return ::mkdirat(parent, name, 0700); }) == 0)
      Sync(parent);
    else if (errno != EEXIST)
      Fail("Create Library storage directory");
  }
  const auto fd = Retry([&] { return ::openat(parent, name, directory_flags); });
  if (fd == -1) Fail("Open Library storage directory");
  return fd;
}

int OpenBase(const std::filesystem::path &base, bool require_existing)
{
  const auto fd = Retry([&] { return ::open(base.c_str(), directory_flags); });
  if (fd >= 0) return fd;
  if (errno != ENOENT || require_existing || base.filename().empty() || base == "." || base == "..")
    Fail("Open Library storage base");

  const auto parent = base.parent_path();
  FileDescriptor parent_fd(OpenBase(parent.empty() ? std::filesystem::path(".") : parent, false));
  return OpenDirectoryAt(parent_fd.Get(), base.filename().c_str(), false);
}
} // namespace

FileStore::FileStore(const std::filesystem::path &base, const std::string &storage_id, bool require_existing)
{
  if (!IsHexName(storage_id, 32)) throw StorageError("Invalid Library storage identifier");
  if (base.empty() || base.native().find('\0') != std::string::npos) throw StorageError("Invalid Library storage base");
  auto path = base.lexically_normal();
  if (path.has_relative_path() && path.filename().empty()) path = path.parent_path();
  FileDescriptor base_fd(OpenBase(path, require_existing));
  FileDescriptor dir(OpenDirectoryAt(base_fd.Get(), storage_id.c_str(), require_existing));

  struct stat info{};
  if (Retry([&] { return ::fstat(dir.Get(), &info); }) == -1) Fail("Inspect Library storage directory");
  if (info.st_uid != ::geteuid()) throw StorageError("Library storage directory is owned by another user");
  if ((info.st_mode & 07777) != 0700)
  {
    if (Retry([&] { return ::fchmod(dir.Get(), 0700); }) == -1) Fail("Set Library storage directory permissions");
    Sync(dir.Get());
  }
  directory_ = dir.Release();
}

FileStore::~FileStore()
{
  ::close(directory_);
}

void FileStore::Write(const std::string &key, std::string_view bytes) const
{
  ValidateKey(key);
  FileDescriptor file(Retry([&] {
    return ::openat(directory_, key.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  }));
  if (file.Get() == -1) Fail("Create Library content file");

  try
  {
    if (Retry([&] { return ::fchmod(file.Get(), 0600); }) == -1) Fail("Set Library content file permissions");
    while (!bytes.empty())
    {
      const auto count = Retry([&] { return ::write(file.Get(), bytes.data(), std::min(bytes.size(), max_io_size)); });
      if (count < 0) Fail("Write Library content file");
      if (count == 0) throw StorageError("Incomplete Library content write");
      bytes.remove_prefix(static_cast<std::size_t>(count));
    }
    Sync(file.Get());
    // Linux 已在 close 返回错误前释放描述符，不能重试。
    if (::close(file.Release()) == -1) Fail("Close Library content file");
    Sync(directory_);
  }
  catch (...)
  {
    if (Retry([&] { return ::unlinkat(directory_, key.c_str(), 0); }) == 0)
      Retry([&] { return ::fsync(directory_); });
    throw;
  }
}

std::optional<std::string> FileStore::Read(const std::string &key, std::uint64_t expected_size) const
{
  ValidateKey(key);
  FileDescriptor file(Retry([&] {
    return ::openat(directory_, key.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  }));
  if (file.Get() == -1)
  {
    if (errno == ENOENT) return std::nullopt;
    Fail("Open Library content file");
  }
  struct stat info{};
  if (Retry([&] { return ::fstat(file.Get(), &info); }) == -1) Fail("Inspect Library content file");
  std::string bytes;
  if (!S_ISREG(info.st_mode) || info.st_size < 0 || static_cast<std::uint64_t>(info.st_size) != expected_size ||
      expected_size > bytes.max_size())
    throw StorageError("Unexpected Library content file type or size");

  bytes.resize(static_cast<std::size_t>(expected_size));
  std::size_t offset = 0;
  while (offset < bytes.size())
  {
    const auto count = Retry([&] {
      return ::read(file.Get(), bytes.data() + offset, std::min(bytes.size() - offset, max_io_size));
    });
    if (count < 0) Fail("Read Library content file");
    if (count == 0) throw StorageError("Incomplete Library content read");
    offset += static_cast<std::size_t>(count);
  }
  return bytes;
}

void FileStore::Remove(const std::string &key) const
{
  ValidateKey(key);
  if (Retry([&] { return ::unlinkat(directory_, key.c_str(), 0); }) == -1)
  {
    if (errno == ENOENT) return;
    Fail("Remove Library content file");
  }
  Sync(directory_);
}

std::vector<std::string> FileStore::Keys() const
{
  // 独立打开目录，避免多次扫描共用目录游标。
  FileDescriptor fd(OpenDirectoryAt(directory_, ".", true));
  auto *listing = ::fdopendir(fd.Get());
  while (!listing && errno == EINTR) listing = ::fdopendir(fd.Get());
  std::unique_ptr<DIR, int (*)(DIR *)> entries(listing, ::closedir);
  if (!entries) Fail("Open Library storage listing");
  fd.Release();

  std::vector<std::string> result;
  for (;;)
  {
    errno = 0;
    const auto *entry = ::readdir(entries.get());
    if (!entry)
    {
      if (errno == EINTR) continue;
      if (errno) Fail("Read Library storage listing");
      return result;
    }
    if (!IsHexName(entry->d_name, 64)) continue;
    struct stat info{};
    if (Retry([&] { return ::fstatat(directory_, entry->d_name, &info, AT_SYMLINK_NOFOLLOW); }) == -1)
    {
      if (errno == ENOENT) continue;
      Fail("Inspect Library storage entry");
    }
    if (S_ISREG(info.st_mode)) result.emplace_back(entry->d_name);
  }
}
} // namespace library
