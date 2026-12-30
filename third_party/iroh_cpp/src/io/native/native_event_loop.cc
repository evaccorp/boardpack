#include "iroh/io/native.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "src/io/native/loop_control.hpp"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <cerrno>
#  include <fcntl.h>
#  include <netdb.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

namespace iroh::io {

namespace native_detail {

bool EnsureNativeSocketsInitialized() {
#ifdef _WIN32
  static std::once_flag once;
  static bool ok = false;
  std::call_once(once, []() {
    WSADATA data{};
    ok = (WSAStartup(MAKEWORD(2, 2), &data) == 0);
  });
  return ok;
#else
  return true;
#endif
}

namespace {

void CloseWakeFds(SocketFd read_fd, SocketFd write_fd) {
#ifdef _WIN32
  if (read_fd != kInvalidSocketFd) {
    closesocket(static_cast<SOCKET>(read_fd));
  }
  (void)write_fd;
#else
  if (read_fd != kInvalidSocketFd) {
    ::close(read_fd);
  }
  if (write_fd != kInvalidSocketFd && write_fd != read_fd) {
    ::close(write_fd);
  }
#endif
}

bool InitWakeFds(SocketFd* read_fd, SocketFd* write_fd) {
  *read_fd = kInvalidSocketFd;
  *write_fd = kInvalidSocketFd;
#ifdef _WIN32
  if (!EnsureNativeSocketsInitialized()) return false;
  SOCKET s = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (s == INVALID_SOCKET) return false;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (::bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    closesocket(s);
    return false;
  }
  sockaddr_in bound{};
  int len = sizeof(bound);
  if (::getsockname(s, reinterpret_cast<sockaddr*>(&bound), &len) != 0) {
    closesocket(s);
    return false;
  }
  if (::connect(s, reinterpret_cast<const sockaddr*>(&bound), sizeof(bound)) !=
      0) {
    closesocket(s);
    return false;
  }
  u_long mode = 1;
  if (ioctlsocket(s, FIONBIO, &mode) != 0) {
    closesocket(s);
    return false;
  }
  *read_fd = static_cast<SocketFd>(s);
  *write_fd = static_cast<SocketFd>(s);
  return true;
#else
  int fds[2] = {-1, -1};
  if (::pipe(fds) != 0) return false;
  for (int i = 0; i < 2; ++i) {
    const int fl = fcntl(fds[i], F_GETFL, 0);
    if (fl < 0 || fcntl(fds[i], F_SETFL, fl | O_NONBLOCK) != 0) {
      ::close(fds[0]);
      ::close(fds[1]);
      return false;
    }
    const int fdfl = fcntl(fds[i], F_GETFD, 0);
    if (fdfl >= 0) {
      (void)fcntl(fds[i], F_SETFD, fdfl | FD_CLOEXEC);
    }
  }
  *read_fd = fds[0];
  *write_fd = fds[1];
  return true;
#endif
}

struct DnsJob {
  uint64_t job_id = 0;
  std::string host;
  uint16_t port = 0;
  std::shared_ptr<std::atomic<bool>> cancelled;
  std::weak_ptr<LoopControl> control;
};

// Bounded async DNS worker pool allocated as an immortal NoDestructor
// singleton so detached threads blocked inside getaddrinfo() never race
// atexit()/ExitProcess() destruction of mutex/CV/Winsock state.
class DnsWorkerPool {
 public:
  static constexpr size_t kMaxWorkers = 4;
  static constexpr size_t kMaxQueuedJobs = 256;

  bool submit(DnsJob job) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (queue_.size() >= kMaxQueuedJobs) {
      return false;
    }
    queue_.push_back(std::move(job));
    if (idle_workers_ == 0 && total_workers_ < kMaxWorkers) {
      try {
        std::thread([this]() { worker_loop(); }).detach();
        ++total_workers_;
      } catch (const std::system_error&) {
        if (total_workers_ == 0) {
          queue_.pop_back();
          return false;
        }
      }
    }
    cv_.notify_one();
    return true;
  }

