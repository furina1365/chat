#include "common/BuildInfo.hpp"
#include "core/Chat.hpp"
#include "db/Types.hpp"
#include "notify/Notify.hpp"
#include "ServerConfig.hpp"
#include "net/Config.hpp"
#include <iostream>
#include <string>
#include <string_view>

namespace
{
std::string SanitizeStartupFailureSummary(std::string_view message)
{
  constexpr std::string_view safe_prefixes[] = {
      "Database schema is not ready",
      "Import backend/db/migrations/",
      "Failed to read model configuration",
      "Model configuration",
      "Invalid model base_url",
      "base_url",
      "Unknown model API type",
      "Messages requires setting only one of temperature and top_p",
      "Duplicate model provider/model",
  };
  for (const auto prefix : safe_prefixes)
    if (message.rfind(prefix, 0) == 0)
      return std::string(message);
  return "Server startup failed.";
}
} // namespace

int main(int argc, char **argv)
{
  if (argc == 2 && std::string_view(argv[1]) == "--network-backend")
  {
    std::cout << (CHAT_NET_PROACTOR ? "proactor" : "reactor") << '\n';
    return 0;
  }
  if (argc == 2 && std::string_view(argv[1]) == "--version")
  {
    std::cout << build::VersionString() << '\n';
    return 0;
  }
  if (argc != 1)
  {
    std::cerr << "Usage: server [--network-backend | --version] (edit config.json to configure startup)\n";
    return 1;
  }

  ServerConfig config;
  try
  {
    config = LoadServerConfig();
  }
  catch (const std::exception &error)
  {
    std::cerr << error.what() << '\n';
    return 1;
  }

  try
  {
    return RunChatServer(config);
  }
  catch (const std::exception &error)
  {
    std::cerr << error.what() << '\n';
    notify::SendStartupFailure(config.notifications, config.host, config.port,
                               CHAT_NOTIFY_LOC, SanitizeStartupFailureSummary(error.what()));
    return 1;
  }
  catch (const db::Error &error)
  {
    std::cerr << "Database unavailable; startup failed.\n";
    notify::SendStartupFailure(config.notifications, config.host, config.port,
                               error.location.Empty() ? CHAT_NOTIFY_LOC : error.location,
                               "Database unavailable; startup failed.",
                               db::FormatDbCode(error), error.sql_state);
    return 1;
  }
}
