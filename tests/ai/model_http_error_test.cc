#include "ai/src/ModelHttpError.hpp"

#include <gtest/gtest.h>

namespace
{
using ai::ErrorCode;
using ai::detail::ClassifyModelHttpError;
using Json = nlohmann::json;

void ExpectError(long status, const Json &body, ErrorCode expected, bool reasoning_prefix = false,
                 bool transfer_complete = true)
{
  SCOPED_TRACE(status);
  SCOPED_TRACE(body.dump());
  EXPECT_EQ(ClassifyModelHttpError(status, body, reasoning_prefix, transfer_complete), expected);
}

TEST(ModelHttpError, MapsHttpStatusAndKeepsTheRequestByteLimitSeparate)
{
  const Json context{{"error", {{"code", "context_length_exceeded"}, {"message", "private-detail"}}}};
  ExpectError(401, context, ErrorCode::Authentication);
  ExpectError(403, context, ErrorCode::Authentication);
  ExpectError(429, context, ErrorCode::RateLimited);
  ExpectError(413, context, ErrorCode::ResourceLimit);
  ExpectError(503, context, ErrorCode::Upstream);
  ExpectError(302, context, ErrorCode::Upstream);
}

TEST(ModelHttpError, ClassifiesContextWindowRejectionsByCodeOrMessage)
{
  ExpectError(400, {{"error", {{"code", "context_length_exceeded"}}}}, ErrorCode::ContextLengthExceeded);
  for (const char *phrase : {"maximum CONTEXT length", "invalid CONTEXT_LENGTH",
                             "past the Context Window", "Prompt is too long"})
    ExpectError(422, {{"error", {{"message", phrase}}}}, ErrorCode::ContextLengthExceeded);
  ExpectError(400, Json::parse("invalid-json", nullptr, false), ErrorCode::Upstream);
  ExpectError(400, Json::array(), ErrorCode::Upstream);
  ExpectError(400, Json::object(), ErrorCode::Upstream);
  ExpectError(400, {{"error", "CONTEXT LENGTH"}}, ErrorCode::Upstream);
  ExpectError(400, {{"error", {{"code", 123}, {"message", false}}}}, ErrorCode::Upstream);
  ExpectError(400, {{"error", {{"message", "private-detail"}}}}, ErrorCode::Upstream);
}

TEST(ModelHttpError, RequiresACompletedReasoningPrefixRequestForPrefixRejections)
{
  const Json prefix_error{{"error", {{"code", "unsupported_reasoning_prefix"}}}};
  ExpectError(400, prefix_error, ErrorCode::UnsupportedReasoningPrefix, true);
  ExpectError(422, {{"error", {{"code", "reasoning_prefix_unsupported"}}}}, ErrorCode::UnsupportedReasoningPrefix, true);
  ExpectError(400, {{"error", {{"message", "reasoning_content is NOT SUPPORTED"}}}},
              ErrorCode::UnsupportedReasoningPrefix, true);
  ExpectError(422, {{"error", {{"message", "UNSUPPORTED reasoning prefix"}}}},
              ErrorCode::UnsupportedReasoningPrefix, true);
  ExpectError(422, {{"error", {{"message", "reasoning prefix is required"}}}}, ErrorCode::Upstream, true);
  ExpectError(422, {{"error", {{"message", "unsupported format"}}}}, ErrorCode::Upstream, true);
  ExpectError(422, {{"error", {{"code", "unknown_prefix"}}}}, ErrorCode::Upstream, true);
  ExpectError(401, prefix_error, ErrorCode::Authentication, true);
  ExpectError(400, prefix_error, ErrorCode::Upstream);
  ExpectError(400, prefix_error, ErrorCode::Upstream, true, false);

  const Json both{{"error", {{"code", "context_length_exceeded"}, {"message", "unsupported reasoning prefix"}}}};
  ExpectError(400, both, ErrorCode::UnsupportedReasoningPrefix, true);
  ExpectError(400, both, ErrorCode::ContextLengthExceeded);
  ExpectError(400, both, ErrorCode::ContextLengthExceeded, true, false);
}
} // namespace