 private:
  void worker_loop() {
    for (;;) {
      DnsJob job;
      {
        std::unique_lock<std::mutex> lock(mtx_);
        ++idle_workers_;
        cv_.wait(lock, [this]() { return !queue_.empty(); });
        --idle_workers_;
        job = std::move(queue_.front());
        queue_.pop_front();
      }

      if (job.cancelled && job.cancelled->load(std::memory_order_acquire)) {
        continue;
      }
      if (job.control.expired()) {
        continue;
      }

      DnsCompletion comp;
      comp.job_id = job.job_id;

      if (!EnsureNativeSocketsInitialized()) {
        comp.gai_error = -1;
        comp.error_msg = "Socket subsystem initialization failed";
      } else {
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_protocol = IPPROTO_TCP;

        const std::string port_str = std::to_string(job.port);
        addrinfo* res = nullptr;
        const int gai =
            getaddrinfo(job.host.c_str(), port_str.c_str(), &hints, &res);

        if (job.cancelled && job.cancelled->load(std::memory_order_acquire)) {
          if (res) freeaddrinfo(res);
          continue;
        }

        if (gai != 0 || res == nullptr) {
          comp.gai_error = gai != 0 ? gai : -1;
          comp.error_msg =
              gai != 0 ? std::string(gai_strerror(gai)) : "empty result";
        } else {
          // Prefer IPv4 first, falling back to IPv6/other.
          std::vector<DnsResolvedAddr> v4_addrs;
          std::vector<DnsResolvedAddr> other_addrs;
          for (addrinfo* cur = res; cur != nullptr; cur = cur->ai_next) {
            if (!cur->ai_addr || cur->ai_addrlen <= 0) continue;
            DnsResolvedAddr ra;
            ra.family = cur->ai_family;
            ra.socktype = cur->ai_socktype;
            ra.protocol = cur->ai_protocol;
            ra.sockaddr_bytes.resize(static_cast<size_t>(cur->ai_addrlen));
            std::memcpy(ra.sockaddr_bytes.data(), cur->ai_addr,
                        static_cast<size_t>(cur->ai_addrlen));
            if (cur->ai_family == AF_INET) {
              v4_addrs.push_back(std::move(ra));
            } else {
              other_addrs.push_back(std::move(ra));
            }
          }
          freeaddrinfo(res);
          comp.addrs.reserve(v4_addrs.size() + other_addrs.size());
          comp.addrs.insert(comp.addrs.end(),
                            std::make_move_iterator(v4_addrs.begin()),
                            std::make_move_iterator(v4_addrs.end()));
          comp.addrs.insert(comp.addrs.end(),
                            std::make_move_iterator(other_addrs.begin()),
                            std::make_move_iterator(other_addrs.end()));
        }
      }

      if (job.cancelled && job.cancelled->load(std::memory_order_acquire)) {
        continue;
      }
      if (auto ctrl = job.control.lock()) {
        ctrl->enqueue_dns_completion_and_wake(std::move(comp));
      }
    }
  }

