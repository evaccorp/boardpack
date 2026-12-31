#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "engine/net/bridge/cross_thread_wake.h"
#include "engine/net/bridge_protocols/protocol_adapter.h"
#include "iroh/io/native.hpp"

namespace bp::bridge {

// Dedicated non-blocking engine execution worker thread so local subprocess
// handshakes, position syncs, and multi-second search (`ProtocolAdapter::Think`)
// NEVER block the single-threaded WebSocket / iroh QUIC `NativeEventLoop`.
class EngineWorker {
 public:
  using ThinkCallback = std::function<void(ThinkResult)>;
  using StatusCallback = std::function<void(bool ok, std::string err)>;

  EngineWorker() = default;
  ~EngineWorker();

  EngineWorker(const EngineWorker&) = delete;
  EngineWorker& operator=(const EngineWorker&) = delete;

  // Starts the local bot subprocess synchronously (validating `--cmd` and
  // completing `uci` / `gtp` / `tei` startup handshake upfront), attaches the
  // cross-thread wake queue to `loop`, and launches the background worker
  // thread.
  bool Start(iroh::io::NativeEventLoop& loop, const EngineConfig& initial_cfg,
             std::string& err_out);

  // Cancels any active search, sends `quit` to the subprocess, joins the
  // background worker thread, and detaches from `loop`.
  void Stop();

  const std::string& engine_name() const noexcept { return engine_name_; }
  void SetEngineNameOverride(std::string_view custom_name);
  EngineProtocol protocol() const noexcept { return base_cfg_.protocol; }
  const EngineConfig& base_config() const noexcept { return base_cfg_; }

  // Cancels any currently queued or executing `Think` request immediately
  // (sets `cancel_flag = true` + calls `ProtocolAdapter::CancelActiveThink()`),
  // suppressing its completion callback on the event loop thread.
  void CancelActiveThink();

  // Queues `ProtocolAdapter::OnNewGame(cfg)` on the worker thread (cancelling
  // any in-flight think first). Automatically respawns the subprocess if it
  // had previously exited.
  void SubmitNewGame(const EngineConfig& cfg,
                     StatusCallback on_done = nullptr);

  // Queues `ProtocolAdapter::SyncHistory(history)` on the worker thread.
  void SubmitSyncHistory(std::vector<MoveRecord> history,
                         StatusCallback on_done = nullptr);

  // Cancels any previous in-flight think and submits `req` to the worker
  // thread. `on_done` is invoked asynchronously on the `NativeEventLoop`
  // thread unless cancelled before completion.
  uint64_t SubmitThink(ThinkRequest req, ThinkCallback on_done);

  bool has_active_think() const noexcept { return active_think_id_ != 0; }
  uint64_t active_think_id() const noexcept { return active_think_id_; }

 private:
  enum class JobKind {
    kNewGame,
    kSyncHistory,
    kThink,
    kShutdown,
  };

  struct Job {
    JobKind kind = JobKind::kShutdown;
    uint64_t think_id = 0;
    EngineConfig new_game_cfg;
    std::vector<MoveRecord> sync_history;
    ThinkRequest think_req;
    std::shared_ptr<std::atomic<bool>> cancel_flag;
    ThinkCallback think_cb;
    StatusCallback status_cb;
  };

  void WorkerLoop();

  CrossThreadWakeQueue wake_;
  EngineConfig base_cfg_;
  std::string engine_name_;
  std::unique_ptr<ProtocolAdapter> adapter_;

  std::mutex mtx_;
  std::condition_variable cv_;
  std::deque<Job> jobs_;
  bool running_ = false;
  std::atomic<bool> worker_in_think_{false};
  std::thread thread_;

  // Event-loop-thread-only tracking for active think cancellation:
  uint64_t next_think_id_ = 1;
  uint64_t active_think_id_ = 0;
  std::shared_ptr<std::atomic<bool>> active_cancel_flag_;
};

}  // namespace bp::bridge
