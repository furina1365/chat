#pragma once

#include "Output.hpp"
#include "auth/Types.hpp"

#include <optional>
#include <variant>

namespace ai { class ModelManager; }
namespace auth { class Auth; }
namespace history { class History; }
namespace attachments { class Store; }
namespace quota { class Ledger; }

namespace generation
{
namespace detail { class LeaseRenewer; }

bool CanContinue(const ai::ModelManager &models, const history::Message &message);

struct ModelSelection
{
  std::string provider;
  std::string model;
  std::optional<std::string> reasoning_effort;

  history::GenerationModel Resolve(bool supports_effort) const;
};

struct Send
{
  ModelSelection model;
  std::string content;
  // 省略表示纯文本。显式指定附件时必须有一至四项。
  std::optional<std::vector<attachments::Selection>> attachments;
};
struct Regenerate
{
  ModelSelection model;
  history::MessageId question;
};
struct Continue
{
  history::MessageId answer;
  std::string revision;
};
struct Command
{
  history::ConversationId conversation;
  std::string request_id;
  std::variant<Send, Regenerate, Continue> action;
};

struct QueueFull {};

class Generation
{
public:
  Generation(auth::Auth &auth, history::History &history, const ai::ModelManager &models,
             const quota::Ledger &quota, attachments::Store &attachments, runtime::Submit submit);

  // 同步准入失败抛出对应的业务错误。提交后所有结果通过 output 交付。
  void Start(const auth::AuthContext &actor, const Command &command, std::shared_ptr<Output> output) const;
  bool Stop(const auth::AuthContext &actor, history::ConversationId conversation, const std::string &request_id) const;

private:
  auth::Auth &auth_;
  history::History &history_;
  const ai::ModelManager &models_;
  const quota::Ledger &quota_;
  attachments::Store &attachments_;
  runtime::Submit submit_;
  std::shared_ptr<detail::LeaseRenewer> leases_;
};
} // namespace generation
