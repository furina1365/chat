#include "generation/src/ChatProgress.hpp"

#include <gtest/gtest.h>

namespace
{
using namespace generation::detail;
using namespace std::chrono_literals;

TEST(ChatProgress, PersistsInitialWhitespaceAndFirstMeaningfulOutputBeforeBatching)
{
  const ProgressCheckpoint::Time start;
  ProgressCheckpoint checkpoint(start);
  EXPECT_TRUE(checkpoint.Due(start, 3, "   "));
  checkpoint.Saved(start, 3, "   ");
  EXPECT_FALSE(checkpoint.Due(start + 1ms, 6, "   "));
  EXPECT_TRUE(checkpoint.Due(start + 2ms, 7, "a"));
  checkpoint.Saved(start + 2ms, 7, "a");
  EXPECT_FALSE(checkpoint.Due(start + 3ms, 8, "b"));
}

TEST(ChatProgress, SavesAtElapsedTimeOrByteBoundariesFromTheLastSuccessfulWrite)
{
  const ProgressCheckpoint::Time start;
  ProgressCheckpoint checkpoint(start);
  checkpoint.Saved(start, 10, "first");
  EXPECT_FALSE(checkpoint.Due(start + 249ms, 10 + 32767, "more"));
  EXPECT_TRUE(checkpoint.Due(start + 250ms, 10 + 32767, "more"));
  EXPECT_TRUE(checkpoint.Due(start + 5ms, 10 + 32768, "more"));
  EXPECT_TRUE(checkpoint.Due(start + 6ms, 10 + 32768, "more"));
  checkpoint.Saved(start + 6ms, 10 + 32768, "more");
  EXPECT_FALSE(checkpoint.Due(start + 250ms, 10 + 32770, "more"));
}

TEST(ChatLeasePolicy, BoundsRenewalAndRetryAndDistinguishesLostLeases)
{
  EXPECT_EQ(LeaseRenewInterval(200ms), 100ms);
  EXPECT_EQ(LeaseRenewInterval(900ms), 300ms);
  EXPECT_EQ(LeaseRenewInterval(300s), 60s);
  EXPECT_EQ(LeaseRetryInterval(100ms), 100ms);
  EXPECT_EQ(LeaseRetryInterval(1200ms), 300ms);
  EXPECT_EQ(LeaseRetryInterval(60s), 5s);

  using Code = history::ErrorCode;
  for (auto error : {Code::NotFound, Code::Conflict, Code::InvalidRequest})
    EXPECT_TRUE(IsLeaseLost(error));
  for (auto error : {Code::Timeout, Code::Unavailable, Code::OutcomeUnknown, Code::Internal, Code::AdmissionRejected})
    EXPECT_FALSE(IsLeaseLost(error));
}
} // namespace
