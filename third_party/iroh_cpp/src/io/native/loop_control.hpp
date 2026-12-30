#ifndef IROH_IO_NATIVE_LOOP_CONTROL_HPP
#define IROH_IO_NATIVE_LOOP_CONTROL_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "iroh/io/native.hpp"

namespace iroh::io::native_detail {

// POD-only resolved address returned from async DNS worker threads.
struct DnsResolvedAddr {
  int family = 0;
  int socktype = 0;
  int protocol = 0;
  std::vector<uint8_t> sockaddr_bytes;
};

// POD-only DNS completion pushed by worker threads to LoopControl under mtx.
struct DnsCompletion {
  uint64_t job_id = 0;
  int gai_error = 0;
  std::string error_msg;
  std::vector<DnsResolvedAddr> addrs;
};

// Per-client active operation tracker so ~NativeHttpClient() and
// ~NativeWebSocketClient() synchronously abort/close their own active ops.
struct ClientOpTracker {
  uint64_t next_id = 1;
  std::unordered_map<uint64_t, std::function<void()>> ops;

  uint64_t add(std::function<void()> abort_fn) {
    uint64_t id = next_id++;
    if (id == 0) id = next_id++;
    ops.emplace(id, std::move(abort_fn));
    return id;
  }

  void remove(uint64_t id) {
    if (id == 0) return;
    auto it = ops.find(id);
    if (it == ops.end()) return;
    auto fn = std::move(it->second);
    ops.erase(it);
    // `fn` is destroyed here after map erasure (reentrancy-safe).
  }

  void abort_all() {
    auto snapshot = std::move(ops);
    ops.clear();
    for (auto& [id, fn] : snapshot) {
      if (fn) fn();
    }
  }
};

// Shared lifetime, active-op registry, and cross-thread wakeup state owned by
// NativeEventLoop and observed safely by clients/streams/handles.
struct LoopControl {
  static constexpr size_t kMaxDetachedClosingWs = 64;

  // Accessed ONLY on the NativeEventLoop thread:
  NativeEventLoop* loop = nullptr;
  bool alive = true;

  // Active operations (in-flight HTTP sessions, open WS connections) torn down
  // synchronously in ~NativeEventLoop() before internal maps are destroyed.
  uint64_t next_op_id = 1;
  std::unordered_map<uint64_t, std::function<void()>> active_ops;

  // Bounded queue of detached kClosing WebSockets flushing Close frames
  // (capped at kMaxDetachedClosingWs; oldest aborted on overflow).
  struct ClosingWsEntry {
    uint64_t id = 0;
    std::function<void()> abort_fn;
  };
  uint64_t next_closing_ws_id = 1;
  std::deque<ClosingWsEntry> closing_ws_ops;

  // Loop-thread-only pending DNS callback table keyed by dns_job_id.
  // Worker threads NEVER touch NonBlockingStream or user callbacks.
  struct PendingDns {
    std::shared_ptr<std::atomic<bool>> cancelled;
    std::function<void(DnsCompletion)> on_complete;
  };
  uint64_t next_dns_job_id = 1;
  std::unordered_map<uint64_t, PendingDns> pending_dns;

  // Cross-thread wakeup & DNS completion queue (protected by mtx):
  std::mutex mtx;
  bool wake_alive = true;
  bool wake_signaled = false;
  SocketFd wake_read_fd = kInvalidSocketFd;
  SocketFd wake_write_fd = kInvalidSocketFd;
  std::deque<DnsCompletion> completed_dns;

  NativeEventLoop* live_loop() const { return alive ? loop : nullptr; }

  uint64_t register_active_op(std::function<void()> abort_fn) {
    if (!alive) return 0;
    uint64_t id = next_op_id++;
    if (id == 0) id = next_op_id++;
    active_ops.emplace(id, std::move(abort_fn));
    return id;
  }

  void unregister_active_op(uint64_t id) {
    if (id == 0) return;
    auto it = active_ops.find(id);
    if (it == active_ops.end()) return;
    auto fn = std::move(it->second);
    active_ops.erase(it);
  }

  uint64_t register_closing_ws(std::function<void()> abort_fn) {
    if (!alive) return 0;
    while (closing_ws_ops.size() >= kMaxDetachedClosingWs) {
      auto oldest = std::move(closing_ws_ops.front());
      closing_ws_ops.pop_front();
      if (oldest.abort_fn) oldest.abort_fn();
    }
    uint64_t id = next_closing_ws_id++;
    if (id == 0) id = next_closing_ws_id++;
    closing_ws_ops.push_back(ClosingWsEntry{id, std::move(abort_fn)});
    return id;
  }

  void unregister_closing_ws(uint64_t id) {
    if (id == 0) return;
    for (auto it = closing_ws_ops.begin(); it != closing_ws_ops.end(); ++it) {
      if (it->id == id) {
        auto fn = std::move(it->abort_fn);
        closing_ws_ops.erase(it);
        return;
      }
    }
  }

  // Thread-safe: called by DNS worker threads to deliver a POD completion and
  // immediately wake poll/WSAPoll on the event loop thread.
  void enqueue_dns_completion_and_wake(DnsCompletion completion);

  // Loop-thread-only: atomically drains wake_read_fd, clears wake_signaled,
  // swaps out completed_dns under mtx, and dispatches callbacks.
  void dispatch_dns_completions();

  // Loop-thread-only: submits an async DNS lookup via the immortal NoDestructor
  // bounded worker pool. Returns dns_job_id (0 if queue full or loop dead).
  uint64_t submit_dns_lookup(std::shared_ptr<LoopControl> self_control,
                             std::string host, uint16_t port,
                             std::function<void(DnsCompletion)> on_complete);

  // Loop-thread-only: cancels an in-flight DNS lookup immediately.
  void cancel_dns_lookup(uint64_t job_id);
};

// Initializes Winsock via std::call_once with NO WSACleanup() static destructor
// so detached async DNS workers cannot race CRT atexit teardown.
bool EnsureNativeSocketsInitialized();

}  // namespace iroh::io::native_detail

#endif  // IROH_IO_NATIVE_LOOP_CONTROL_HPP
