#pragma once

#include <curl/curl.h>

#include <atomic>
#include <cstdlib>
#include <string.h>

namespace chat::test
{
// Install in a fresh child before any libcurl call. C++ allocations stay available
// so the caller can still construct and return its error.
struct CurlAllocationFault
{
  inline static std::atomic<bool> fail{false};
  inline static std::atomic<bool> fail_next_calloc{false};

  static bool Install()
  {
    return curl_global_init_mem(CURL_GLOBAL_DEFAULT,
        [](std::size_t size) { return fail.load() ? nullptr : std::malloc(size); },
        std::free,
        [](void *ptr, std::size_t size) { return fail.load() ? nullptr : std::realloc(ptr, size); },
        [](const char *text) { return fail.load() ? nullptr : strdup(text); },
        [](std::size_t count, std::size_t size) {
          return fail.load() || fail_next_calloc.exchange(false) ? nullptr : std::calloc(count, size);
        })
        == CURLE_OK;
  }
};
} // namespace chat::test
