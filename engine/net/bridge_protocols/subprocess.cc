#include "engine/net/bridge_protocols/subprocess.h"

#include <algorithm>
#include <chrono>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace bp::bridge {

namespace {

constexpr size_t kMaxStderrLines = 64;
constexpr size_t kMaxStderrBytes = 16384;
constexpr size_t kReadChunkBytes = 4096;

#ifdef _WIN32

std::wstring Utf8ToWide(std::string_view utf8) {
  if (utf8.empty()) return {};
  const int needed = MultiByteToWideChar(
      CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  if (needed <= 0) return {};
  std::wstring out(static_cast<size_t>(needed), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                      out.data(), needed);
  return out;
}

std::string FormatWin32Error(DWORD err) {
  char* buf = nullptr;
  const DWORD len = FormatMessageA(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
          FORMAT_MESSAGE_IGNORE_INSERTS,
      nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
      reinterpret_cast<LPSTR>(&buf), 0, nullptr);
  std::string msg;
  if (len > 0 && buf != nullptr) {
    msg.assign(buf, len);
    while (!msg.empty() && (msg.back() == '\r' || msg.back() == '\n')) {
      msg.pop_back();
    }
  } else {
    msg = "Win32 error " + std::to_string(err);
  }
  if (buf != nullptr) LocalFree(buf);
  return msg;
}

// Standard Microsoft CommandLineToArgvW quoting rules.
std::wstring QuoteWindowsArg(const std::wstring& arg) {
  if (!arg.empty() &&
      arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
    return arg;
  }
  std::wstring out;
  out.push_back(L'"');
  for (auto it = arg.begin();; ++it) {
    size_t backslashes = 0;
    while (it != arg.end() && *it == L'\\') {
      ++it;
      ++backslashes;
    }
    if (it == arg.end()) {
      out.append(backslashes * 2, L'\\');
      break;
    } else if (*it == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out.push_back(L'"');
    } else {
      out.append(backslashes, L'\\');
      out.push_back(*it);
    }
  }
  out.push_back(L'"');
  return out;
}

std::wstring BuildWindowsCommandLine(const std::vector<std::string>& argv) {
  std::wstring cmd;
  for (size_t i = 0; i < argv.size(); ++i) {
    if (i > 0) cmd.push_back(L' ');
    cmd += QuoteWindowsArg(Utf8ToWide(argv[i]));
  }
  return cmd;
}

#else

void IgnoreSigpipeOnce() {
  static std::once_flag once;
  std::call_once(once, []() { ::signal(SIGPIPE, SIG_IGN); });
}

void SetCloexec(int fd) {
  const int flags = ::fcntl(fd, F_GETFD, 0);
  if (flags >= 0) {
    ::fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
  }
}

void SetNonBlocking(int fd) {
  const int flags = ::fcntl(fd, F_GETFL, 0);
  if (flags >= 0) {
    ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
}

#endif

}  // namespace

Subprocess::~Subprocess() { Terminate(100); }

bool Subprocess::Start(const std::vector<std::string>& argv,
                       std::string& out_err) {
  Terminate(100);

  if (argv.empty() || argv[0].empty()) {
    out_err = "Subprocess argv is empty";
    return false;
  }

  stopping_.store(false, std::memory_order_release);
  internal_cancel_.store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> lk(stdout_mu_);
    stdout_lines_.clear();
    stdout_eof_ = false;
  }
  {
    std::lock_guard<std::mutex> lk(stderr_mu_);
    stderr_lines_.clear();
    stderr_bytes_ = 0;
  }

#ifdef _WIN32
  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  sa.lpSecurityDescriptor = nullptr;

  HANDLE in_r = nullptr, in_w = nullptr;
  HANDLE out_r = nullptr, out_w = nullptr;
  HANDLE err_r = nullptr, err_w = nullptr;

  auto cleanup_pipes = [&]() {
    if (in_r) CloseHandle(in_r);
    if (in_w) CloseHandle(in_w);
    if (out_r) CloseHandle(out_r);
    if (out_w) CloseHandle(out_w);
    if (err_r) CloseHandle(err_r);
    if (err_w) CloseHandle(err_w);
  };

  if (!CreatePipe(&in_r, &in_w, &sa, 0) ||
      !CreatePipe(&out_r, &out_w, &sa, 0) ||
      !CreatePipe(&err_r, &err_w, &sa, 0)) {
    out_err = "CreatePipe failed: " + FormatWin32Error(GetLastError());
    cleanup_pipes();
    return false;
  }

  if (!SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0) ||
      !SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0) ||
      !SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0)) {
    out_err =
        "SetHandleInformation failed: " + FormatWin32Error(GetLastError());
    cleanup_pipes();
    return false;
  }

  std::wstring cmdline = BuildWindowsCommandLine(argv);
  if (cmdline.empty()) {
    out_err = "Failed to construct Windows command line";
    cleanup_pipes();
    return false;
  }

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = in_r;
  si.hStdOutput = out_w;
  si.hStdError = err_w;

  PROCESS_INFORMATION pi{};
  const DWORD flags = CREATE_NO_WINDOW;
  if (!CreateProcessW(nullptr, cmdline.data(), nullptr, nullptr, TRUE, flags,
                      nullptr, nullptr, &si, &pi)) {
    out_err = "CreateProcessW failed for '" + argv[0] +
              "': " + FormatWin32Error(GetLastError());
    cleanup_pipes();
    return false;
  }

  // Parent does not use the child ends of the pipes.
  CloseHandle(in_r);
  CloseHandle(out_w);
  CloseHandle(err_w);
  CloseHandle(pi.hThread);

  // Best-effort job object so grandchildren are cleaned up on Terminate().
  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job != nullptr) {
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION jeli{};
    jeli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jeli,
                                sizeof(jeli)) &&
        AssignProcessToJobObject(job, pi.hProcess)) {
      job_handle_ = job;
    } else {
      CloseHandle(job);
    }
  }

  {
    std::lock_guard<std::mutex> lk(state_mu_);
    proc_handle_ = pi.hProcess;
    stdin_write_ = in_w;
    stdout_read_ = out_r;
    stderr_read_ = err_r;
    started_ = true;
    exited_ = false;
  }
