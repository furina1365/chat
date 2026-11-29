#pragma once

#include <string>

namespace db { class Redis; }
namespace auth { struct TurnstileConfig; }

namespace auth::detail
{
  class Turnstile
  {
  public:
    Turnstile(db::Redis &redis, const TurnstileConfig &config, const std::string &key_namespace);
    void Verify(const std::string &token, const std::string &action) const;

  private:
    db::Redis &redis_;
    const TurnstileConfig &config_;
    const std::string key_prefix_;
    const std::string url_;
  };
}
