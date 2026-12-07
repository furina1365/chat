#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace attachments
{
inline constexpr std::size_t MaxFileBytes = 5 * 1024 * 1024;
inline constexpr std::size_t MaxTextBytes = 64 * 1024;
inline constexpr std::size_t MaxTurnTextBytes = 192 * 1024;
inline constexpr std::size_t MaxTurnImageBytes = 12 * 1024 * 1024;
inline constexpr std::size_t MaxPerMessage = 4;
inline constexpr std::int64_t DraftLifetimeMs = 24 * 60 * 60 * 1000;

enum class Mode { Text, Image };
inline const char *ModeName(Mode mode) { return mode == Mode::Text ? "text" : "image"; }
inline bool IsImage(const std::string &mime) { return mime == "image/png" || mime == "image/jpeg"; }

struct Selection
{
  std::uint64_t id;
  Mode mode;
};

struct Item
{
  std::uint64_t id;
  std::string name;
  std::string mime_type;
  std::uint64_t size;
  bool text_available;
};

struct Attached
{
  Item item;
  Mode mode;
};

struct Input
{
  Attached attachment;
  std::string content;
};

enum class ErrorCode
{
  NotFound,
  Conflict,
  UnsupportedFormat,
  TooLarge,
  Unreadable,
  NoText,
  Quota,
  Unavailable
};

struct Error
{
  ErrorCode code;
  std::string message;
};
} // namespace attachments
