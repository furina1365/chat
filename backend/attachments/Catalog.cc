#include "Catalog.hpp"
#include "db/src/Support.hpp"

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
