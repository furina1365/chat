#pragma once

#include "http/Http.hpp"

#include <filesystem>

namespace chat::detail
{
void ServeFrontendFile(const HttpRequest &request, const std::shared_ptr<HttpResponse> &response,
                       const std::filesystem::path &frontend);
}
