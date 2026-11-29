#pragma once

#include "Api.hpp"
#include "auth/Config.hpp"

class HttpRouter;

namespace chat
{
void RegisterAuthRoutes(HttpRouter &router, auth::Auth &auth, SubmitTask submit, SubmitTask submit_turnstile,
                        const AuthHttpConfig &config, const auth::Config &auth_config);
} // namespace chat
