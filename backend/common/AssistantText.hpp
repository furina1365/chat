#pragma once

#include <cstddef>
#include <string_view>

namespace chat
{
  // Combined UTF-8 bytes of the assistant's reply and reasoning in history.
  inline constexpr std::size_t kMaxAssistantTextBytes = 4 * 1024 * 1024;

  // Match the browser's String.trim() whitespace set without changing stored UTF-8 bytes.
  inline bool HasMeaningfulText(std::string_view text)
  {
    constexpr std::string_view unicode_whitespace[] = {
      u8"\u00a0", u8"\u1680", u8"\u2000", u8"\u2001", u8"\u2002", u8"\u2003", u8"\u2004",
      u8"\u2005", u8"\u2006", u8"\u2007", u8"\u2008", u8"\u2009", u8"\u200a", u8"\u2028",
      u8"\u2029", u8"\u202f", u8"\u205f", u8"\u3000", u8"\ufeff"
    };
    while (!text.empty())
    {
      const auto next = static_cast<unsigned char>(text.front());
      if (next == ' ' || (next >= '\t' && next <= '\r'))
      {
        text.remove_prefix(1);
        continue;
      }
      if (next < 0x80) return true;
      std::size_t whitespace_bytes = 0;
      for (const auto space : unicode_whitespace)
      {
        if (text.substr(0, space.size()) == space)
        {
          whitespace_bytes = space.size();
          break;
        }
      }
      if (!whitespace_bytes) return true;
      text.remove_prefix(whitespace_bytes);
    }
    return false;
  }
}