#else
  IgnoreSigpipeOnce();

  int in_pipe[2] = {-1, -1};
  int out_pipe[2] = {-1, -1};
  int err_pipe[2] = {-1, -1};
  auto close_all = [&]() {
    for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1],
                   err_pipe[0], err_pipe[1]}) {
      if (fd >= 0) ::close(fd);
    }
  };

  if (::pipe(in_pipe) != 0 || ::pipe(out_pipe) != 0 || ::pipe(err_pipe) != 0) {
    out_err = std::string("pipe() failed: ") + std::strerror(errno);
    close_all();
    return false;
  }

  for (int fd : {in_pipe[0], in_pipe[1], out_pipe[0], out_pipe[1], err_pipe[0],
                 err_pipe[1]}) {
    SetCloexec(fd);
  }

  // Prepare argv pointers before fork (avoid heap allocation in child).
  std::vector<std::string> argv_copy = argv;
  std::vector<char*> c_argv;
  c_argv.reserve(argv_copy.size() + 1);
  for (auto& s : argv_copy) {
    c_argv.push_back(s.data());
  }
  c_argv.push_back(nullptr);

  const pid_t pid = ::fork();
  if (pid < 0) {
    out_err = std::string("fork() failed: ") + std::strerror(errno);
    close_all();
    return false;
  }

  if (pid == 0) {
    ::dup2(in_pipe[0], STDIN_FILENO);
    ::dup2(out_pipe[1], STDOUT_FILENO);
    ::dup2(err_pipe[1], STDERR_FILENO);
    close_all();
    ::execvp(c_argv[0], c_argv.data());
    ::_exit(127);
  }

  ::close(in_pipe[0]);
  ::close(out_pipe[1]);
  ::close(err_pipe[1]);

  SetNonBlocking(out_pipe[0]);
  SetNonBlocking(err_pipe[0]);

  {
    std::lock_guard<std::mutex> lk(state_mu_);
    pid_ = static_cast<int>(pid);
    stdin_write_ = in_pipe[1];
    stdout_read_ = out_pipe[0];
    stderr_read_ = err_pipe[0];
    started_ = true;
    exited_ = false;
  }
