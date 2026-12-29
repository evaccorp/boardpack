#ifndef IROH_IO_NATIVE_HPP
#define IROH_IO_NATIVE_HPP

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <queue>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "iroh/io/event_loop.hpp"
#include "iroh/io/http_client.hpp"
#include "iroh/io/websocket.hpp"

namespace iroh::io {

#ifdef _WIN32
using SocketFd = uintptr_t;
inline constexpr SocketFd kInvalidSocketFd = static_cast<SocketFd>(~uintptr_t{0});
#else
using SocketFd = int;
inline constexpr SocketFd kInvalidSocketFd = -1;
#endif

inline constexpr uint32_t kPollRead = 1U << 0;
inline constexpr uint32_t kPollWrite = 1U << 1;
inline constexpr uint32_t kPollError = 1U << 2;
inline constexpr uint32_t kPollHup = 1U << 3;

// Single-threaded non-blocking EventLoop backed by WSAPoll (Windows) / poll (POSIX).
class NativeEventLoop final : public EventLoop {
 public:
  NativeEventLoop();
  ~NativeEventLoop() override;

  NativeEventLoop(const NativeEventLoop&) = delete;
  NativeEventLoop& operator=(const NativeEventLoop&) = delete;

  int64_t now_monotonic_us() const override;
  int64_t now_unix_us() const override;

  TimerId schedule_after(int64_t delay_ms, std::function<void()> cb) override;
  void cancel_timer(TimerId id) override;
  void post(std::function<void()> cb) override;

  void poll_once(int timeout_ms) override;
  void run() override;
  void stop() override;

  // Low-level socket readiness registration for native transports.
  using SocketCallback = std::function<void(uint32_t revents)>;
  void watch_socket(SocketFd fd, uint32_t events, SocketCallback cb);
  void update_socket(SocketFd fd, uint32_t events);
  void unwatch_socket(SocketFd fd);

  size_t active_socket_count() const { return watchers_.size(); }

 private:
  struct TimerEntry {
    int64_t due_us = 0;
    TimerId id = 0;
    std::function<void()> cb;
  };
  struct TimerGreater {
    bool operator()(const TimerEntry& a, const TimerEntry& b) const {
      if (a.due_us != b.due_us) return a.due_us > b.due_us;
      return a.id > b.id;
    }
  };
  struct SocketWatcher {
    SocketFd fd = kInvalidSocketFd;
    uint32_t events = 0;
    SocketCallback cb;
  };

  void drain_posts_and_timers();
  void prune_cancelled_top();
  int compute_wait_ms(int max_timeout_ms);

  TimerId next_timer_id_ = 1;
  bool stopped_ = false;
  std::priority_queue<TimerEntry, std::vector<TimerEntry>, TimerGreater> timers_;
  std::unordered_set<TimerId> cancelled_;
  std::deque<std::function<void()>> posts_;
  std::unordered_map<SocketFd, SocketWatcher> watchers_;
};

// Non-blocking HTTP/1.1 client over TCP/OpenSSL TLS (loads Windows ROOT store
// on _WIN32 and default CA paths on POSIX).
class NativeHttpClient final : public HttpClient {
 public:
  explicit NativeHttpClient(NativeEventLoop* loop);
  ~NativeHttpClient() override;

  RequestHandle send(HttpRequest request,
                     std::function<void(HttpResponse)> callback) override;

 private:
  NativeEventLoop* loop_ = nullptr;
};

// Non-blocking RFC 6455 WebSocket client over TCP/OpenSSL TLS (ws:// & wss://).
class NativeWebSocketClient final : public WebSocketClient {
 public:
  explicit NativeWebSocketClient(NativeEventLoop* loop);
  ~NativeWebSocketClient() override;

  std::shared_ptr<WebSocketConnection> connect(WsConnectOptions options,
                                               WsCallbacks callbacks) override;

 private:
  NativeEventLoop* loop_ = nullptr;
};

}  // namespace iroh::io

#endif  // IROH_IO_NATIVE_HPP