  std::mutex mtx_;
  std::condition_variable cv_;
  std::deque<DnsJob> queue_;
  size_t total_workers_ = 0;
  size_t idle_workers_ = 0;
};

DnsWorkerPool& GetDnsWorkerPool() {
  static DnsWorkerPool* pool = new DnsWorkerPool();
  return *pool;
}

}  // namespace

void LoopControl::enqueue_dns_completion_and_wake(DnsCompletion completion) {
  std::lock_guard<std::mutex> lock(mtx);
  if (!wake_alive) return;
  completed_dns.push_back(std::move(completion));
  if (!wake_signaled && wake_write_fd != kInvalidSocketFd) {
    wake_signaled = true;
    const char byte = 1;
#ifdef _WIN32
    (void)::send(static_cast<SOCKET>(wake_write_fd), &byte, 1, 0);
#else
    ssize_t r;
    do {
      r = ::write(wake_write_fd, &byte, 1);
    } while (r < 0 && errno == EINTR);
#endif
  }
}

void LoopControl::dispatch_dns_completions() {
  std::deque<DnsCompletion> batch;
  {
    std::lock_guard<std::mutex> lock(mtx);
    if (wake_alive && wake_read_fd != kInvalidSocketFd) {
      char buf[64];
      for (int i = 0; i < 64; ++i) {
#ifdef _WIN32
        const int n =
            ::recv(static_cast<SOCKET>(wake_read_fd), buf, sizeof(buf), 0);
        if (n <= 0) break;
#else
        ssize_t n;
        do {
          n = ::read(wake_read_fd, buf, sizeof(buf));
        } while (n < 0 && errno == EINTR);
        if (n <= 0) break;
#endif
      }
    }
    wake_signaled = false;
    batch.swap(completed_dns);
  }

  while (!batch.empty()) {
    if (!alive) break;
    DnsCompletion comp = std::move(batch.front());
    batch.pop_front();
    auto it = pending_dns.find(comp.job_id);
    if (it == pending_dns.end()) continue;
    auto entry = std::move(it->second);
    pending_dns.erase(it);
    if (entry.cancelled && entry.cancelled->load(std::memory_order_acquire)) {
      continue;
    }
    if (entry.on_complete) {
      entry.on_complete(std::move(comp));
    }
  }
}

uint64_t LoopControl::submit_dns_lookup(
    std::shared_ptr<LoopControl> self_control, std::string host, uint16_t port,
    std::function<void(DnsCompletion)> on_complete) {
  if (!alive) return 0;
  uint64_t id = next_dns_job_id++;
  if (id == 0) id = next_dns_job_id++;
  auto cancelled = std::make_shared<std::atomic<bool>>(false);

  DnsJob job;
  job.job_id = id;
  job.host = std::move(host);
  job.port = port;
  job.cancelled = cancelled;
  job.control = self_control;

  if (!GetDnsWorkerPool().submit(std::move(job))) {
    return 0;
  }

  pending_dns.emplace(
      id, PendingDns{std::move(cancelled), std::move(on_complete)});
  return id;
}

void LoopControl::cancel_dns_lookup(uint64_t job_id) {
  if (job_id == 0) return;
  auto it = pending_dns.find(job_id);
  if (it == pending_dns.end()) return;
  auto entry = std::move(it->second);
  pending_dns.erase(it);
  if (entry.cancelled) {
    entry.cancelled->store(true, std::memory_order_release);
  }
  // `entry.on_complete` destroyed here after map erasure (reentrancy-safe).
}

}  // namespace native_detail

namespace {

int64_t SaturatingDueUs(int64_t now_us, int64_t delay_ms) {
  const int64_t clamped_ms = delay_ms < 0 ? 0 : delay_ms;
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  if (clamped_ms > kMax / 1000LL) return kMax;
  const int64_t delta_us = clamped_ms * 1000LL;
  if (now_us > 0 && delta_us > kMax - now_us) return kMax;
  return now_us + delta_us;
}

}  // namespace

NativeEventLoop::NativeEventLoop()
    : control_(std::make_shared<native_detail::LoopControl>()) {
  (void)native_detail::EnsureNativeSocketsInitialized();
  control_->loop = this;
  control_->alive = true;
  (void)native_detail::InitWakeFds(&control_->wake_read_fd,
                                   &control_->wake_write_fd);
}

