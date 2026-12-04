#pragma once

#include "auth/Types.hpp"

#include <nlohmann/json.hpp>
#include <string>

namespace chat::detail
{
std::string DecodeSearch(const std::string &input);
nlohmann::json AdminUser(const auth::User &user);
}
