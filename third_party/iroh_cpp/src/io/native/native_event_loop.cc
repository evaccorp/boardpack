#include "iroh/io/native.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <limits>
#include <thread>
#include <utility>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <poll.h>
#endif

namespace iroh::io {

namespace {

#ifdef _WIN32
struct WinsockInitializer {
  WinsockInitializer() {
    WSADATA data{};
    WSAStartup(MAKEWORD(2, 2), &data);
  }
  ~WinsockInitializer() { WSACleanup(); }
};

void EnsureWinsockInitialized() {
  static WinsockInitializer init;
  (void)init;
}
#endif

}  // namespace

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

NativeEventLoop::NativeEventLoop() {
#ifdef _WIN32
  EnsureWinsockInitialized();
#endif
}

NativeEventLoop::~NativeEventLoop() {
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
  timers_.erase(TimerKey{it->second, id});
  timer_due_by_id_.erase(it);
}

void NativeEventLoop::post(std::function<void()> cb) {
  posts_.push_back(std::move(cb));
}

void NativeEventLoop::watch_socket(SocketFd fd, uint32_t events,
                                   SocketCallback cb) {
  if (fd == kInvalidSocketFd) return;
  watchers_[fd] =
      SocketWatcher{fd, events, next_watcher_generation_++, std::move(cb)};
}

void NativeEventLoop::update_socket(SocketFd fd, uint32_t events) {
  auto it = watchers_.find(fd);
  if (it != watchers_.end()) {
    it->second.events = events;
  }
}

void NativeEventLoop::unwatch_socket(SocketFd fd) {
  watchers_.erase(fd);
}

void NativeEventLoop::drain_posts_and_timers() {
  // Snapshot current posted queue and bound timer firings per pass so
  // self-reposting tasks or 0ms timers yield back to socket polling.
  static constexpr size_t kMaxTimersPerPass = 1024;
  std::deque<std::function<void()>> batch;
  std::swap(batch, posts_);
  while (!batch.empty()) {
    auto fn = std::move(batch.front());
    batch.pop_front();
    if (fn) fn();
    if (stopped_) return;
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
      wait_ms = static_cast<int>(
          std::min<int64_t>(remaining_ms, 60'000LL));
    }
  }
  return wait_ms < 0 ? 50 : wait_ms;
}

void NativeEventLoop::poll_once(int timeout_ms) {
  drain_posts_and_timers();
  if (stopped_) return;

  const int wait_ms = compute_wait_ms(timeout_ms);

  if (watchers_.empty()) {
    if (wait_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
    }
    drain_posts_and_timers();
    return;
  }

#ifdef _WIN32
  std::vector<WSAPOLLFD> pfds;
  std::vector<uint64_t> pfd_generations;
  pfds.reserve(watchers_.size());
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
    for (size_t i = 0; i < pfds.size(); ++i) {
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
  }
#else
  std::vector<struct pollfd> pfds;
  std::vector<uint64_t> pfd_generations;
  pfds.reserve(watchers_.size());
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
  if (pfds.empty()) {
    if (wait_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
    }
    drain_posts_and_timers();
    return;
  }

  const int ready = poll(pfds.data(), pfds.size(), wait_ms);
  if (ready > 0) {
    for (size_t i = 0; i < pfds.size(); ++i) {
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
