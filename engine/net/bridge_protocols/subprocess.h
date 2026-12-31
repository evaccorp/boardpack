#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace bp::bridge {

enum class ReadLineStatus {
  kOk,
  kTimeout,
  kCancelled,
  kEof,
};

// Cross-platform (Windows + POSIX) non-blocking subprocess runner with
// dedicated stdout/stderr reader threads, timeout + cancellation support, and
// clean non-hanging termination.
class Subprocess {
 public:
  Subprocess() = default;
  ~Subprocess();

  Subprocess(const Subprocess&) = delete;
  Subprocess& operator=(const Subprocess&) = delete;

  bool Start(const std::vector<std::string>& argv, std::string& out_err);

  // Writes line + '\n' atomically under an internal write mutex.
  bool WriteLine(std::string_view line);

  // Reads one stdout line (stripped of trailing '\r' and '\n').
  // timeout_ms <= 0 waits indefinitely until data, EOF, or cancellation.
  ReadLineStatus ReadLine(std::string& out_line, int64_t timeout_ms,
                          const std::atomic<bool>* cancel_flag = nullptr);

  // Wakes any thread currently blocked in ReadLine immediately.
  void NotifyCancel();

  // Resets the internal cancel wake latch before a new wait cycle.
  void ClearCancel();

  // Closes stdin, waits up to graceful_wait_ms for clean exit, then force-kills
  // and joins reader threads without hanging.
  void Terminate(int64_t graceful_wait_ms = 250);

  // Returns true if the child process was started and has not yet exited.
  bool IsAlive() const;

  // Returns recent captured stderr lines (for diagnostics on crash/error).
  std::string RecentStderr() const;

 private:
  void StdoutLoop();
  void StderrLoop();
  void CloseStdinLocked();

  mutable std::mutex state_mu_;
  bool started_ = false;
  mutable bool exited_ = false;
  std::atomic<bool> stopping_{false};
  std::atomic<bool> internal_cancel_{false};

  std::mutex write_mu_;

  std::mutex stdout_mu_;
  std::condition_variable stdout_cv_;
  std::deque<std::string> stdout_lines_;
  bool stdout_eof_ = false;

  mutable std::mutex stderr_mu_;
  std::deque<std::string> stderr_lines_;
  size_t stderr_bytes_ = 0;

  std::thread stdout_thread_;
  std::thread stderr_thread_;

#ifdef _WIN32
  void* proc_handle_ = nullptr;
  void* job_handle_ = nullptr;
  void* stdin_write_ = nullptr;
  void* stdout_read_ = nullptr;
  void* stderr_read_ = nullptr;
#else
  int pid_ = -1;
  int stdin_write_ = -1;
  int stdout_read_ = -1;
  int stderr_read_ = -1;
#endif
};

}  // namespace bp::bridge
