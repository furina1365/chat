#pragma once

#include <string>
#include <vector>

namespace auth::detail
{
  void ValidateSiteverifyToken(const std::string &token);
  void ValidateSiteverifyResponse(const std::string &body, const std::string &action,
                                  const std::vector<std::string> &hostnames);
} // namespace auth::detail