NativeEventLoop::~NativeEventLoop() {
  if (control_) {
    // 1. Mark wake state dead and close wakeup FD under mtx so background DNS
    //    workers cannot write to a closed/reused FD.
    {
      std::lock_guard<std::mutex> lock(control_->mtx);
      control_->wake_alive = false;
      control_->completed_dns.clear();
      native_detail::CloseWakeFds(control_->wake_read_fd,
                                  control_->wake_write_fd);
      control_->wake_read_fd = kInvalidSocketFd;
      control_->wake_write_fd = kInvalidSocketFd;
    }

    // 2. Mark loop dead, cancel in-flight DNS jobs, and tear down all active
    //    operations and detached kClosing WebSockets before clearing maps.
    control_->alive = false;

    auto pending_dns = std::move(control_->pending_dns);
    control_->pending_dns.clear();
    for (auto& [id, p] : pending_dns) {
      if (p.cancelled) p.cancelled->store(true, std::memory_order_release);
    }
    pending_dns.clear();

    auto active = std::move(control_->active_ops);
    control_->active_ops.clear();
    for (auto& [id, fn] : active) {
      if (fn) fn();
    }

    auto closing_ws = std::move(control_->closing_ws_ops);
    control_->closing_ws_ops.clear();
    for (auto& entry : closing_ws) {
      if (entry.abort_fn) entry.abort_fn();
    }

    // 3. Clear raw pointer before destroying containers.
    control_->loop = nullptr;
  }

  timer_due_by_id_.clear();
  std::map<TimerKey, std::function<void()>> timers;
  std::swap(timers, timers_);
  std::deque<std::function<void()>> posts;
  std::swap(posts, posts_);
  std::unordered_map<SocketFd, SocketWatcher> watchers;
  std::swap(watchers, watchers_);
}

int64_t NativeEventLoop::now_monotonic_us() const {
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::microseconds>(now).count();
}

int64_t NativeEventLoop::now_unix_us() const {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::microseconds>(now).count();
}

TimerId NativeEventLoop::schedule_after(int64_t delay_ms,
                                        std::function<void()> cb) {
  TimerId id = next_timer_id_++;
  if (id == kInvalidTimerId) id = next_timer_id_++;
  const int64_t due_us = SaturatingDueUs(now_monotonic_us(), delay_ms);
  timers_.emplace(TimerKey{due_us, id}, std::move(cb));
  timer_due_by_id_.emplace(id, due_us);
  return id;
}

void NativeEventLoop::cancel_timer(TimerId id) {
  if (id == kInvalidTimerId) return;
  auto it = timer_due_by_id_.find(id);
  if (it == timer_due_by_id_.end()) return;
  // Extract node and erase index BEFORE destroying the closure (IO-25),
  // preventing re-entrant destructor corruption while still freeing the
  // closure before cancel_timer() returns.
  auto node = timers_.extract(TimerKey{it->second, id});
  timer_due_by_id_.erase(it);
  (void)node;
}

void NativeEventLoop::post(std::function<void()> cb) {
  posts_.push_back(std::move(cb));
}

void NativeEventLoop::watch_socket(SocketFd fd, uint32_t events,
                                   SocketCallback cb) {
  if (fd == kInvalidSocketFd) return;
  SocketCallback old_cb;
  auto it = watchers_.find(fd);
  if (it != watchers_.end()) {
    old_cb = std::move(it->second.cb);
    it->second =
        SocketWatcher{fd, events, next_watcher_generation_++, std::move(cb)};
  } else {
    watchers_.emplace(
        fd,
        SocketWatcher{fd, events, next_watcher_generation_++, std::move(cb)});
  }
  (void)old_cb;
}

void NativeEventLoop::update_socket(SocketFd fd, uint32_t events) {
  auto it = watchers_.find(fd);
  if (it != watchers_.end()) {
    it->second.events = events;
  }
}

void NativeEventLoop::unwatch_socket(SocketFd fd) {
  // Extract node before destroying SocketCallback closure (IO-25).
  auto node = watchers_.extract(fd);
  (void)node;
}

