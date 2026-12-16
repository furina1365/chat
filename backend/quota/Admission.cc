#include "Admission.hpp"

namespace quota
{
Rejection Unavailable(const db::Error &error)
{
  Rejection rejection{Rejection::Reason::Unavailable, "暂时无法查询 Token 额度，请稍后重试。"};
  rejection.location = error.location.Empty() ? CHAT_NOTIFY_LOC : error.location;
  rejection.db_code = db::FormatDbCode(error);
  rejection.sql_state = error.sql_state;
  return rejection;
}

std::optional<Rejection> Check(const std::function<UsageSnapshot(bool)> &read)
{
  try
  {
    const auto usage = read(false);
    const bool site = usage.site.confirmed_tokens >= usage.site.limit;
    if (!site && usage.personal.confirmed_tokens < usage.personal.limit)
      return std::nullopt;
    Rejection rejection = site
        ? Rejection{Rejection::Reason::SiteLimit, "全站 Token 额度已用完。"}
        : Rejection{Rejection::Reason::PersonalLimit, "个人 Token 额度已用完。"};
    if (site) rejection.location = CHAT_NOTIFY_LOC;
    try
    {
      const auto estimate = read(true);
      rejection.recover_at = (site ? estimate.site : estimate.personal).recover_at;
    }
    catch (const db::Error &) {} // A failed estimate cannot invalidate an admission decision.
    return rejection;
  }
  catch (const db::Error &error) { return Unavailable(error); }
}
} // namespace quota
