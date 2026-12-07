#include "Extract.hpp"
#include "Types.hpp"

#include "nlohmann/json.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <spawn.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <fcntl.h>

namespace attachments
{
namespace
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
constexpr std::uint32_t max_edge = 8192;
constexpr std::uint64_t max_pixels = 20'000'000;
constexpr int max_ocr_pages = 12;

[[noreturn]] void Unreadable()
{
  throw Error{ErrorCode::Unreadable, "无法读取附件内容，请检查文件是否损坏或加密。"};
}

void CheckDimensions(std::uint32_t width, std::uint32_t height)
{
  if (!width || !height) Unreadable();
  if (width > max_edge || height > max_edge || static_cast<std::uint64_t>(width) * height > max_pixels)
    throw Error{ErrorCode::TooLarge, "图片超过 8192 像素边长或 2000 万像素。"};
}

unsigned char Byte(std::string_view file, std::size_t index)
{ return static_cast<unsigned char>(file[index]); }

std::uint32_t BigEndian(std::string_view file, std::size_t index, std::size_t length)
{
  std::uint32_t result = 0;
  for (std::size_t i = 0; i < length; ++i) result = (result << 8) | Byte(file, index + i);
  return result;
}

void CheckJpeg(std::string_view file)
{
  for (std::size_t i = 2; i + 4 <= file.size();)
  {
    if (Byte(file, i++) != 0xff) break;
    while (i < file.size() && Byte(file, i) == 0xff) ++i;
    if (i + 2 >= file.size()) break;
    const auto marker = Byte(file, i++);
    if (marker == 0xda || marker == 0xd9) break;
    const auto length = BigEndian(file, i, 2);
    if (length < 2 || length > file.size() - i) break;
    if (marker >= 0xc0 && marker <= 0xcf && marker != 0xc4 && marker != 0xc8 && marker != 0xcc)
    {
      if (length < 8) break;
      CheckDimensions(BigEndian(file, i + 5, 2), BigEndian(file, i + 3, 2));
      return;
    }
    i += length;
  }
  Unreadable();
}

bool IsTextName(std::string_view name)
{
  std::string lower(name);
  for (auto &c : lower) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  if (lower == "makefile" || lower == "dockerfile") return true;
  const auto dot = lower.rfind('.');
  if (dot == lower.npos) return false;
  constexpr std::string_view extensions[] = {
      ".txt", ".text", ".md", ".markdown", ".rst", ".log", ".csv", ".tsv", ".json", ".jsonl", ".yaml", ".yml",
      ".xml", ".html", ".css", ".scss", ".js", ".mjs", ".cjs", ".jsx", ".ts", ".tsx", ".py", ".c", ".cc",
      ".cpp", ".cxx", ".h", ".hh", ".hpp", ".rs", ".go", ".java", ".kt", ".kts", ".sh", ".bash", ".rb", ".php",
      ".sql", ".toml", ".ini", ".conf", ".vue", ".swift", ".proto", ".cmake", ".lua"};
  return std::find(std::begin(extensions), std::end(extensions), std::string_view(lower).substr(dot)) !=
      std::end(extensions);
}

std::string CleanText(std::string_view text)
{
  if (text.substr(0, 3) == "\xef\xbb\xbf") text.remove_prefix(3);
  if (text.size() > MaxTextBytes)
    throw Error{ErrorCode::TooLarge, "附件提取后的文字超过 64 KiB，请拆分后上传。"};
  for (const unsigned char c : text)
    if ((c < 32 && c != '\t' && c != '\r' && c != '\n' && c != '\f') || c == 127)
      Unreadable();
  try { nlohmann::json(std::string(text)).dump(); }
  catch (const nlohmann::json::type_error &) { Unreadable(); }
  auto first = text.find_first_not_of(" \r\n\t\f");
  if (first == text.npos) return "";
  return std::string(text);
}

class Workspace
{
public:
  explicit Workspace(std::string_view bytes)
  {
    auto pattern = (fs::temp_directory_path() / "chat-extract-XXXXXX").string();
    if (!::mkdtemp(pattern.data()))
      throw Error{ErrorCode::Unavailable, "暂时无法创建附件处理目录。"};
    directory_ = pattern;
    std::ofstream input(Path("input"), std::ios::binary);
    input.write(bytes.data(), bytes.size());
    input.close();
    if (!input)
    {
      Remove();
      throw Error{ErrorCode::Unavailable, "暂时无法读取上传的附件。"};
    }
  }
  ~Workspace() { Remove(); }
  Workspace(const Workspace &) = delete;
  Workspace &operator=(const Workspace &) = delete;

