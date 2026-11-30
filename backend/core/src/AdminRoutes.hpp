#pragma once
#include "Api.hpp"

namespace chat
{
void RegisterAdminRoutes(HttpRouter &router, auth::Auth &auth, SubmitTask submit, SubmitTask submit_turnstile,
                         AuthHttpConfig config, bool turnstile_enabled);
}