void NativeEventLoop::drain_posts_and_timers() {
  if (control_) {
    control_->dispatch_dns_completions();
    if (stopped_) return;
  }

  // Snapshot current posted queue and bound timer firings per pass so
  // self-reposting tasks or 0ms timers yield back to socket polling.
  static constexpr size_t kMaxTimersPerPass = 1024;
  std::deque<std::function<void()>> batch;
  std::swap(batch, posts_);
  while (!batch.empty()) {
    auto fn = std::move(batch.front());
    batch.pop_front();
    if (fn) fn();
    if (stopped_) {
      // Restore remaining unexecuted batch items to front of posts_ (IO-26).
      while (!batch.empty()) {
        posts_.push_front(std::move(batch.back()));
        batch.pop_back();
      }
      return;
    }
  }

  const int64_t now_us = now_monotonic_us();
  size_t fired = 0;
  while (fired < kMaxTimersPerPass && !timers_.empty() &&
         timers_.begin()->first.due_us <= now_us) {
    auto node = timers_.extract(timers_.begin());
    timer_due_by_id_.erase(node.key().id);
    ++fired;
    if (node.mapped()) node.mapped()();
    if (stopped_) return;
  }
}

int NativeEventLoop::compute_wait_ms(int max_timeout_ms) {
  if (!posts_.empty()) return 0;
  if (control_ && control_->wake_read_fd == kInvalidSocketFd) {
    std::lock_guard<std::mutex> lock(control_->mtx);
    if (!control_->completed_dns.empty()) return 0;
  }
  int wait_ms = max_timeout_ms;
  if (!timers_.empty()) {
    const int64_t remaining_us =
        timers_.begin()->first.due_us - now_monotonic_us();
    if (remaining_us <= 0) return 0;
    const int64_t remaining_ms =
        remaining_us > (std::numeric_limits<int64_t>::max() - 999LL)
            ? 60'000LL
            : (remaining_us + 999LL) / 1000LL;
    if (wait_ms < 0 || remaining_ms < wait_ms) {
      wait_ms = static_cast<int>(std::min<int64_t>(remaining_ms, 60'000LL));
    }
  }
  if (wait_ms < 0) wait_ms = 50;
  // If wakeup fd creation failed in a restricted sandbox and DNS lookups are in
  // flight, cap sleep to <= 10ms so DNS completions are promptly picked up.
  if (control_ && control_->wake_read_fd == kInvalidSocketFd &&
      !control_->pending_dns.empty() && wait_ms > 10) {
    wait_ms = 10;
  }
  return wait_ms;
}

void NativeEventLoop::poll_once(int timeout_ms) {
  drain_posts_and_timers();
  if (stopped_) return;

  const int wait_ms = compute_wait_ms(timeout_ms);
  const SocketFd wake_fd =
      control_ ? control_->wake_read_fd : kInvalidSocketFd;

  if (watchers_.empty() && wake_fd == kInvalidSocketFd) {
    if (wait_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
    }
    drain_posts_and_timers();
    return;
  }

#ifdef _WIN32
  std::vector<WSAPOLLFD> pfds;
  std::vector<uint64_t> pfd_generations;
  pfds.reserve(watchers_.size() + (wake_fd != kInvalidSocketFd ? 1 : 0));
  pfd_generations.reserve(watchers_.size());
  for (const auto& [fd, w] : watchers_) {
    WSAPOLLFD p{};
    p.fd = static_cast<SOCKET>(fd);
    p.events = 0;
    if (w.events & kPollRead) p.events |= POLLRDNORM;
    if (w.events & kPollWrite) p.events |= POLLWRNORM;
    if (p.events != 0) {
      pfds.push_back(p);
      pfd_generations.push_back(w.generation);
    }
  }
  const size_t watcher_count = pfds.size();
  if (wake_fd != kInvalidSocketFd) {
    WSAPOLLFD wp{};
    wp.fd = static_cast<SOCKET>(wake_fd);
    wp.events = POLLRDNORM;
    pfds.push_back(wp);
  }
  if (pfds.empty()) {
    if (wait_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
    }
    drain_posts_and_timers();
    return;
  }

  const int ready =
      WSAPoll(pfds.data(), static_cast<ULONG>(pfds.size()), wait_ms);
  if (ready > 0) {
    for (size_t i = 0; i < watcher_count; ++i) {
      if (stopped_) break;
      const auto& p = pfds[i];
      if (p.revents == 0) continue;
      uint32_t rev = 0;
      if (p.revents & (POLLRDNORM | POLLIN)) rev |= kPollRead;
      if (p.revents & (POLLWRNORM | POLLOUT)) rev |= kPollWrite;
      if (p.revents & POLLERR) rev |= kPollError;
      if (p.revents & POLLHUP) rev |= kPollHup;
      if (p.revents & POLLNVAL) rev |= kPollError;

      const SocketFd fd = static_cast<SocketFd>(p.fd);
      auto it = watchers_.find(fd);
      if (it != watchers_.end() &&
          it->second.generation == pfd_generations[i] &&
          it->second.cb) {
        auto cb = it->second.cb;
        cb(rev);
      }
    }
  } else if (ready == SOCKET_ERROR && wait_ms > 0) {
    // Avoid hot-spinning if WSAPoll reports an unexpected socket error.
    std::this_thread::sleep_for(
        std::chrono::milliseconds(std::min(wait_ms, 5)));
  }
#else
  std::vector<struct pollfd> pfds;
  std::vector<uint64_t> pfd_generations;
  pfds.reserve(watchers_.size() + (wake_fd != kInvalidSocketFd ? 1 : 0));
  pfd_generations.reserve(watchers_.size());
  for (const auto& [fd, w] : watchers_) {
    struct pollfd p {};
    p.fd = fd;
    p.events = 0;
    if (w.events & kPollRead) p.events |= POLLIN;
    if (w.events & kPollWrite) p.events |= POLLOUT;
    if (p.events != 0) {
      pfds.push_back(p);
      pfd_generations.push_back(w.generation);
    }
  }
  const size_t watcher_count = pfds.size();
  if (wake_fd != kInvalidSocketFd) {
    struct pollfd wp {};
    wp.fd = wake_fd;
    wp.events = POLLIN;
    pfds.push_back(wp);
  }
  if (pfds.empty()) {
    if (wait_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
    }
    drain_posts_and_timers();
    return;
  }

  int ready = 0;
  int rem_ms = wait_ms;
  const int64_t deadline_us =
      wait_ms > 0 ? SaturatingDueUs(now_monotonic_us(), wait_ms) : 0;
  for (;;) {
    ready = ::poll(pfds.data(), pfds.size(), rem_ms);
    if (ready >= 0 || errno != EINTR) break;
    if (wait_ms == 0) {
      ready = 0;
      break;
    }
    const int64_t left_us = deadline_us - now_monotonic_us();
    if (left_us <= 0) {
      ready = 0;
      break;
    }
    rem_ms = static_cast<int>(
        std::min<int64_t>((left_us + 999LL) / 1000LL, 60'000LL));
  }

  if (ready > 0) {
    for (size_t i = 0; i < watcher_count; ++i) {
      if (stopped_) break;
      const auto& p = pfds[i];
      if (p.revents == 0) continue;
      uint32_t rev = 0;
      if (p.revents & POLLIN) rev |= kPollRead;
      if (p.revents & POLLOUT) rev |= kPollWrite;
      if (p.revents & (POLLERR | POLLNVAL)) rev |= kPollError;
      if (p.revents & POLLHUP) rev |= kPollHup;

      auto it = watchers_.find(p.fd);
      if (it != watchers_.end() &&
          it->second.generation == pfd_generations[i] &&
          it->second.cb) {
        auto cb = it->second.cb;
        cb(rev);
      }
    }
  } else if (ready < 0 && wait_ms > 0) {
    std::this_thread::sleep_for(
        std::chrono::milliseconds(std::min(wait_ms, 5)));
  }
#endif

  drain_posts_and_timers();
}

void NativeEventLoop::run() {
  stopped_ = false;
  while (!stopped_) {
    poll_once(50);
  }
}

void NativeEventLoop::stop() { stopped_ = true; }

}  // namespace iroh::io
