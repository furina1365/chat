#pragma once

#include "Api.hpp"

namespace attachments { class Store; }

namespace chat
{
void RegisterChatAttachmentRoutes(HttpRouter &router, auth::Auth &auth, attachments::Store &store,
                                  SubmitTask business, SubmitTask extraction, const AuthHttpConfig &config);
}
