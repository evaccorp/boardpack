#ifndef IROH_IO_NATIVE_HPP
#define IROH_IO_NATIVE_HPP

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

#include "iroh/io/event_loop.hpp"
#include "iroh/io/http_client.hpp"
#include "iroh/io/websocket.hpp"

namespace iroh::io {

namespace native_detail {
struct LoopControl;
struct ClientOpTracker;
}  // namespace native_detail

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
  size_t pending_timers() const { return timers_.size(); }

  // Internal lifetime & cross-thread wakeup control token for native_detail.
  std::shared_ptr<native_detail::LoopControl> loop_control() const {
    return control_;
  }

 private:
  struct TimerKey {
    int64_t due_us = 0;
    TimerId id = 0;
    bool operator<(const TimerKey& other) const {
      if (due_us != other.due_us) return due_us < other.due_us;
      return id < other.id;
    }
  };
  struct SocketWatcher {
    SocketFd fd = kInvalidSocketFd;
    uint32_t events = 0;
    uint64_t generation = 0;
    SocketCallback cb;
  };

  void drain_posts_and_timers();
  int compute_wait_ms(int max_timeout_ms);

  TimerId next_timer_id_ = 1;
  uint64_t next_watcher_generation_ = 1;
  bool stopped_ = false;
  std::map<TimerKey, std::function<void()>> timers_;
  std::unordered_map<TimerId, int64_t> timer_due_by_id_;
  std::deque<std::function<void()>> posts_;
  std::unordered_map<SocketFd, SocketWatcher> watchers_;
  std::shared_ptr<native_detail::LoopControl> control_;
};

// Non-blocking HTTP/1.1 client over TCP/OpenSSL TLS (loads Windows ROOT store
// on _WIN32 and default CA paths on POSIX).
class NativeHttpClient final : public HttpClient {
 public:
  explicit NativeHttpClient(NativeEventLoop* loop);
  ~NativeHttpClient() override;

  NativeHttpClient(const NativeHttpClient&) = delete;
  NativeHttpClient& operator=(const NativeHttpClient&) = delete;

  void set_block_private_ips(bool block) { block_private_ips_ = block; }
  bool block_private_ips() const { return block_private_ips_; }

  RequestHandle send(HttpRequest request,
                     std::function<void(HttpResponse)> callback) override;

 private:
  NativeEventLoop* loop_ = nullptr;
  std::shared_ptr<native_detail::LoopControl> loop_control_;
  std::shared_ptr<native_detail::ClientOpTracker> op_tracker_;
  bool block_private_ips_ = false;
};

// Non-blocking RFC 6455 WebSocket client over TCP/OpenSSL TLS (ws:// & wss://).
class NativeWebSocketClient final : public WebSocketClient {
 public:
  explicit NativeWebSocketClient(NativeEventLoop* loop);
  ~NativeWebSocketClient() override;

  NativeWebSocketClient(const NativeWebSocketClient&) = delete;
  NativeWebSocketClient& operator=(const NativeWebSocketClient&) = delete;

  void set_block_private_ips(bool block) { block_private_ips_ = block; }
  bool block_private_ips() const { return block_private_ips_; }

  std::shared_ptr<WebSocketConnection> connect(WsConnectOptions options,
                                               WsCallbacks callbacks) override;

 private:
  NativeEventLoop* loop_ = nullptr;
  std::shared_ptr<native_detail::LoopControl> loop_control_;
  std::shared_ptr<native_detail::ClientOpTracker> op_tracker_;
  bool block_private_ips_ = false;
};

}  // namespace iroh::io

#endif  // IROH_IO_NATIVE_HPP
