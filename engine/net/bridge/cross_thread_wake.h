#pragma once

#include <deque>
#include <functional>
#include <mutex>
#include <string>

#include "iroh/io/native.hpp"

namespace bp::bridge {

// Thread-safe wakeup & task queue bridging background threads (such as the
// dedicated EngineWorker thread) onto the single-threaded iroh::io::NativeEventLoop
// on both Windows (loopback self-connected UDP socket) and POSIX (O_NONBLOCK pipe).
//
// NativeEventLoop::post() is single-threaded only; always marshal background
// callbacks onto the event loop via CrossThreadWakeQueue::Post().
class CrossThreadWakeQueue {
 public:
  CrossThreadWakeQueue() = default;
  ~CrossThreadWakeQueue();

  CrossThreadWakeQueue(const CrossThreadWakeQueue&) = delete;
  CrossThreadWakeQueue& operator=(const CrossThreadWakeQueue&) = delete;

  // Must be called on the NativeEventLoop thread before calling Post().
  bool Attach(iroh::io::NativeEventLoop& loop, std::string* err_out = nullptr);

  // Must be called on the NativeEventLoop thread before destroying `loop`.
  void Detach();

  // Thread-safe: schedules `cb` to run on the attached NativeEventLoop thread
  // and wakes poll / WSAPoll immediately. No-op if detached.
  void Post(std::function<void()> cb);

 private:
  void OnReadable();

  iroh::io::NativeEventLoop* loop_ = nullptr;
  std::mutex mtx_;
  bool attached_ = false;
  bool signaled_ = false;
  iroh::io::SocketFd read_fd_ = iroh::io::kInvalidSocketFd;
  iroh::io::SocketFd write_fd_ = iroh::io::kInvalidSocketFd;
  std::deque<std::function<void()>> queue_;
};

}  // namespace bp::bridge