  fs::path Path(const char *name) const { return directory_ / name; }
  const fs::path &Directory() const { return directory_; }

private:
  void Remove() const
  {
    std::error_code error;
    fs::remove_all(directory_, error);
  }
  fs::path directory_;
};

class SpawnActions
{
public:
  SpawnActions()
  {
    if (posix_spawn_file_actions_init(&actions_) != 0) Fail();
  }
  ~SpawnActions() { posix_spawn_file_actions_destroy(&actions_); }
  SpawnActions(const SpawnActions &) = delete;
  SpawnActions &operator=(const SpawnActions &) = delete;

  posix_spawn_file_actions_t *Redirect(const fs::path &output)
  {
    if (posix_spawn_file_actions_addopen(&actions_, STDIN_FILENO, "/dev/null", O_RDONLY, 0) != 0 ||
        posix_spawn_file_actions_addopen(&actions_, STDOUT_FILENO, output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600) != 0 ||
        posix_spawn_file_actions_addopen(&actions_, STDERR_FILENO, "/dev/null", O_WRONLY, 0) != 0 ||
        posix_spawn_file_actions_addclosefrom_np(&actions_, 3) != 0)
      Fail();
    return &actions_;
  }

  [[noreturn]] static void Fail()
  { throw Error{ErrorCode::Unavailable, "附件提取工具暂不可用。"}; }

private:
  posix_spawn_file_actions_t actions_{};
};

std::string ReadOutput(const fs::path &path, std::size_t max_size)
{
  std::ifstream input(path, std::ios::binary);
  if (!input) Unreadable();
  std::string result(max_size + 1, '\0');
  input.read(result.data(), static_cast<std::streamsize>(result.size()));
  if (input.bad()) Unreadable();
  result.resize(input.gcount());
  if (result.size() > max_size)
    throw Error{ErrorCode::TooLarge, "附件提取结果过大，请拆分文件后再试。"};
  return result;
}

std::string Run(const Workspace &workspace, const std::vector<std::string> &command,
                Clock::time_point deadline, const std::atomic<bool> &cancel,
                std::size_t max_output = MaxTextBytes)
{
  if (cancel.load() || Clock::now() >= deadline)
    throw Error{ErrorCode::Unavailable, "附件提取已取消或超时，请重试。"};
  std::vector<std::string> args{"prlimit", "--as=536870912", "--cpu=12", "--fsize=8388608", "--"};
  args.insert(args.end(), command.begin(), command.end());
  std::vector<char *> argv;
  for (auto &arg : args) argv.push_back(arg.data());
  argv.push_back(nullptr);
  const auto *path = std::getenv("PATH");
  std::string child_path = std::string("PATH=") + (path ? path : "/usr/bin:/bin");
  std::string locale = "LC_ALL=C";
  std::string thread_limit = "OMP_THREAD_LIMIT=1";
  const auto *tessdata = std::getenv("TESSDATA_PREFIX");
  std::string child_tessdata = std::string("TESSDATA_PREFIX=") + (tessdata ? tessdata : "");
  char *environment[] = {child_path.data(), locale.data(), thread_limit.data(),
                         tessdata ? child_tessdata.data() : nullptr, nullptr};
  const auto output = workspace.Path("stdout");
  SpawnActions actions;
  pid_t pid;
  if (posix_spawnp(&pid, argv.front(), actions.Redirect(output), nullptr, argv.data(), environment) != 0)
    SpawnActions::Fail();
  int status = 0;
  for (;;)
  {
    const auto waited = waitpid(pid, &status, WNOHANG);
    if (waited == pid) break;
    if (waited < 0 && errno != EINTR) SpawnActions::Fail();
    if (cancel.load() || Clock::now() >= deadline)
    {
      kill(pid, SIGKILL);
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
      throw Error{ErrorCode::Unavailable, "附件提取已取消或超时，请重试。"};
    }
    std::this_thread::sleep_for(20ms);
  }
  if (WIFEXITED(status) && (WEXITSTATUS(status) == 126 || WEXITSTATUS(status) == 127))
    SpawnActions::Fail();
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) Unreadable();
  return ReadOutput(output, max_output);
}

