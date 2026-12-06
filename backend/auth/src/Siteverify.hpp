#pragma once

#include <string>
#include <vector>

namespace auth { struct TurnstileConfig; }

namespace auth::detail
{
  std::string Siteverify(const std::string &url, const TurnstileConfig &config, const std::string &token);
  void ValidateSiteverifyToken(const std::string &token);
  void ValidateSiteverifyResponse(const std::string &body, const std::string &action,
                                  const std::vector<std::string> &hostnames);
} // namespace auth::detail
