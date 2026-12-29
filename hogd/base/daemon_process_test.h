#pragma once

#include <sys/wait.h>
// NOLINTNEXTLINE(modernize-deprecated-headers)
#include <signal.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "hogd/base/log.h"

namespace hogd {

// Forks a production hog-* binary, captures combined stdout/stderr, and
// SIGKILLs it. Used by component-restart tests that must exercise the real
// process image rather than an in-process server object.
class DaemonProcess {
public:
  static constexpr auto kDefaultStartupTimeout = std::chrono::seconds(30);
  static constexpr auto kShutdownTimeout = std::chrono::seconds(5);

  [[nodiscard]] static std::expected<DaemonProcess, std::string>
  start(const char *binary, const std::vector<std::string> &args)
  {
    // Build argv in the parent. After fork() in a multithreaded test
    // process (RpcServer worker threads), the child may only use
    // async-signal-safe calls until execv.
    std::vector<std::string> argv_storage;
    argv_storage.reserve(args.size() + 1);
    argv_storage.emplace_back(binary);
    argv_storage.insert(argv_storage.end(), args.begin(), args.end());
    std::vector<char *> argv;
    argv.reserve(argv_storage.size() + 1);
    for (std::string &arg : argv_storage) {
      argv.push_back(arg.data());
    }
    argv.push_back(nullptr);

    int log_pipe[2];
    if (pipe(log_pipe) != 0) {
      return std::unexpected(errno_message("pipe", errno));
    }

    const pid_t pid = fork();
    if (pid < 0) {
      const int saved = errno;
      close(log_pipe[0]);
      close(log_pipe[1]);
      return std::unexpected(errno_message("fork", saved));
    }
    if (pid == 0) {
      close(log_pipe[0]);
      if (dup2(log_pipe[1], STDOUT_FILENO) < 0 ||
          dup2(log_pipe[1], STDERR_FILENO) < 0) {
        _exit(127);
      }
      close(log_pipe[1]);
      execv(argv[0], argv.data());
      _exit(127);
    }

    close(log_pipe[1]);
    return DaemonProcess(pid, log_pipe[0]);
  }

  DaemonProcess(DaemonProcess &&other) noexcept
    : pid_(other.pid_), logs_(std::move(other.logs_))
  {
    other.pid_ = -1;
  }

  DaemonProcess &operator=(DaemonProcess &&other) noexcept
  {
    if (this != &other) {
      reset();
      pid_ = other.pid_;
      logs_ = std::move(other.logs_);
      other.pid_ = -1;
    }
    return *this;
  }

  ~DaemonProcess() { reset(); }

  DaemonProcess(const DaemonProcess &) = delete;
  DaemonProcess &operator=(const DaemonProcess &) = delete;

  [[nodiscard]] testing::AssertionResult wait_until_log_contains(
      std::string_view needle,
      std::chrono::milliseconds timeout = kDefaultStartupTimeout)
  {
    CHECK_PTR(logs_.get());
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    std::unique_lock lock(logs_->mu);
    while (logs_->text.find(needle) == std::string::npos) {
      if (!logs_->error.empty()) {
        return testing::AssertionFailure() << logs_->error;
      }
      if (logs_->eof) {
        return testing::AssertionFailure()
               << std::format("process exited before matching '{}': {}", needle,
                              logs_->text);
      }
      if (logs_->cv.wait_until(lock, deadline) == std::cv_status::timeout) {
        if (logs_->text.find(needle) != std::string::npos) {
          break;
        }
        return testing::AssertionFailure()
               << std::format("timed out waiting for '{}': {}", needle,
                              logs_->text);
      }
    }
    return testing::AssertionSuccess();
  }

  [[nodiscard]] std::expected<std::uint16_t, std::string>
  require_port(std::string_view key) const
  {
    CHECK_PTR(logs_.get());
    std::lock_guard lock(logs_->mu);
    const std::string marker = std::format("PORT {}=", key);
    const std::size_t pos = logs_->text.find(marker);
    if (pos == std::string::npos) {
      return std::unexpected(
          std::format("missing {} in process log: {}", marker, logs_->text));
    }
    const char *const digits = logs_->text.data() + pos + marker.size();
    std::uint16_t port = 0;
    if (std::from_chars(digits, logs_->text.data() + logs_->text.size(), port)
                .ec != std::errc{} ||
        port == 0) {
      return std::unexpected(std::format("invalid port in {}", marker));
    }
    return port;
  }

