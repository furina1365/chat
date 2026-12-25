#pragma once

#include "http/Http.hpp"

#include <filesystem>
#include <map>

namespace chat::detail
{
class FrontendFiles
{
public:
  enum class Mode { OnDemand, Preload };

  FrontendFiles(std::filesystem::path root, Mode mode);
  void Serve(const HttpRequest &request, const std::shared_ptr<HttpResponse> &response) const;

private:
  std::filesystem::path root_;
  std::map<std::string, std::string> bodies_;
};
}
