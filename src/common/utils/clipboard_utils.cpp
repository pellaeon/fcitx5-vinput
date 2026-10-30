#include "common/utils/clipboard_utils.h"

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <spawn.h>
#include <string_view>
#include <sys/mman.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern char** environ;

namespace vinput::clipboard {
namespace {

class ScopedFd {
public:
  explicit ScopedFd(int fd) : fd_(fd) {}
  ~ScopedFd() {
    if (fd_ >= 0) {
      close(fd_);
    }
  }
  ScopedFd(const ScopedFd&) = delete;
  ScopedFd& operator=(const ScopedFd&) = delete;
  ScopedFd(ScopedFd&&) = delete;
  ScopedFd& operator=(ScopedFd&&) = delete;

  [[nodiscard]] int get() const { return fd_; }

private:
  int fd_;
};

bool Fail(std::string* error, const std::string& message) {
  if (error) {
    *error = message;
  }
  return false;
}

bool HasEnvironment(const char* name) {
  const char* value = std::getenv(name);
  return value && *value;
}

int SpawnHelper(char* const argv[], int input_fd, int null_fd, pid_t* pid) {
  // A compositor's dedicated input-method connection belongs to Fcitx alone.
  // libwayland prefers WAYLAND_SOCKET over WAYLAND_DISPLAY, even for stale fds.
  std::vector<std::string> environment_storage;
  for (char** entry = environ; entry && *entry; ++entry) {
    if (!std::string_view(*entry).starts_with("WAYLAND_SOCKET=")) {
      environment_storage.emplace_back(*entry);
    }
  }
  std::vector<char*> environment;
  environment.reserve(environment_storage.size() + 1);
  for (auto& entry : environment_storage) {
    environment.push_back(entry.data());
  }
  environment.push_back(nullptr);

  posix_spawn_file_actions_t actions;
  int result = posix_spawn_file_actions_init(&actions);
  if (result != 0) {
    return result;
  }
  result = posix_spawn_file_actions_adddup2(&actions, input_fd, STDIN_FILENO);
  if (result == 0) {
    result = posix_spawn_file_actions_adddup2(&actions, null_fd, STDOUT_FILENO);
  }
  if (result == 0) {
    result = posix_spawn_file_actions_adddup2(&actions, null_fd, STDERR_FILENO);
  }

  posix_spawnattr_t attributes;
  const int attr_result = posix_spawnattr_init(&attributes);
  if (result == 0) {
    result = attr_result;
  }
  if (attr_result == 0) {
    if (result == 0) {
      result = posix_spawnattr_setpgroup(&attributes, 0);
    }
    if (result == 0) {
      result = posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
    }
    if (result == 0) {
      result = posix_spawnp(pid, argv[0], &actions, &attributes, argv, environment.data());
    }
    posix_spawnattr_destroy(&attributes);
  }
  posix_spawn_file_actions_destroy(&actions);
  return result;
}

} // namespace

bool CopyToClipboard(const std::string& text, std::string* error) {
  if (error) {
    error->clear();
  }
  if (text.empty()) {
    return Fail(error, "Clipboard text is empty.");
  }

  const bool wayland = HasEnvironment("WAYLAND_DISPLAY");
  if (!wayland) {
    const char* session_type = std::getenv("XDG_SESSION_TYPE");
    if ((session_type && std::string_view(session_type) == "wayland") ||
        !HasEnvironment("DISPLAY")) {
      return Fail(error, "No clipboard display is available.");
    }
  }

  // A regular anonymous file avoids SIGPIPE when a helper rejects its input.
  const ScopedFd input(memfd_create("vinput-clipboard", MFD_CLOEXEC));
  if (input.get() < 0) {
    return Fail(error, "Could not create clipboard input.");
  }
  std::size_t offset = 0;
  while (offset < text.size()) {
    const ssize_t written = write(input.get(), text.data() + offset, text.size() - offset);
    if (written < 0 && errno == EINTR) {
      continue;
    }
    if (written <= 0) {
      return Fail(error, "Could not write clipboard input.");
    }
    offset += static_cast<std::size_t>(written);
  }
  if (lseek(input.get(), 0, SEEK_SET) < 0) {
    return Fail(error, "Could not rewind clipboard input.");
  }

  const ScopedFd null_output(open("/dev/null", O_WRONLY | O_CLOEXEC));
  if (null_output.get() < 0) {
    return Fail(error, "Could not redirect clipboard helper output.");
  }
  char wayland_command[] = "wl-copy";
  char type_option[] = "--type";
  char mime_type[] = "text/plain;charset=utf-8";
  char* wayland_argv[] = {wayland_command, type_option, mime_type, nullptr};
  char x11_command[] = "xclip";
  char selection_option[] = "-selection";
  char selection[] = "clipboard";
  char input_option[] = "-in";
  char* x11_argv[] = {x11_command, selection_option, selection, input_option, nullptr};

  pid_t pid = -1;
  const int spawn_result =
      SpawnHelper(wayland ? wayland_argv : x11_argv, input.get(), null_output.get(), &pid);
  if (spawn_result != 0) {
    return Fail(error,
                std::string("Could not start clipboard helper: ") + std::strerror(spawn_result));
  }

  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  for (;;) {
    int status = 0;
    const pid_t waited = waitpid(pid, &status, WNOHANG);
    if (waited == pid) {
      if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        return true;
      }
      return Fail(error, "Clipboard helper failed.");
    }
    if (waited < 0 && errno != EINTR) {
      return Fail(error, "Could not wait for clipboard helper.");
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      // Also stop any descendants created before a failed startup completed.
      kill(-pid, SIGKILL);
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
      }
      return Fail(error, "Clipboard helper timed out.");
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

} // namespace vinput::clipboard
