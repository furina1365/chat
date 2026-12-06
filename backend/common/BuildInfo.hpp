#pragma once

#include <string>
#include <string_view>

#ifndef CHAT_BUILD_TAG
#define CHAT_BUILD_TAG "dev"
#endif

#ifndef CHAT_BUILD_COMMIT
#define CHAT_BUILD_COMMIT "unknown"
#endif

#ifndef CHAT_SOURCE_ROOT
#define CHAT_SOURCE_ROOT ""
#endif

namespace build
{
inline constexpr std::string_view Tag() noexcept
{
  return CHAT_BUILD_TAG;
}

inline constexpr std::string_view Commit() noexcept
{
  return CHAT_BUILD_COMMIT;
}

inline constexpr std::string_view SourceRoot() noexcept
{
  return CHAT_SOURCE_ROOT;
}

inline std::string FormatVersion(std::string_view tag, std::string_view commit)
{
  if (commit.empty() || commit == "unknown")
    return std::string(tag);
  std::string value;
  value.reserve(tag.size() + commit.size() + 3);
  value.append(tag);
  value.append(" (");
  value.append(commit);
  value.push_back(')');
  return value;
}

inline std::string VersionString()
{
  return FormatVersion(Tag(), Commit());
}
} // namespace build