std::int32_t PageCount(const Workspace &workspace, Clock::time_point deadline, const std::atomic<bool> &cancel)
{
  const auto info = Run(workspace, {"pdfinfo", workspace.Path("input").string()}, deadline, cancel);
  const auto field = info.find("\nPages:");
  if (field == info.npos) Unreadable();
  const auto first = info.find_first_not_of(" \t", field + 7);
  if (first == info.npos) Unreadable();
  std::int32_t pages = 0;
  const auto parsed = std::from_chars(info.data() + first, info.data() + info.size(), pages);
  if (parsed.ec != std::errc{} || pages <= 0) Unreadable();
  return pages;
}

std::string OcrImage(const Workspace &workspace, const fs::path &image, Clock::time_point deadline,
                     const std::atomic<bool> &cancel)
{
  return CleanText(Run(workspace, {"tesseract", image.string(), "stdout", "-l", "chi_sim+eng"}, deadline, cancel));
}
} // namespace

Prepared Prepare(std::string_view name, std::string_view content, const std::atomic<bool> &cancel)
{
  if (content.empty()) throw Error{ErrorCode::Unreadable, "附件内容为空。"};
  if (content.size() > MaxFileBytes) throw Error{ErrorCode::TooLarge, "单个附件最多 5 MiB。"};
  if (content.substr(0, 8) == "\x89PNG\r\n\x1a\n")
  {
    if (content.size() < 33 || BigEndian(content, 8, 4) != 13 || content.substr(12, 4) != "IHDR") Unreadable();
    CheckDimensions(BigEndian(content, 16, 4), BigEndian(content, 20, 4));
    return {"image/png", ""};
  }
  if (content.substr(0, 2) == "\xff\xd8")
  {
    CheckJpeg(content);
    return {"image/jpeg", ""};
  }
  if (content.substr(0, 5) == "%PDF-")
  {
    Workspace workspace(content);
    return {"application/pdf", CleanText(Run(workspace,
        {"pdftotext", "-layout", "-enc", "UTF-8", workspace.Path("input").string(), "-"},
        Clock::now() + 15s, cancel))};
  }
  if (!IsTextName(name))
    throw Error{ErrorCode::UnsupportedFormat, "请选择文本、代码、PDF、PNG 或 JPEG 文件。"};
  auto text = CleanText(content);
  if (text.empty()) throw Error{ErrorCode::NoText, "附件中没有可读文字。"};
  return {"text/plain", std::move(text)};
}

std::string Recognize(const std::string &mime_type, std::string_view content, const std::atomic<bool> &cancel)
{
  Workspace workspace(content);
  const auto deadline = Clock::now() + 45s;
  std::string text;
  if (mime_type == "application/pdf")
  {
    const auto pages = PageCount(workspace, deadline, cancel);
    if (pages > max_ocr_pages)
      throw Error{ErrorCode::TooLarge, "扫描件每次最多识别 12 页，请拆分 PDF 后再试。"};
    Run(workspace, {"pdftoppm", "-png", "-gray", "-scale-to", "1800", workspace.Path("input").string(),
                    workspace.Path("page").string()}, deadline, cancel);
    std::vector<fs::path> images;
    for (const auto &entry : fs::directory_iterator(workspace.Directory()))
      if (entry.path().extension() == ".png") images.push_back(entry.path());
    if (images.size() != static_cast<std::size_t>(pages)) Unreadable();
    std::sort(images.begin(), images.end());
    for (const auto &image : images)
    {
      auto page = OcrImage(workspace, image, deadline, cancel);
      if (page.empty()) continue;
      if (!text.empty()) text += "\n\n";
      text += page;
      if (text.size() > MaxTextBytes)
        throw Error{ErrorCode::TooLarge, "附件提取后的文字超过 64 KiB，请拆分后上传。"};
    }
  }
  else
    text = OcrImage(workspace, workspace.Path("input"), deadline, cancel);
  if (text.empty()) throw Error{ErrorCode::NoText, "未识别到文字，可以换一张清晰的图片或使用支持图片的模型。"};
  return text;
}
} // namespace attachments
