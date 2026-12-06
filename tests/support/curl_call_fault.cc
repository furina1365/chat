#include "curl_call_fault.hpp"

extern "C" CURLcode __real_curl_global_init(long flags);
extern "C" CURLU *__real_curl_url();
extern "C" CURLUcode __real_curl_url_get(const CURLU *url, CURLUPart part, char **content, unsigned int flags);
extern "C" CURLUcode __real_curl_url_set(CURLU *url, CURLUPart part, const char *content, unsigned int flags);
extern "C" CURL *__real_curl_easy_init();
extern "C" char *__real_curl_easy_escape(CURL *curl, const char *text, int length);
extern "C" CURLMcode __real_curl_multi_add_handle(CURLM *multi, CURL *easy);
extern "C" CURLMcode __real_curl_multi_perform(CURLM *multi, int *running);
extern "C" CURLMcode __real_curl_multi_poll(CURLM *multi, struct curl_waitfd extra_fds[],
                                           unsigned int extra_nfds, int timeout_ms, int *numfds);
extern "C" CURLMsg *__real_curl_multi_info_read(CURLM *multi, int *messages);

extern "C" CURLcode __wrap_curl_global_init(long flags)
{
  if (chat::test::CurlCallFault::Consume(std::monostate{}))
    return CURLE_FAILED_INIT;
  return __real_curl_global_init(flags);
}

extern "C" CURLU *__wrap_curl_url()
{
  if (chat::test::CurlCallFault::Consume(chat::test::CurlUrlCall::Create))
    return nullptr;
  return __real_curl_url();
}

extern "C" CURLUcode __wrap_curl_url_get(const CURLU *url, CURLUPart part, char **content, unsigned int flags)
{
  if (chat::test::CurlCallFault::Consume(part))
    return CURLUE_OUT_OF_MEMORY;
  return __real_curl_url_get(url, part, content, flags);
}

extern "C" CURLUcode __wrap_curl_url_set(CURLU *url, CURLUPart part, const char *content, unsigned int flags)
{
  if (part == CURLUPART_PATH && chat::test::CurlCallFault::Consume(chat::test::CurlUrlCall::SetPath))
    return CURLUE_OUT_OF_MEMORY;
  return __real_curl_url_set(url, part, content, flags);
}

extern "C" CURL *__wrap_curl_easy_init()
{
  if (chat::test::CurlCallFault::Consume(chat::test::CurlEasyCall::Create))
    return nullptr;
  return __real_curl_easy_init();
}

extern "C" char *__wrap_curl_easy_escape(CURL *curl, const char *text, int length)
{
  if (chat::test::CurlCallFault::Consume(chat::test::CurlEasyCall::Escape))
    return nullptr;
  return __real_curl_easy_escape(curl, text, length);
}

extern "C" CURLMcode __wrap_curl_multi_add_handle(CURLM *multi, CURL *easy)
{
  if (chat::test::CurlCallFault::Consume(chat::test::CurlMultiCall::AddHandle))
    return CURLM_OUT_OF_MEMORY;
  return __real_curl_multi_add_handle(multi, easy);
}

extern "C" CURLMcode __wrap_curl_multi_perform(CURLM *multi, int *running)
{
  using chat::test::CurlCallFault;
  using chat::test::CurlMultiCall;
  if (CurlCallFault::Consume(CurlMultiCall::Perform))
    return CURLM_INTERNAL_ERROR;
  if (CurlCallFault::Pending(CurlMultiCall::Poll))
  {
    // Keep the transfer pending without network I/O so the caller reaches curl_multi_poll.
    *running = 1;
    return CURLM_OK;
  }
  if (CurlCallFault::Pending(CurlMultiCall::ReadCompletion))
  {
    *running = 0;
    return CURLM_OK;
  }
  return __real_curl_multi_perform(multi, running);
}

extern "C" CURLMcode __wrap_curl_multi_poll(CURLM *multi, struct curl_waitfd extra_fds[],
                                           unsigned int extra_nfds, int timeout_ms, int *numfds)
{
  if (chat::test::CurlCallFault::Consume(chat::test::CurlMultiCall::Poll))
    return CURLM_INTERNAL_ERROR;
  return __real_curl_multi_poll(multi, extra_fds, extra_nfds, timeout_ms, numfds);
}

extern "C" CURLMsg *__wrap_curl_multi_info_read(CURLM *multi, int *messages)
{
  if (chat::test::CurlCallFault::Consume(chat::test::CurlMultiCall::ReadCompletion))
  {
    *messages = 0;
    return nullptr;
  }
  return __real_curl_multi_info_read(multi, messages);
}
