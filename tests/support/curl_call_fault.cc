#include "curl_call_fault.hpp"

extern "C" CURLcode __real_curl_global_init(long flags);
extern "C" CURLUcode __real_curl_url_get(const CURLU *url, CURLUPart part, char **content, unsigned int flags);

extern "C" CURLcode __wrap_curl_global_init(long flags)
{
  if (chat::test::CurlCallFault::Consume(std::nullopt))
    return CURLE_FAILED_INIT;
  return __real_curl_global_init(flags);
}

extern "C" CURLUcode __wrap_curl_url_get(const CURLU *url, CURLUPart part, char **content, unsigned int flags)
{
  if (chat::test::CurlCallFault::Consume(part))
    return CURLUE_OUT_OF_MEMORY;
  return __real_curl_url_get(url, part, content, flags);
}
