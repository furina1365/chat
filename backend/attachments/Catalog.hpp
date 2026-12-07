#pragma once

#include "Types.hpp"
#include "db/MySql.hpp"

#include <optional>
#include <unordered_map>

namespace attachments
{
struct Stored
{
  Item item;
  std::string key;
  std::optional<std::uint64_t> conversation;
  std::uint64_t text_size;
};

std::optional<Stored> FindOwned(db::MySql::Connection &connection, std::uint64_t user, std::uint64_t id,
                                bool lock = false);
std::unordered_map<std::uint64_t, std::vector<Attached>> ForMessages(
    db::MySql::Connection &connection, const std::vector<std::uint64_t> &messages);
void Bind(db::MySql::Connection &connection, std::uint64_t conversation, std::uint64_t message,
          const std::vector<Selection> &selections);
void ReleaseDrafts(db::MySql::Connection &connection, std::uint64_t message);
} // namespace attachments