#endif

  stdout_thread_ = std::thread([this]() { StdoutLoop(); });
  stderr_thread_ = std::thread([this]() { StderrLoop(); });
  return true;
}

bool Subprocess::WriteLine(std::string_view line) {
  std::lock_guard<std::mutex> wlk(write_mu_);
#ifdef _WIN32
  HANDLE h = static_cast<HANDLE>(stdin_write_);
  if (h == nullptr) return false;
  std::string payload;
  payload.reserve(line.size() + 1);
  payload.append(line.data(), line.size());
  payload.push_back('\n');

  const char* ptr = payload.data();
  size_t remaining = payload.size();
  while (remaining > 0) {
    const DWORD chunk = static_cast<DWORD>(
        std::min<size_t>(remaining, static_cast<size_t>(65536)));
    DWORD written = 0;
    if (!WriteFile(h, ptr, chunk, &written, nullptr) || written == 0) {
      return false;
    }
    ptr += written;
    remaining -= written;
  }
  return true;
#else
  if (stdin_write_ < 0) return false;
  std::string payload;
  payload.reserve(line.size() + 1);
  payload.append(line.data(), line.size());
  payload.push_back('\n');

  const char* ptr = payload.data();
  size_t remaining = payload.size();
  while (remaining > 0) {
    const ssize_t n = ::write(stdin_write_, ptr, remaining);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    ptr += n;
    remaining -= static_cast<size_t>(n);
  }
  return true;
#endif
}

ReadLineStatus Subprocess::ReadLine(std::string& out_line, int64_t timeout_ms,
                                    const std::atomic<bool>* cancel_flag) {
  out_line.clear();
  const bool has_deadline = (timeout_ms > 0);
  const auto deadline =
      has_deadline
          ? (std::chrono::steady_clock::now() +
             std::chrono::milliseconds(timeout_ms))
          : std::chrono::steady_clock::time_point::max();

  std::unique_lock<std::mutex> lk(stdout_mu_);
  for (;;) {
    if (!stdout_lines_.empty()) {
      out_line = std::move(stdout_lines_.front());
      stdout_lines_.pop_front();
      return ReadLineStatus::kOk;
    }
    if (stdout_eof_) {
      return ReadLineStatus::kEof;
    }
    if (internal_cancel_.load(std::memory_order_acquire) ||
        (cancel_flag != nullptr &&
         cancel_flag->load(std::memory_order_acquire))) {
      return ReadLineStatus::kCancelled;
    }

    auto wait_until = std::chrono::steady_clock::now() +
                      std::chrono::milliseconds(20);
    if (has_deadline) {
      const auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        return ReadLineStatus::kTimeout;
      }
      if (deadline < wait_until) {
        wait_until = deadline;
      }
    }
    stdout_cv_.wait_until(lk, wait_until);
  }
}

void Subprocess::NotifyCancel() {
  internal_cancel_.store(true, std::memory_order_release);
  stdout_cv_.notify_all();
}

void Subprocess::ClearCancel() {
  internal_cancel_.store(false, std::memory_order_release);
}

void Subprocess::CloseStdinLocked() {
#ifdef _WIN32
  if (stdin_write_ != nullptr) {
    CloseHandle(static_cast<HANDLE>(stdin_write_));
    stdin_write_ = nullptr;
  }
#else
  if (stdin_write_ >= 0) {
    ::close(stdin_write_);
    stdin_write_ = -1;
  }
#endif
}

