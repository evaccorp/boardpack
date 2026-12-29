#include "iroh/io/native.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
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

NativeEventLoop::NativeEventLoop() {
#ifdef _WIN32
  EnsureWinsockInitialized();
#endif
}

NativeEventLoop::~NativeEventLoop() = default;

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
  const int64_t clamped_ms = delay_ms < 0 ? 0 : delay_ms;
  const TimerId id = next_timer_id_++;
  timers_.push(TimerEntry{
      now_monotonic_us() + clamped_ms * 1000LL,
      id,
      std::move(cb),
  });
  return id;
}

void NativeEventLoop::cancel_timer(TimerId id) {
  if (id != kInvalidTimerId) {
    cancelled_.insert(id);
  }
}

void NativeEventLoop::post(std::function<void()> cb) {
  posts_.push_back(std::move(cb));
}

void NativeEventLoop::watch_socket(SocketFd fd, uint32_t events,
                                   SocketCallback cb) {
  if (fd == kInvalidSocketFd) return;
  watchers_[fd] = SocketWatcher{fd, events, std::move(cb)};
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

void NativeEventLoop::prune_cancelled_top() {
  while (!timers_.empty() && cancelled_.count(timers_.top().id) > 0) {
    cancelled_.erase(timers_.top().id);
    timers_.pop();
  }
}

void NativeEventLoop::drain_posts_and_timers() {
  for (;;) {
    bool did_work = false;

    while (!posts_.empty()) {
      auto fn = std::move(posts_.front());
      posts_.pop_front();
      if (fn) fn();
      did_work = true;
    }

    prune_cancelled_top();
    const int64_t now_us = now_monotonic_us();
    if (!timers_.empty() && timers_.top().due_us <= now_us) {
      TimerEntry entry = std::move(const_cast<TimerEntry&>(timers_.top()));
      timers_.pop();
      if (entry.cb) entry.cb();
      did_work = true;
    }

    if (!did_work) break;
  }
}

int NativeEventLoop::compute_wait_ms(int max_timeout_ms) {
  if (!posts_.empty()) return 0;
  prune_cancelled_top();
  int wait_ms = max_timeout_ms;
  if (!timers_.empty()) {
    const int64_t remaining_us = timers_.top().due_us - now_monotonic_us();
    if (remaining_us <= 0) return 0;
    const int64_t remaining_ms = (remaining_us + 999LL) / 1000LL;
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
  pfds.reserve(watchers_.size());
  for (const auto& [fd, w] : watchers_) {
    WSAPOLLFD p{};
    p.fd = static_cast<SOCKET>(fd);
    p.events = 0;
    if (w.events & kPollRead) p.events |= POLLRDNORM;
    if (w.events & kPollWrite) p.events |= POLLWRNORM;
    if (p.events != 0) {
      pfds.push_back(p);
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
    for (const auto& p : pfds) {
      if (p.revents == 0) continue;
      uint32_t rev = 0;
      if (p.revents & (POLLRDNORM | POLLIN)) rev |= kPollRead;
      if (p.revents & (POLLWRNORM | POLLOUT)) rev |= kPollWrite;
      if (p.revents & POLLERR) rev |= kPollError;
      if (p.revents & POLLHUP) rev |= kPollHup;
      if (p.revents & POLLNVAL) rev |= kPollError;

      const SocketFd fd = static_cast<SocketFd>(p.fd);
      auto it = watchers_.find(fd);
      if (it != watchers_.end() && it->second.cb) {
        auto cb = it->second.cb;
        cb(rev);
      }
    }
  }
#else
  std::vector<struct pollfd> pfds;
  pfds.reserve(watchers_.size());
  for (const auto& [fd, w] : watchers_) {
    struct pollfd p {};
    p.fd = fd;
    p.events = 0;
    if (w.events & kPollRead) p.events |= POLLIN;
    if (w.events & kPollWrite) p.events |= POLLOUT;
    if (p.events != 0) {
      pfds.push_back(p);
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
    for (const auto& p : pfds) {
      if (p.revents == 0) continue;
      uint32_t rev = 0;
      if (p.revents & POLLIN) rev |= kPollRead;
      if (p.revents & POLLOUT) rev |= kPollWrite;
      if (p.revents & (POLLERR | POLLNVAL)) rev |= kPollError;
      if (p.revents & POLLHUP) rev |= kPollHup;

      auto it = watchers_.find(p.fd);
      if (it != watchers_.end() && it->second.cb) {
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
