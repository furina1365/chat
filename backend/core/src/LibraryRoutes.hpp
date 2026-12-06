#pragma once

#include "Api.hpp"

namespace library { class Library; }

namespace chat
{
void RegisterLibraryRoutes(HttpRouter &router, auth::Auth &auth, library::Library &library,
                           const SubmitTask &submit, const AuthHttpConfig &http, const ServerConfig &config);
} // namespace chat