void Subprocess::Terminate(int64_t graceful_wait_ms) {
  stopping_.store(true, std::memory_order_release);
  internal_cancel_.store(true, std::memory_order_release);
  stdout_cv_.notify_all();

  {
    std::lock_guard<std::mutex> wlk(write_mu_);
    CloseStdinLocked();
  }

#ifdef _WIN32
  HANDLE proc = nullptr;
  HANDLE job = nullptr;
  HANDLE out_r = nullptr;
  HANDLE err_r = nullptr;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    proc = static_cast<HANDLE>(proc_handle_);
    job = static_cast<HANDLE>(job_handle_);
    out_r = static_cast<HANDLE>(stdout_read_);
    err_r = static_cast<HANDLE>(stderr_read_);
  }

  if (proc != nullptr) {
    const DWORD wait_ms =
        graceful_wait_ms > 0 ? static_cast<DWORD>(graceful_wait_ms) : 0;
    if (WaitForSingleObject(proc, wait_ms) == WAIT_TIMEOUT) {
      TerminateProcess(proc, 1);
      WaitForSingleObject(proc, 2000);
    }
  }
  if (job != nullptr) {
    CloseHandle(job);
    std::lock_guard<std::mutex> lk(state_mu_);
    job_handle_ = nullptr;
  }

  // Cancel any blocked ReadFile calls on stdout/stderr pipes in case a detached
  // grandchild inherited a handle.
  if (out_r != nullptr) CancelIoEx(out_r, nullptr);
  if (err_r != nullptr) CancelIoEx(err_r, nullptr);

  if (stdout_thread_.joinable()) stdout_thread_.join();
  if (stderr_thread_.joinable()) stderr_thread_.join();

  {
    std::lock_guard<std::mutex> lk(state_mu_);
    if (stdout_read_ != nullptr) {
      CloseHandle(static_cast<HANDLE>(stdout_read_));
      stdout_read_ = nullptr;
    }
    if (stderr_read_ != nullptr) {
      CloseHandle(static_cast<HANDLE>(stderr_read_));
      stderr_read_ = nullptr;
    }
    if (proc_handle_ != nullptr) {
      CloseHandle(static_cast<HANDLE>(proc_handle_));
      proc_handle_ = nullptr;
    }
    started_ = false;
    exited_ = true;
  }
#else
  int child_pid = -1;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    child_pid = pid_;
  }

  if (child_pid > 0) {
    int status = 0;
    bool reaped = false;
    const auto deadline =
        std::chrono::steady_clock::now() +
        std::chrono::milliseconds(std::max<int64_t>(0, graceful_wait_ms));
    for (;;) {
      const pid_t r = ::waitpid(child_pid, &status, WNOHANG);
      if (r == child_pid || (r < 0 && errno == ECHILD)) {
        reaped = true;
        break;
      }
      if (std::chrono::steady_clock::now() >= deadline) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!reaped) {
      ::kill(child_pid, SIGTERM);
      const auto term_deadline =
          std::chrono::steady_clock::now() + std::chrono::milliseconds(150);
      while (std::chrono::steady_clock::now() < term_deadline) {
        const pid_t r = ::waitpid(child_pid, &status, WNOHANG);
        if (r == child_pid || (r < 0 && errno == ECHILD)) {
          reaped = true;
          break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    if (!reaped) {
      ::kill(child_pid, SIGKILL);
      ::waitpid(child_pid, &status, 0);
    }
  }

  if (stdout_thread_.joinable()) stdout_thread_.join();
  if (stderr_thread_.joinable()) stderr_thread_.join();

  {
    std::lock_guard<std::mutex> lk(state_mu_);
    if (stdout_read_ >= 0) {
      ::close(stdout_read_);
      stdout_read_ = -1;
    }
    if (stderr_read_ >= 0) {
      ::close(stderr_read_);
      stderr_read_ = -1;
    }
    pid_ = -1;
    started_ = false;
    exited_ = true;
  }
#endif
}

bool Subprocess::IsAlive() const {
  std::lock_guard<std::mutex> lk(state_mu_);
  if (!started_ || exited_) return false;
#ifdef _WIN32
  HANDLE proc = static_cast<HANDLE>(proc_handle_);
  if (proc == nullptr) {
    exited_ = true;
    return false;
  }
  if (WaitForSingleObject(proc, 0) != WAIT_TIMEOUT) {
    exited_ = true;
    return false;
  }
  return true;
#else
  if (pid_ <= 0) {
    exited_ = true;
    return false;
  }
  int status = 0;
  const pid_t r = ::waitpid(pid_, &status, WNOHANG);
  if (r == 0) return true;
  exited_ = true;
  return false;
#endif
}

std::string Subprocess::RecentStderr() const {
  std::lock_guard<std::mutex> lk(stderr_mu_);
  std::string out;
  for (size_t i = 0; i < stderr_lines_.size(); ++i) {
    if (i > 0) out.push_back('\n');
    out += stderr_lines_[i];
  }
  return out;
}

void Subprocess::StdoutLoop() {
  std::string pending;
  char buf[kReadChunkBytes];

  auto push_chunk = [&](const char* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
      const char ch = data[i];
      if (ch == '\n') {
        if (!pending.empty() && pending.back() == '\r') pending.pop_back();
        {
          std::lock_guard<std::mutex> lk(stdout_mu_);
          stdout_lines_.push_back(std::move(pending));
        }
        pending.clear();
        stdout_cv_.notify_all();
      } else {
        pending.push_back(ch);
      }
    }
  };

#ifdef _WIN32
  HANDLE h = nullptr;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    h = static_cast<HANDLE>(stdout_read_);
  }
  while (h != nullptr && !stopping_.load(std::memory_order_acquire)) {
    DWORD got = 0;
    if (!ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &got, nullptr) ||
        got == 0) {
      break;
    }
    push_chunk(buf, static_cast<size_t>(got));
  }