  [[nodiscard]] testing::AssertionResult kill_unclean()
  {
    CHECK_GT(pid_, 0);
    if (kill(pid_, SIGKILL) != 0 && errno != ESRCH) {
      return testing::AssertionFailure()
             << errno_message("kill SIGKILL", errno);
    }
    const std::expected<int, std::string> status =
        wait_for_exit(kShutdownTimeout);
    if (!status) {
      return testing::AssertionFailure() << status.error();
    }
    if (!WIFSIGNALED(*status) || WTERMSIG(*status) != SIGKILL) {
      return testing::AssertionFailure()
             << std::format("process did not die from SIGKILL (status={})",
                            *status);
    }
    return testing::AssertionSuccess();
  }

  // Waits for the process to exit on its own with this code. Fails if a signal
  // killed it instead (an abort, say).
  [[nodiscard]] testing::AssertionResult exits_with(int code)
  {
    CHECK_GT(pid_, 0);
    const std::expected<int, std::string> status =
        wait_for_exit(kDefaultStartupTimeout);
    if (!status) {
      return testing::AssertionFailure() << status.error();
    }
    if (!WIFEXITED(*status) || WEXITSTATUS(*status) != code) {
      return testing::AssertionFailure()
             << std::format("process did not exit with code {} (status={})",
                            code, *status);
    }
    return testing::AssertionSuccess();
  }

private:
  static constexpr std::size_t kMaxLogBytes = 256 * 1024;

  struct LogState {
    int fd = -1;
    std::mutex mu;
    std::condition_variable cv;
    std::string text;
    std::string error;
    bool eof = false;
    std::thread reader;

    ~LogState()
    {
      if (reader.joinable()) {
        reader.join();
      }
      if (fd >= 0) {
        close(fd);
        fd = -1;
      }
    }
  };

  static std::string errno_message(std::string_view operation, int err)
  {
    return std::format("{}: {}", operation,
                       std::generic_category().message(err));
  }

  static void run_reader(LogState *state)
  {
    char buffer[1024];
    for (;;) {
      const ssize_t count = read(state->fd, buffer, sizeof(buffer));
      if (count < 0) {
        if (errno == EINTR) {
          continue;
        }
        std::lock_guard lock(state->mu);
        state->error = errno_message("read", errno);
        state->eof = true;
        state->cv.notify_all();
        return;
      }
      std::lock_guard lock(state->mu);
      if (count == 0) {
        state->eof = true;
        state->cv.notify_all();
        return;
      }
      const auto room = kMaxLogBytes > state->text.size()
                            ? kMaxLogBytes - state->text.size()
                            : 0;
      if (room > 0) {
        state->text.append(buffer,
                           std::min(static_cast<std::size_t>(count), room));
      }
      state->cv.notify_all();
    }
  }

  DaemonProcess(pid_t pid, int log_fd)
    : pid_(pid), logs_(std::make_unique<LogState>())
  {
    logs_->fd = log_fd;
    logs_->reader = std::thread(&DaemonProcess::run_reader, logs_.get());
  }

  void reset()
  {
    if (pid_ > 0) {
      kill(pid_, SIGKILL);
      int status = 0;
      while (waitpid(pid_, &status, 0) < 0 && errno == EINTR) {
      }
      pid_ = -1;
    }
    logs_.reset();
  }

  std::expected<int, std::string>
  wait_for_exit(std::chrono::milliseconds timeout)
  {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    for (;;) {
      int status = 0;
      const pid_t result = waitpid(pid_, &status, WNOHANG);
      if (result == pid_) {
        pid_ = -1;
        if (logs_ && logs_->reader.joinable()) {
          logs_->reader.join();
        }
        return status;
      }
      if (result < 0) {
        if (errno == EINTR) {
          continue;
        }
        return std::unexpected(errno_message("waitpid", errno));
      }
      if (std::chrono::steady_clock::now() >= deadline) {
        return std::unexpected<std::string>("process did not exit in time");
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }

  pid_t pid_ = -1;
  std::unique_ptr<LogState> logs_;
};

} // namespace hogd
