#include "ChatAttachmentRoutes.hpp"
#include "FileHttp.hpp"
#include "attachments/Store.hpp"
#include "http/HttpRouter.hpp"

namespace chat
{
void RegisterChatAttachmentRoutes(HttpRouter &router, auth::Auth &auth, attachments::Store &store,
                                  SubmitTask business, SubmitTask extraction, const AuthHttpConfig &config)
{
  using detail::Json;
  const auto handler = [&](SubmitTask submit, AuthenticatedHandler action, RequestBody body = RequestBody::Json) {
    return ApiHandler(auth, std::move(submit), config, Access::Authenticated, std::move(action),
                      SessionRenewal::Refresh, body);
  };
  router.Add("POST", "/api/chat/attachments", handler(extraction, [&store](const auto &context, const auto &request, const auto &response) {
    const auto query = detail::Query(request, {"name", "request_id"});
    const auto id = detail::String(query, "request_id");
    if (!history::IsRequestId(id)) throw std::invalid_argument("upload id");
    const auto file = store.Upload(context.user_id, id, detail::UploadName(query), request.body, *response->cancelToken());
    response->Reply("201 Created", Json{{"attachment", detail::Attachment(file)}}.dump());
  }, RequestBody::Binary), attachments::MaxFileBytes);
  router.Add("GET", "/api/chat/attachments/content", handler(business, [&store](const auto &context, const auto &request, const auto &response) {
    const auto id = detail::Id(detail::Query(request, {"id"}), "id");
    auto [file, bytes] = store.Read(context.user_id, id);
    response->SetHeader("X-Content-Type-Options", "nosniff");
    if (!attachments::IsImage(file.mime_type))
      response->SetHeader("Content-Disposition", detail::DownloadDisposition(file.name));
    response->Reply("200 OK", std::move(bytes), file.mime_type);
  }));
  router.Add("POST", "/api/chat/attachments/extract", handler(extraction, [&store](const auto &context, const auto &request, const auto &response) {
    const auto id = detail::Id(detail::Body(request, {"id"}), "id");
    const auto file = store.Extract(context.user_id, id, *response->cancelToken());
    response->Reply("200 OK", Json{{"attachment", detail::Attachment(file)}}.dump());
  }));
  router.Add("POST", "/api/chat/attachments/discard", handler(business, [&store](const auto &context, const auto &request, const auto &response) {
    const auto id = detail::Id(detail::Body(request, {"id"}), "id");
    store.Discard(context.user_id, id);
    response->Reply("200 OK", "{\"ok\":true}");
  }));
}
} // namespace chat
