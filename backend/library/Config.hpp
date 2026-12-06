#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>

namespace library
{
inline constexpr std::uint64_t MiB = 1024 * 1024;
inline constexpr std::size_t MaxFileBytes = 8 * MiB;
inline constexpr std::size_t MaxTextBytes = MiB;

struct Config
{
  int account_quota_mib = 256;
  int site_quota_mib = 2048;
  std::chrono::seconds retention{600};
  std::chrono::seconds legacy_retention{0};
  std::chrono::seconds share_ttl{600};
  std::string storage_dir = "data/library";
  std::string share_base_url;
};
} // namespace library
