#include "Frontend.hpp"
#include "common/BuildInfo.hpp"

#include <nlohmann/json.hpp>
#include <fstream>
#include <optional>
#include <string_view>
#include <utility>

namespace
{
  using Json = nlohmann::json;

  void Reject(const std::shared_ptr<HttpResponse> &response,
              const std::string &status, const std::string &message)
  {
    response->Reply(status, Json{{"error", message}}.dump());
  }

  bool HasVersionQuery(const std::string &full_path, std::size_t query_pos)
  {
    if (query_pos == std::string::npos)
      return false;
    std::size_t pos = query_pos + 1;
    while (pos < full_path.size())
    {
      const auto amp = full_path.find('&', pos);
      const auto end = amp == std::string::npos ? full_path.size() : amp;
      if (end - pos > 2 && full_path.compare(pos, 2, "v=") == 0)
        return true;
      if (amp == std::string::npos)
        break;
      pos = amp + 1;
    }
    return false;
  }

  void InsertBuildTag(std::string &html)
  {
    constexpr std::string_view marker = "<!-- CHAT_BUILD_TAG -->";
    static const std::string tag = []
    {
      std::string escaped;
      for (const char ch : build::Tag())
      {
        switch (ch)
        {
          case '&': escaped += "&amp;"; break;
          case '<': escaped += "&lt;"; break;
          case '>': escaped += "&gt;"; break;
          default: escaped += ch; break;
        }
      }
      return escaped;
    }();

    for (auto pos = html.find(marker); pos != std::string::npos; pos = html.find(marker, pos + tag.size()))
      html.replace(pos, marker.size(), tag);
  }

  struct Asset
  {
    std::string filename;
    std::string content_type;
  };
  const std::map<std::string, Asset> files{
      {"/", {"index.html", "text/html; charset=utf-8"}},
      {"/index.html", {"index.html", "text/html; charset=utf-8"}},
      {"/admin", {"admin.html", "text/html; charset=utf-8"}},
      {"/admin/", {"admin.html", "text/html; charset=utf-8"}},
      {"/src/admin.js", {"src/admin.js", "text/javascript; charset=utf-8"}},
      {"/src/admin.css", {"src/admin.css", "text/css; charset=utf-8"}},
      {"/src/app.js", {"src/app.js", "text/javascript; charset=utf-8"}},
      {"/src/styles.css", {"src/styles.css", "text/css; charset=utf-8"}},
      {"/src/library-tools.css", {"src/library-tools.css", "text/css; charset=utf-8"}},
      {"/vendor/markdown.js", {"vendor/markdown.js", "text/javascript; charset=utf-8"}},
      {"/vendor/library-tools.js", {"vendor/library-tools.js", "text/javascript; charset=utf-8"}},
      {"/vendor/katex.css", {"vendor/katex.css", "text/css; charset=utf-8"}},
      {"/assets/coast-day.webp", {"assets/coast-day.webp", "image/webp"}},
      {"/assets/coast-day-sm.webp", {"assets/coast-day-sm.webp", "image/webp"}},
      {"/assets/coast-night.webp", {"assets/coast-night.webp", "image/webp"}},
      {"/assets/coast-night-sm.webp", {"assets/coast-night-sm.webp", "image/webp"}},
      {"/favicon.svg", {"favicon.svg", "image/svg+xml"}}};

  bool IsFont(const std::string &name)
  {
    return name.rfind("KaTeX_", 0) == 0 && name.size() >= 12 &&
           name.compare(name.size() - 6, 6, ".woff2") == 0 && name.find("..") == name.npos &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-.") == name.npos;
  }

  std::optional<std::string> ReadAsset(const std::filesystem::path &root, const std::string &filename,
                                       std::size_t limit = std::string::npos)
  {
    const auto path = root / filename;
    std::error_code error;
    const auto size = std::filesystem::file_size(path, error);
    if (error || size > limit) return std::nullopt;
    std::ifstream file(path, std::ios::binary);
    if (!file) return std::nullopt;
    std::string body(size, '\0');
    if (!file.read(body.data(), body.size()) || file.peek() != std::ifstream::traits_type::eof() || file.bad())
      return std::nullopt;
    if (filename == "index.html") InsertBuildTag(body);
    return body;
  }
}

namespace chat::detail
{
  FrontendFiles::FrontendFiles(std::filesystem::path root, Mode mode) : root_(std::move(root))
  {
    if (mode == Mode::OnDemand) return;

    // 只缓存启动时存在的资源。按文件名去重，所有 I/O 线程共享只读正文。
    std::size_t remaining = 8 * 1024 * 1024;
    auto preload = [&](const std::string &filename) {
      if (bodies_.count(filename)) return;
      if (auto body = ReadAsset(root_, filename, remaining); body && body->size() <= remaining)
      {
        remaining -= body->size();
        bodies_.emplace(filename, std::move(*body));
      }
    };
    for (const auto &entry : files) preload(entry.second.filename);

    std::error_code error;
    std::filesystem::directory_iterator fonts(root_ / "vendor/fonts", error);
    for (; !error && fonts != std::filesystem::directory_iterator{}; fonts.increment(error))
    {
      const auto name = fonts->path().filename().string();
      if (IsFont(name)) preload("vendor/fonts/" + name);
    }
  }

  void FrontendFiles::Serve(const HttpRequest &request, const std::shared_ptr<HttpResponse> &response) const
  {
    const auto query_pos = request.path.find('?');
    const auto path = request.path.substr(0, query_pos);
    auto item = files.find(path);
    Asset asset;
    if (item != files.end())
      asset = item->second;
    else if (path.rfind("/c/", 0) == 0 && path.size() > 3 &&
             path.find_first_not_of("0123456789", 3) == path.npos)
      asset = {"index.html", "text/html; charset=utf-8"};
    else if (path.rfind("/vendor/fonts/", 0) == 0)
    {
      const auto name = path.substr(14);
      if (!IsFont(name))
      {
        Reject(response, "404 Not Found", "页面不存在。");
        return;
      }
      asset = {"vendor/fonts/" + name, "font/woff2"};
    }
    else
    {
      Reject(response, "404 Not Found", "页面不存在。");
      return;
    }
    const auto cached = bodies_.find(asset.filename);
    std::optional<std::string> loaded;
    if (cached == bodies_.end())
    {
      loaded = ReadAsset(root_, asset.filename);
      if (!loaded)
      {
        Reject(response, "404 Not Found", "前端文件不存在，请从项目根目录启动。");
        return;
      }
    }
    std::string cache_control = "no-cache";
    if (asset.content_type == "font/woff2")
      cache_control = "public, max-age=604800";
    else if (asset.content_type != "text/html; charset=utf-8" && HasVersionQuery(request.path, query_pos))
      cache_control = "public, max-age=31536000, immutable";
    response->SetHeader("Cache-Control", cache_control);
    response->Reply("200 OK", loaded ? *loaded : cached->second, asset.content_type);
  }
}
