#pragma once

#include "auth/Types.hpp"
#include <string>

namespace db { class Redis; }
namespace auth { struct Config; }

namespace auth::detail
{
  class Turnstile
  {
  public:
    Turnstile(db::Redis &redis, const Config &config);
    void Verify(const std::string &token, const std::string &action) const;
    ChatCredential Issue(const AuthContext &context, const std::string &turnstile_token) const;
    void Authorize(const AuthContext &context, const std::string &token, const ChatAdmission &admission, bool debit) const;
    void RetainAdmission(UserId user, const ChatAdmission &admission, bool retryable) const;

  private:
    std::string VerifyToken(const std::string &token, const std::string &action) const;
    std::string AdmissionKey(UserId user, const ChatAdmission &admission) const;
    db::Redis &redis_;
    const Config &config_;
    const std::string challenge_prefix_, credential_prefix_, admission_prefix_;
    const std::string url_;
  };
}