#else
  int fd = -1;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    fd = stdout_read_;
  }
  while (fd >= 0 && !stopping_.load(std::memory_order_acquire)) {
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    const int pr = ::poll(&pfd, 1, 50);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pr == 0) continue;
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
      push_chunk(buf, static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
      break;
    }
  }
#endif

  if (!pending.empty()) {
    if (pending.back() == '\r') pending.pop_back();
    std::lock_guard<std::mutex> lk(stdout_mu_);
    stdout_lines_.push_back(std::move(pending));
  }
  {
    std::lock_guard<std::mutex> lk(stdout_mu_);
    stdout_eof_ = true;
  }
  stdout_cv_.notify_all();
}

void Subprocess::StderrLoop() {
  std::string pending;
  char buf[kReadChunkBytes];

  auto push_line = [&](std::string line) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::lock_guard<std::mutex> lk(stderr_mu_);
    stderr_bytes_ += line.size();
    stderr_lines_.push_back(std::move(line));
    while (stderr_lines_.size() > kMaxStderrLines ||
           (stderr_bytes_ > kMaxStderrBytes && stderr_lines_.size() > 1)) {
      stderr_bytes_ -= stderr_lines_.front().size();
      stderr_lines_.pop_front();
    }
  };

  auto push_chunk = [&](const char* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
      const char ch = data[i];
      if (ch == '\n') {
        push_line(std::move(pending));
        pending.clear();
      } else if (pending.size() < 2048) {
        pending.push_back(ch);
      }
    }
  };

#ifdef _WIN32
  HANDLE h = nullptr;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    h = static_cast<HANDLE>(stderr_read_);
  }
  while (h != nullptr && !stopping_.load(std::memory_order_acquire)) {
    DWORD got = 0;
    if (!ReadFile(h, buf, static_cast<DWORD>(sizeof(buf)), &got, nullptr) ||
        got == 0) {
      break;
    }
    push_chunk(buf, static_cast<size_t>(got));
  }
#else
  int fd = -1;
  {
    std::lock_guard<std::mutex> lk(state_mu_);
    fd = stderr_read_;
  }
  while (fd >= 0 && !stopping_.load(std::memory_order_acquire)) {
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    const int pr = ::poll(&pfd, 1, 50);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pr == 0) continue;
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
      push_chunk(buf, static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else {
      if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) continue;
      break;
    }
  }
#endif

  if (!pending.empty()) {
    push_line(std::move(pending));
  }
}

}  // namespace bp::bridge
