#include "engine/net/bridge/engine_worker.h"

#include <utility>

namespace bp::bridge {

EngineWorker::~EngineWorker() { Stop(); }

bool EngineWorker::Start(iroh::io::NativeEventLoop& loop,
                         const EngineConfig& initial_cfg,
                         std::string& err_out) {
  Stop();

  base_cfg_ = initial_cfg;
  adapter_ = ProtocolAdapter::Create(initial_cfg.protocol);
  if (!adapter_) {
    err_out = "Unsupported engine protocol";
    return false;
  }

  std::string name;
  if (!adapter_->Start(initial_cfg, name, err_out)) {
    adapter_.reset();
    return false;
  }
  engine_name_ = name.empty() ? "External Bot" : std::move(name);

  if (!wake_.Attach(loop, &err_out)) {
    adapter_->Quit();
    adapter_.reset();
    return false;
  }

  {
    std::lock_guard<std::mutex> lock(mtx_);
    jobs_.clear();
    running_ = true;
  }
  worker_in_think_.store(false, std::memory_order_release);
  active_think_id_ = 0;
  active_cancel_flag_.reset();
  thread_ = std::thread([this]() { WorkerLoop(); });
  return true;
}

void EngineWorker::SetEngineNameOverride(std::string_view custom_name) {
  if (!custom_name.empty()) {
    engine_name_ = std::string(custom_name);
  }
}

void EngineWorker::Stop() {
  bool should_join = false;
  {
    std::lock_guard<std::mutex> lock(mtx_);
    if (running_) {
      should_join = true;
      running_ = false;
      for (auto& j : jobs_) {
        if (j.cancel_flag) {
          j.cancel_flag->store(true, std::memory_order_release);
        }
      }
      jobs_.clear();
      Job stop_job;
      stop_job.kind = JobKind::kShutdown;
      jobs_.push_back(std::move(stop_job));
    }
  }
  if (active_cancel_flag_) {
    active_cancel_flag_->store(true, std::memory_order_release);
    active_cancel_flag_.reset();
  }
  active_think_id_ = 0;

  if (should_join) {
    if (adapter_) {
      adapter_->CancelActiveThink();
    }
    cv_.notify_all();
    if (thread_.joinable()) {
      thread_.join();
    }
  } else if (thread_.joinable()) {
    thread_.join();
  }

  wake_.Detach();
  adapter_.reset();
}

void EngineWorker::CancelActiveThink() {
  const bool had_active = (active_think_id_ != 0);
  active_think_id_ = 0;
  if (active_cancel_flag_) {
    active_cancel_flag_->store(true, std::memory_order_release);
    active_cancel_flag_.reset();
  }
  {
    std::lock_guard<std::mutex> lock(mtx_);
    for (auto& j : jobs_) {
      if (j.kind == JobKind::kThink && j.cancel_flag) {
        j.cancel_flag->store(true, std::memory_order_release);
      }
    }
  }
  if (had_active && worker_in_think_.load(std::memory_order_acquire) &&
      adapter_) {
    adapter_->CancelActiveThink();
  }
}

void EngineWorker::SubmitNewGame(const EngineConfig& cfg,
                                 StatusCallback on_done) {
  CancelActiveThink();
  Job job;
  job.kind = JobKind::kNewGame;
  job.new_game_cfg = cfg;
  job.status_cb = std::move(on_done);
  {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!running_) return;
    jobs_.push_back(std::move(job));
  }
  cv_.notify_one();
}

void EngineWorker::SubmitSyncHistory(std::vector<MoveRecord> history,
                                     StatusCallback on_done) {
  Job job;
  job.kind = JobKind::kSyncHistory;
  job.sync_history = std::move(history);
  job.status_cb = std::move(on_done);
  {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!running_) return;
    jobs_.push_back(std::move(job));
  }
  cv_.notify_one();
}

uint64_t EngineWorker::SubmitThink(ThinkRequest req, ThinkCallback on_done) {
  CancelActiveThink();
  const uint64_t tid = next_think_id_++;
  auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
  active_think_id_ = tid;
  active_cancel_flag_ = cancel_flag;

  Job job;
  job.kind = JobKind::kThink;
  job.think_id = tid;
  job.think_req = std::move(req);
  job.cancel_flag = cancel_flag;
  job.think_cb = std::move(on_done);
  {
    std::lock_guard<std::mutex> lock(mtx_);
    if (!running_) {
      active_think_id_ = 0;
      active_cancel_flag_.reset();
      return 0;
    }
    jobs_.push_back(std::move(job));
  }
  cv_.notify_one();
  return tid;
}

void EngineWorker::WorkerLoop() {
  for (;;) {
    Job job;
    {
      std::unique_lock<std::mutex> lock(mtx_);
      cv_.wait(lock, [this]() { return !jobs_.empty() || !running_; });
      if (jobs_.empty()) {
        if (!running_) break;
        continue;
      }
      job = std::move(jobs_.front());
      jobs_.pop_front();
    }

    if (job.kind == JobKind::kShutdown) {
      break;
    }

    if (job.kind == JobKind::kNewGame) {
      std::string err;
      bool ok = false;
      if (adapter_) {
        if (!adapter_->IsAlive()) {
          std::string restarted_name;
          ok = adapter_->Start(job.new_game_cfg, restarted_name, err);
        } else {
          ok = adapter_->OnNewGame(job.new_game_cfg, err);
        }
      } else {
        err = "Adapter not initialized";
      }
      if (job.status_cb) {
        auto cb = std::move(job.status_cb);
        wake_.Post([cb = std::move(cb), ok, err = std::move(err)]() mutable {
          cb(ok, std::move(err));
        });
      }
      continue;
    }

    if (job.kind == JobKind::kSyncHistory) {
      std::string err;
      bool ok = false;
      if (adapter_ && adapter_->IsAlive()) {
        ok = adapter_->SyncHistory(job.sync_history, err);
      } else {
        err = "Engine subprocess is not alive";
      }
      if (job.status_cb) {
        auto cb = std::move(job.status_cb);
        wake_.Post([cb = std::move(cb), ok, err = std::move(err)]() mutable {
          cb(ok, std::move(err));
        });
      }
      continue;
    }

    if (job.kind == JobKind::kThink) {
      if (!job.cancel_flag ||
          job.cancel_flag->load(std::memory_order_acquire)) {
        continue;
      }
      ThinkResult res;
      if (!adapter_) {
        res.ok = false;
        res.error_code = "ENGINE_NOT_STARTED";
        res.error_message = "Protocol adapter not initialized";
      } else {
        worker_in_think_.store(true, std::memory_order_release);
        res = adapter_->Think(job.think_req, *job.cancel_flag);
        worker_in_think_.store(false, std::memory_order_release);
      }
      if (job.cancel_flag->load(std::memory_order_acquire)) {
        continue;
      }
      const uint64_t tid = job.think_id;
      auto cancel_flag = job.cancel_flag;
      auto cb = std::move(job.think_cb);
      wake_.Post([this, tid, cancel_flag = std::move(cancel_flag),
                  cb = std::move(cb), res = std::move(res)]() mutable {
        if (cancel_flag->load(std::memory_order_acquire) ||
            active_think_id_ != tid) {
          return;
        }
        active_think_id_ = 0;
        active_cancel_flag_.reset();
        if (cb) cb(std::move(res));
      });
    }
  }

  if (adapter_) {
    adapter_->Quit();
  }
}

}  // namespace bp::bridge
