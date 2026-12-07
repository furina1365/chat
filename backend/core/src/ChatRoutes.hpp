#pragma once

#include "Api.hpp"

namespace ai { class ModelManager; }
namespace attachments { class Store; }
namespace history { class History; }
namespace quota { class Ledger; }

namespace chat
{
// 任务获得队列名额后授权，随后开启 SSE（若启用）并交给 worker。
using SubmitModelTask = std::function<bool(std::function<void()> run, std::function<void()> authorize,
                                          const std::shared_ptr<HttpResponse> &response, bool stream)>;

// 模型列表、聊天和历史接口先通过 Auth 鉴权，再把 user_id 交给业务。
// 认证/数据库任务与模型任务分别投递，开始 SSE 前处理认证及历史保存错误。
void RegisterChatRoutes(HttpRouter &router, auth::Auth &auth,
                        history::History &history, const ai::ModelManager &models, const quota::Ledger &quota,
                        attachments::Store &attachment_store,
                        SubmitTask business_tasks, SubmitModelTask model_tasks,
                        const AuthHttpConfig &config);
} // namespace chat
