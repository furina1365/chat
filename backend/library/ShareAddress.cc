#include "ShareAddress.hpp"

#include "net/InetAddress.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <curl/curl.h>
#include <ifaddrs.h>
#include <memory>
#include <net/if.h>
#include <stdexcept>
#include <utility>

namespace library
{
namespace
{
std::string Part(CURLU *url, CURLUPart part, unsigned flags = 0)
{
  char *raw = nullptr;
  const auto result = curl_url_get(url, part, &raw, flags);
  const auto text = std::unique_ptr<char, decltype(&curl_free)>(raw, curl_free);
  return result == CURLUE_OK && text ? std::string(text.get()) : std::string{};
}

bool LanAddress(const sockaddr *address)
{
  if (address->sa_family == AF_INET)
  {
    const auto ipv4 = ntohl(reinterpret_cast<const sockaddr_in *>(address)->sin_addr.s_addr);
    return ipv4 != INADDR_ANY && ipv4 != INADDR_BROADCAST && (ipv4 >> 24) != 127 &&
           (ipv4 >> 16) != 0xa9fe && !IN_MULTICAST(ipv4);
  }
  if (address->sa_family == AF_INET6)
  {
    const auto &ipv6 = reinterpret_cast<const sockaddr_in6 *>(address)->sin6_addr;
    return !IN6_IS_ADDR_UNSPECIFIED(&ipv6) && !IN6_IS_ADDR_LOOPBACK(&ipv6) &&
           !IN6_IS_ADDR_LINKLOCAL(&ipv6) && !IN6_IS_ADDR_MULTICAST(&ipv6) && !IN6_IS_ADDR_V4MAPPED(&ipv6);
  }
  return false;
}

bool VirtualInterface(std::string_view name)
{
  for (const std::string_view prefix : {"docker", "br-", "virbr", "veth", "tun", "tap", "tailscale"})
    if (name.substr(0, prefix.size()) == prefix) return true;
  return false;
}
}

std::string ParseShareBaseUrl(const std::string &url)
{
  if (url.empty()) return {};
  const auto invalid = [] {
    throw std::runtime_error("library.share_base_url must be an HTTP(S) origin with a valid host and port");
  };
  if (url.find("://") == url.npos || url.find_first_of("?#\\") != url.npos ||
      std::any_of(url.begin(), url.end(), [](unsigned char ch) { return ch <= 32 || ch == 127; }))
    invalid();
  const auto handle = std::unique_ptr<CURLU, decltype(&curl_url_cleanup)>(curl_url(), curl_url_cleanup);
  if (!handle || curl_url_set(handle.get(), CURLUPART_URL, url.c_str(), CURLU_DISALLOW_USER) != CURLUE_OK)
    invalid();
  const auto scheme = Part(handle.get(), CURLUPART_SCHEME);
  const auto host = Part(handle.get(), CURLUPART_HOST);
  if ((scheme != "http" && scheme != "https") || host.empty() ||
      Part(handle.get(), CURLUPART_PATH) != "/" || Part(handle.get(), CURLUPART_PORT) == "0" ||
      !Part(handle.get(), CURLUPART_ZONEID).empty())
    invalid();
  const auto port = Part(handle.get(), CURLUPART_PORT, CURLU_NO_DEFAULT_PORT);
  return scheme + "://" + host + (port.empty() ? "" : ":" + port);
}

bool IsLocalShareAuthority(std::string_view authority)
{
  const auto scheme = authority.find("://");
  if (scheme != authority.npos) authority.remove_prefix(scheme + 3);
  std::string host;
  if (!authority.empty() && authority.front() == '[')
  {
    const auto close = authority.find(']');
    if (close == authority.npos) return false;
    host = authority.substr(1, close - 1);
  }
  else
    host = authority.substr(0, authority.find(':'));
  if (!host.empty() && host.back() == '.') host.pop_back();
  for (auto &ch : host)
    if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';

  in_addr ipv4{};
  if (inet_pton(AF_INET, host.c_str(), &ipv4) == 1)
    return ipv4.s_addr == INADDR_ANY || (ntohl(ipv4.s_addr) >> 24) == 127;
  in6_addr ipv6{};
  if (inet_pton(AF_INET6, host.c_str(), &ipv6) == 1)
    return IN6_IS_ADDR_UNSPECIFIED(&ipv6) || IN6_IS_ADDR_LOOPBACK(&ipv6) ||
           (IN6_IS_ADDR_V4MAPPED(&ipv6) && ipv6.s6_addr[12] == 127);
  constexpr std::string_view local_domain = ".localhost";
  return host == "localhost" || (host.size() > local_domain.size() &&
      host.compare(host.size() - local_domain.size(), local_domain.size(), local_domain) == 0);
}

std::vector<std::string> LanShareOrigins(const std::string &listen_host, std::uint16_t port)
{
  const InetAddress listen(port, listen_host);
  if (!listen.IsValid()) return {};
  const auto ip = listen.GetIp();
  if (ip != "0.0.0.0" && ip != "::")
    return LanAddress(listen.GetSockAddrPtr()) ?
        std::vector<std::string>{"http://" + listen.GetIpAndPort()} : std::vector<std::string>{};

  ifaddrs *entries = nullptr;
  if (getifaddrs(&entries) != 0) return {};
  const auto owner = std::unique_ptr<ifaddrs, decltype(&freeifaddrs)>(entries, freeifaddrs);
  std::vector<std::string> origins;
  for (const auto *entry = owner.get(); entry; entry = entry->ifa_next)
  {
    const auto *address = entry->ifa_addr;
    if (!(entry->ifa_flags & IFF_UP) || (entry->ifa_flags & IFF_LOOPBACK) ||
        !address || address->sa_family != listen.GetFamily() || VirtualInterface(entry->ifa_name) ||
        !LanAddress(address))
      continue;
    auto local = address->sa_family == AF_INET ?
        InetAddress(*reinterpret_cast<const sockaddr_in *>(address)) :
        InetAddress(*reinterpret_cast<const sockaddr_in6 *>(address));
    local.SetPort(port);
    auto origin = "http://" + local.GetIpAndPort();
    if (std::find(origins.begin(), origins.end(), origin) == origins.end())
      origins.push_back(std::move(origin));
  }
  return origins;
}
} // namespace library
