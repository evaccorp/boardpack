#ifndef IROH_IO_EVENT_LOOP_HPP
#define IROH_IO_EVENT_LOOP_HPP

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <queue>
#include <unordered_set>
#include <vector>

namespace iroh::io {

using TimerId = uint64_t;
inline constexpr TimerId kInvalidTimerId = 0;

// Cooperative single-threaded event loop interface shared by all layers
// (base/dns/relay/quic/net/endpoint) across native and wasm32-emscripten.
class EventLoop {
 public:
  virtual ~EventLoop() = default;

  // Monotonic clock in microseconds (for RTT, timeouts, QUIC timestamps).
  virtual int64_t now_monotonic_us() const = 0;

  // Wall-clock UNIX epoch time in microseconds (for Pkarr SignedPacket seq).
  virtual int64_t now_unix_us() const = 0;

  // Schedules `cb` to run after `delay_ms` milliseconds (clamped to >= 0).
  virtual TimerId schedule_after(int64_t delay_ms,
                                 std::function<void()> cb) = 0;

  // Cancels a pending timer (safe if already fired or invalid).
  virtual void cancel_timer(TimerId id) = 0;

  // Posts `cb` to run asynchronously on the loop's next turn.
  virtual void post(std::function<void()> cb) = 0;

  // Drives one turn of the loop, blocking at most `timeout_ms` (0 = non-blocking).
  // On WASM, the host JS runtime owns the event loop so this is a no-op.
  virtual void poll_once(int timeout_ms) = 0;

  // Runs until `stop()` is called (or no work remains in MockEventLoop).
  virtual void run() = 0;

  // Requests `run()` to exit after the current iteration.
  virtual void stop() = 0;
};

// Deterministic manual-clock EventLoop for offline unit tests in relay/net/endpoint.
class MockEventLoop final : public EventLoop {
 public:
  explicit MockEventLoop(int64_t initial_monotonic_us = 0,
                         int64_t initial_unix_us = 1'700'000'000'000'000LL);

  int64_t now_monotonic_us() const override { return now_monotonic_us_; }
  int64_t now_unix_us() const override { return now_unix_us_; }

  TimerId schedule_after(int64_t delay_ms, std::function<void()> cb) override;
  void cancel_timer(TimerId id) override;
  void post(std::function<void()> cb) override;

  void poll_once(int timeout_ms) override;
  void run() override;
  void stop() override;

  // Manual deterministic clock controls.
  void advance_ms(int64_t delta_ms);
  void advance_us(int64_t delta_us);
  void set_unix_us(int64_t unix_us) { now_unix_us_ = unix_us; }

  // Executes all posted tasks and timers due at or before `now_monotonic_us()`.
  // Returns the number of callbacks executed.
  size_t drain_ready();

  size_t pending_timers() const;
  size_t pending_posts() const { return posts_.size(); }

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

  void prune_cancelled_top();
  bool has_active_timers();

  int64_t now_monotonic_us_ = 0;
  int64_t now_unix_us_ = 0;
  TimerId next_timer_id_ = 1;
  bool stopped_ = false;
  std::priority_queue<TimerEntry, std::vector<TimerEntry>, TimerGreater> timers_;
  std::unordered_set<TimerId> cancelled_;
  std::deque<std::function<void()>> posts_;
};

}  // namespace iroh::io

#endif  // IROH_IO_EVENT_LOOP_HPP
