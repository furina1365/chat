#include "Catalog.hpp"
#include "db/Support.hpp"

#include <algorithm>

namespace attachments
{
std::optional<Stored> FindOwned(db::MySql::Connection &connection, std::uint64_t user, std::uint64_t id, bool lock)
{
  std::string sql =
      "SELECT id,name,mime_type,size_bytes,OCTET_LENGTH(extracted_text),storage_key,conversation_id "
      "FROM chat_attachments WHERE user_id=? AND id=? AND (conversation_id IS NOT NULL OR created_at>?)";
  if (lock) sql += " FOR UPDATE";
  const auto rows = db::Take(connection.Query(sql, {user, id, db::NowMs() - DraftLifetimeMs}));
  if (rows.values.empty()) return std::nullopt;
  const auto &row = rows.values.front();
  const auto text_size = db::Number(row, 4);
  return Stored{{db::Number(row, 0), db::Text(row, 1), db::Text(row, 2), db::Number(row, 3), text_size != 0},
                db::Text(row, 5), row[6] ? std::optional(db::Number(row, 6)) : std::nullopt, text_size};
}

std::optional<SelectionError> CheckForTurn(db::MySql::Connection &connection, std::uint64_t user,
                                           std::uint64_t conversation, std::vector<Selection> selections,
                                           bool supports_images)
{
  if (selections.size() > MaxPerMessage)
    return SelectionError{SelectionError::Invalid, "每条消息最多添加四个附件。"};
  std::sort(selections.begin(), selections.end(), [](const auto &a, const auto &b) { return a.id < b.id; });
  std::uint64_t previous = 0, text_bytes = 0, image_bytes = 0;
  for (const auto &selection : selections)
  {
    if (selection.id == previous)
      return SelectionError{SelectionError::Invalid, "同一附件只能添加一次。"};
    previous = selection.id;
    const auto stored = FindOwned(connection, user, selection.id, true);
    if (!stored || (stored->conversation && *stored->conversation != conversation))
      return SelectionError{SelectionError::NotFound, "附件不存在、已过期或不在当前对话中。"};
    if (selection.mode == Mode::Image)
    {
      if (!supports_images) return SelectionError{SelectionError::Invalid, ImageSupportRequired};
      if (!IsImage(stored->item.mime_type))
        return SelectionError{SelectionError::Invalid, "仅 PNG 和 JPEG 支持图片发送。"};
      image_bytes += stored->item.size;
    }
    else
    {
      if (!stored->text_size)
        return SelectionError{SelectionError::Invalid, "附件还没有可发送的正文，请先提取文字。"};
      text_bytes += stored->text_size;
    }
  }
  if (text_bytes > MaxTurnTextBytes)
    return SelectionError{SelectionError::Invalid, "这条消息的附件正文合计超过 192 KiB，请分开询问。"};
  if (image_bytes > MaxTurnImageBytes)
    return SelectionError{SelectionError::Invalid, "这条消息的图片合计超过 12 MiB，请分开发送。"};
  return std::nullopt;
}

std::unordered_map<std::uint64_t, std::vector<Attached>> ForMessages(
    db::MySql::Connection &connection, const std::vector<std::uint64_t> &messages)
{
  std::unordered_map<std::uint64_t, std::vector<Attached>> result;
  if (messages.empty()) return result;
  std::string sql =
      "SELECT r.message_id,a.id,a.name,a.mime_type,a.size_bytes,OCTET_LENGTH(a.extracted_text),r.mode "
      "FROM chat_message_attachments r JOIN chat_attachments a ON a.id=r.attachment_id WHERE r.message_id IN (";
  db::SqlParams params;
  for (const auto id : messages)
  {
    sql += params.empty() ? "?" : ",?";
    params.emplace_back(id);
  }
  sql += ") ORDER BY r.message_id,r.position";
  const auto rows = db::Take(connection.Query(sql, params));
  for (const auto &row : rows.values)
    result[db::Number(row, 0)].push_back({{db::Number(row, 1), db::Text(row, 2), db::Text(row, 3),
        db::Number(row, 4), db::Number(row, 5) != 0}, db::Text(row, 6) == "image" ? Mode::Image : Mode::Text});
  return result;
}

void Bind(db::MySql::Connection &connection, std::uint64_t conversation, std::uint64_t message,
          const std::vector<Selection> &selections)
{
  for (std::size_t position = 0; position < selections.size(); ++position)
  {
    const auto &item = selections[position];
    db::Take(connection.Execute("UPDATE chat_attachments SET conversation_id=? WHERE id=? AND conversation_id IS NULL",
                                {conversation, item.id}));
    db::Take(connection.Execute(
        "INSERT INTO chat_message_attachments (message_id,attachment_id,position,mode) VALUES (?,?,?,?)",
        {message, item.id, static_cast<std::uint64_t>(position), std::string(ModeName(item.mode))}));
  }
}

void ReleaseDrafts(db::MySql::Connection &connection, std::uint64_t message)
{
  db::Take(connection.Execute(
      "UPDATE chat_attachments a JOIN chat_message_attachments r ON r.attachment_id=a.id "
      "SET a.conversation_id=NULL WHERE r.message_id=? AND NOT EXISTS ("
      "SELECT 1 FROM chat_message_attachments other WHERE other.attachment_id=a.id AND other.message_id<>?)",
      {message, message}));
}
} // namespace attachments
