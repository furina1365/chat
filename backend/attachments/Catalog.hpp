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
inline constexpr char ImageSupportRequired[] = "当前模型无法直接读取图片，请切换模型或提取文字后发送。";
struct SelectionError
{
  enum Code { NotFound, Invalid } code;
  const char *message;
};

// 在调用方事务内按 ID 加锁，保留原选择顺序用于请求摘要和绑定。
std::optional<SelectionError> CheckForTurn(db::MySql::Connection &connection, std::uint64_t user,
                                           std::uint64_t conversation, std::vector<Selection> selections,
                                           bool supports_images);
std::unordered_map<std::uint64_t, std::vector<Attached>> ForMessages(
    db::MySql::Connection &connection, const std::vector<std::uint64_t> &messages);
void Bind(db::MySql::Connection &connection, std::uint64_t conversation, std::uint64_t message,
          const std::vector<Selection> &selections);
void ReleaseDrafts(db::MySql::Connection &connection, std::uint64_t message);
} // namespace attachments
