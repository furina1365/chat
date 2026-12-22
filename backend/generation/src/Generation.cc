#include "generation/Generation.hpp"
#include "ModelRequest.hpp"
#include "Admission.hpp"
#include "Execution.hpp"
#include "ai/ModelManager.hpp"
#include "attachments/Store.hpp"
#include "auth/Auth.hpp"
#include "common/Crypto.hpp"
#include "history/History.hpp"
#include "quota/Ledger.hpp"

#include <nlohmann/json.hpp>

namespace generation
{
namespace
{
template<class T, class Error>
T Take(std::variant<T, Error> result)
{
  if (auto *error = std::get_if<Error>(&result)) throw *error;
  return std::get<T>(std::move(result));
}
} // namespace

history::GenerationModel ModelSelection::Resolve(bool supports_effort) const
{
  if (reasoning_effort && (!supports_effort || (*reasoning_effort != "high" && *reasoning_effort != "max")))
    throw std::invalid_argument("reasoning_effort");
  return {provider, model, reasoning_effort.value_or(supports_effort ? "high" : "")};
}

Generation::Generation(auth::Auth &auth, history::History &history, const ai::ModelManager &models,
                       const quota::Ledger &quota, attachments::Store &attachments, runtime::Submit submit)
    : auth_(auth), history_(history), models_(models), quota_(quota), attachments_(attachments),
      submit_(std::move(submit)),
      leases_(std::make_shared<detail::LeaseRenewer>(history.lease(), [&history](const auto &ref) {
        return history.RenewLease(ref);
      }))
{}

bool Generation::Stop(const auth::AuthContext &actor, history::ConversationId conversation,
                      const std::string &request_id) const
{
  if (!history::IsRequestId(request_id)) throw std::invalid_argument("request_id");
  return leases_->RequestStop(actor.user_id, conversation, request_id);
}

void Generation::Start(const auth::AuthContext &actor, const Command &command, std::shared_ptr<Output> output) const
{
  const auto &action = command.action;
  const auto conversation = command.conversation;
  const auto &request_id = command.request_id;
  const auto *continuation = std::get_if<Continue>(&action);
  const ai::ModelClient *client = nullptr;
  const auto rejection = quota_.Check(actor.user_id);
  const bool credential_enabled = auth_.ChatCredentialEnabled();
  auth::ChatAdmission admission{conversation, request_id, {}};
  auth::Status credential_check;
  // 由历史事务在排除幂等回放之后调用，已有结果不受当前额度限制。
  const auto allow_new = [&](const history::GenerationModel &model, const std::string &digest, bool admitted) {
    if (credential_enabled)
    {
      admission.action_digest = crypto::Hash(nlohmann::json::array(
          {digest, model.provider, model.model, model.reasoning_effort}).dump());
      admission.already_admitted = admitted;
      credential_check = auth_.CheckChatCredential(actor, admission);
    }
    return !rejection && !std::holds_alternative<auth::Error>(credential_check);
  };
  auto result = [&] {
    if (continuation)
      return history_.Continue(actor.user_id, conversation, continuation->answer, continuation->revision, request_id,
          [&](const history::Message &message) {
            client = detail::PrefixClient(models_, message);
            return client != nullptr;
          }, allow_new, [&] { return client && client->SupportsImageInput(); });
    const auto *send = std::get_if<Send>(&action);
    const auto &selection = send ? send->model : std::get<Regenerate>(action).model;
    client = models_.Find(selection.provider, selection.model);
    if (!client) throw std::invalid_argument("model");
    const auto model = selection.Resolve(client->SupportsReasoningEffort());
    if (send)
    {
      if (send->attachments && (send->attachments->empty() || send->attachments->size() > attachments::MaxPerMessage))
        throw history::Error{history::ErrorCode::InvalidRequest, "每条消息可发送一至四个附件。"};
      const std::vector<attachments::Selection> no_files;
      return history_.BeginTurn(actor.user_id, conversation, request_id, send->content, model,
                                allow_new, send->attachments ? *send->attachments : no_files, client->SupportsImageInput());
    }
    return history_.Regenerate(actor.user_id, conversation, std::get<Regenerate>(action).question,
                               request_id, model, allow_new, client->SupportsImageInput());
  }();
  if (const auto *error = std::get_if<history::Error>(&result);
      error && error->code == history::ErrorCode::AdmissionRejected)
  {
    Take(std::move(credential_check));
    if (rejection) return output->Reject(*rejection);
  }
  auto turn = Take(std::move(result));
  if (!turn.created) return output->Replay(turn, continuation != nullptr, credential_enabled);

  const auto &assistant = turn.assistant_message;
  const history::GenerationRef ref{actor.user_id, conversation, assistant.id, assistant.generation_id};
  const auto &cancel = output->cancellation.token;
  std::shared_ptr<detail::LeaseRenewer::Handle> lease;
  detail::PendingTurn pending{credential_enabled, false, !turn.user_message.attachments.empty()};
  try
  {
    if (cancel->load())
    {
      if (credential_enabled)
        throw history::Error{history::ErrorCode::Unavailable, "请求在入队前已取消。"};
      return detail::FinishInterrupted(history_, ref, assistant, false, *output);
    }
    lease = detail::LeaseRenewer::Track(leases_, ref, cancel, credential_enabled);
    auto messages = Take(history_.ModelContext(actor.user_id, conversation, turn.user_message.id));
    auto request = detail::BuildModelRequest(assistant, continuation != nullptr, std::move(messages),
        attachments_.Load(actor.user_id, conversation, turn.user_message.attachments));
    pending.prepared = true;

    runtime::Task authorize;
    if (credential_enabled)
      authorize = [&] {
        // 扣减凭证前重新确认 SQL 所有权，授权期间继续续租。
        Take(history_.RenewLease(ref));
        if (cancel->load() || lease->ManualStopRequested())
          throw history::Error{history::ErrorCode::Unavailable, "请求在入队前已取消。"};
        Take(auth_.AdmitChat(actor, admission));
        lease->CommitAdmission();
      };
    detail::Enqueue(submit_, output, authorize,
        [&history = history_, &quota = quota_, ref, turn, client, request = std::move(request),
         lease, credential_enabled](Output &out) {
          detail::Execute(history, quota, ref, turn, *client, request, out, *lease, credential_enabled);
        });
  }
  catch (...)
  {
    const auto recovery = pending.OnFailure([&] {
      if (lease) lease->Stop();
      return cancel->load();
    });
    if (recovery == detail::Recovery::Restore)
    {
      Take(history_.RestoreUnadmittedTurn(ref, turn));
      if (lease) lease->Stop();
    }
    else if (recovery == detail::Recovery::Interrupt)
      detail::FinishInterrupted(history_, ref, assistant, lease && lease->ManualStopRequested(), *output);
    else
      history_.Finish(ref, {1, history::MessageState::Failed, assistant.content, assistant.reasoning,
                            assistant.finish_reason, "请求未开始生成，请重试。"});
    throw;
  }
}
} // namespace generation
