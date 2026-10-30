#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#include "common/utils/clipboard_utils.h"

namespace {

void Expect(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

class ScopedEnvironment {
public:
  explicit ScopedEnvironment(std::vector<std::string> names) {
    for (auto& name : names) {
      const char* value = std::getenv(name.c_str());
      saved_.emplace_back(std::move(name),
                          value ? std::optional<std::string>(value) : std::nullopt);
    }
  }
  ~ScopedEnvironment() {
    for (const auto& [name, value] : saved_) {
      if (value) {
        setenv(name.c_str(), value->c_str(), 1);
      } else {
        unsetenv(name.c_str());
      }
    }
  }
  ScopedEnvironment(const ScopedEnvironment&) = delete;
  ScopedEnvironment& operator=(const ScopedEnvironment&) = delete;
  ScopedEnvironment(ScopedEnvironment&&) = delete;
  ScopedEnvironment& operator=(ScopedEnvironment&&) = delete;

private:
  std::vector<std::pair<std::string, std::optional<std::string>>> saved_;
};

class Sandbox {
public:
  Sandbox() {
    std::string pattern =
        (std::filesystem::temp_directory_path() / "vinput-clipboard-test-XXXXXX").string();
    const char* created = mkdtemp(pattern.data());
    Expect(created != nullptr, "Could not create clipboard test directory");
    path = created;
    const auto executable = std::filesystem::read_symlink("/proc/self/exe");
    std::filesystem::create_symlink(executable, path / "wl-copy");
    std::filesystem::create_symlink(executable, path / "xclip");
    std::filesystem::create_directory(path / "empty");
  }
  ~Sandbox() {
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }
  Sandbox(const Sandbox&) = delete;
  Sandbox& operator=(const Sandbox&) = delete;
  Sandbox(Sandbox&&) = delete;
  Sandbox& operator=(Sandbox&&) = delete;

  std::filesystem::path path;
};

int RunFakeHelper(int argc, char* argv[]) {
  const char* capture = std::getenv("VINPUT_CLIPBOARD_TEST_CAPTURE");
  const char* mode = std::getenv("VINPUT_CLIPBOARD_TEST_MODE");
  if (!capture || !mode) {
    return 90;
  }
  if (std::getenv("WAYLAND_SOCKET") != nullptr) {
    return 93;
  }
  if (std::string(mode) == "fail") {
    // Exit without reading stdin to exercise early failure safely.
    return 17;
  }
  const std::filesystem::path directory(capture);
  {
    std::ofstream arguments(directory / "args");
    arguments << std::filesystem::path(argv[0]).filename().string() << '\n';
    for (int index = 1; index < argc; ++index) {
      arguments << argv[index] << '\n';
    }
    std::ofstream input(directory / "input", std::ios::binary);
    input << std::cin.rdbuf();
  }
  if (std::filesystem::read_symlink("/proc/self/fd/1") != "/dev/null" ||
      std::filesystem::read_symlink("/proc/self/fd/2") != "/dev/null") {
    return 91;
  }
  if (std::string(mode) == "timeout") {
    std::this_thread::sleep_for(std::chrono::seconds(10));
    return 0;
  }
  if (std::string(mode) == "background") {
    const pid_t child = fork();
    if (child < 0) {
      return 92;
    }
    if (child == 0) {
      // Keep all three standard descriptors open like a clipboard owner.
      std::this_thread::sleep_for(std::chrono::seconds(10));
      _exit(0);
    }
    std::ofstream(directory / "background-pid") << child;
  }
  return 0;
}

void RunTests() {
  const ScopedEnvironment environment({"PATH", "WAYLAND_DISPLAY", "WAYLAND_SOCKET", "DISPLAY",
                                       "XDG_SESSION_TYPE", "VINPUT_CLIPBOARD_TEST_CAPTURE",
                                       "VINPUT_CLIPBOARD_TEST_MODE"});
  const Sandbox sandbox;
  setenv("PATH", sandbox.path.c_str(), 1);
  setenv("VINPUT_CLIPBOARD_TEST_CAPTURE", sandbox.path.c_str(), 1);
  setenv("VINPUT_CLIPBOARD_TEST_MODE", "capture", 1);
  setenv("WAYLAND_DISPLAY", "wayland-test", 1);
  setenv("WAYLAND_SOCKET", "999999", 1);
  setenv("DISPLAY", ":9999", 1);
  setenv("XDG_SESSION_TYPE", "wayland", 1);

  const std::string text = "你好 🎤\n$(do not execute) `also literal` --text\n";
  std::string error = "previous failure";
  Expect(vinput::clipboard::CopyToClipboard(text, &error), "Wayland copy should succeed");
  Expect(error.empty(), "Successful copy should clear the diagnostic");
  Expect(std::getenv("WAYLAND_SOCKET") && std::string(std::getenv("WAYLAND_SOCKET")) == "999999",
         "Clipboard child must not change the parent's dedicated Wayland socket environment");
  Expect(ReadFile(sandbox.path / "args") == "wl-copy\n--type\ntext/plain;charset=utf-8\n",
         "Wayland should use wl-copy with an explicit UTF-8 MIME type");
  Expect(ReadFile(sandbox.path / "input") == text, "Clipboard stdin must preserve UTF-8 exactly");

  unsetenv("WAYLAND_DISPLAY");
  setenv("XDG_SESSION_TYPE", "x11", 1);
  Expect(vinput::clipboard::CopyToClipboard(text), "X11 copy should succeed");
  Expect(ReadFile(sandbox.path / "args") == "xclip\n-selection\nclipboard\n-in\n",
         "X11 should target the ordinary clipboard");
  Expect(ReadFile(sandbox.path / "input") == text, "X11 stdin must preserve the text exactly");

  std::filesystem::remove(sandbox.path / "input");
  setenv("XDG_SESSION_TYPE", "wayland", 1);
  Expect(!vinput::clipboard::CopyToClipboard(text, &error),
         "A Wayland session without WAYLAND_DISPLAY must not copy through XWayland");
  Expect(!std::filesystem::exists(sandbox.path / "input"),
         "Unavailable display must not run a tool");
  unsetenv("XDG_SESSION_TYPE");
  unsetenv("DISPLAY");
  Expect(!vinput::clipboard::CopyToClipboard(text), "A headless session must fail");

  setenv("WAYLAND_DISPLAY", "wayland-test", 1);
  Expect(!vinput::clipboard::CopyToClipboard(""), "Empty input must leave the clipboard unchanged");
  Expect(!std::filesystem::exists(sandbox.path / "input"), "Empty input must not run a tool");
  setenv("PATH", (sandbox.path / "empty").c_str(), 1);
  Expect(!vinput::clipboard::CopyToClipboard(text, &error), "Missing clipboard helper must fail");
  Expect(!error.empty() && error.find(text) == std::string::npos,
         "Clipboard failure diagnostic must not disclose the transcript");
  setenv("PATH", sandbox.path.c_str(), 1);

  setenv("VINPUT_CLIPBOARD_TEST_MODE", "fail", 1);
  Expect(!vinput::clipboard::CopyToClipboard(std::string(262144, 'x')),
         "A helper that exits without reading stdin must fail without SIGPIPE");

  setenv("VINPUT_CLIPBOARD_TEST_MODE", "timeout", 1);
  auto started = std::chrono::steady_clock::now();
  Expect(!vinput::clipboard::CopyToClipboard(text, &error), "A stalled helper must time out");
  Expect(error.find("timed out") != std::string::npos, "Timeout should have a useful diagnostic");
  Expect(std::chrono::steady_clock::now() - started < std::chrono::seconds(5),
         "Clipboard helper startup must have a bounded wait");

  setenv("VINPUT_CLIPBOARD_TEST_MODE", "background", 1);
  started = std::chrono::steady_clock::now();
  const bool copied = vinput::clipboard::CopyToClipboard(text);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  const auto child = static_cast<pid_t>(std::stol(ReadFile(sandbox.path / "background-pid")));
  const bool owner_alive = kill(child, 0) == 0;
  kill(child, SIGKILL);
  Expect(copied, "A helper that backgrounds its clipboard owner should succeed");
  Expect(owner_alive, "Successful copy must keep the background clipboard owner alive");
  Expect(elapsed < std::chrono::seconds(2), "Copy must not wait for the background owner to exit");
}

} // namespace

int main(int argc, char* argv[]) {
  const auto name = std::filesystem::path(argv[0]).filename();
  if (name == "wl-copy" || name == "xclip") {
    return RunFakeHelper(argc, argv);
  }
  try {
    RunTests();
    std::cout << "Clipboard tests passed\n";
    return 0;
  } catch (const std::exception& exception) {
    std::cerr << exception.what() << '\n';
    return 1;
  }
}
