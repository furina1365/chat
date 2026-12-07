#pragma once

#include <atomic>
#include <string>
#include <string_view>

namespace attachments
{
struct Prepared
{
  std::string mime_type;
  std::string text;
};

Prepared Prepare(std::string_view name, std::string_view content, const std::atomic<bool> &cancel);
std::string Recognize(const std::string &mime_type, std::string_view content, const std::atomic<bool> &cancel);
} // namespace attachments
