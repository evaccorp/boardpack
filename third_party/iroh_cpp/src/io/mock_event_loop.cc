#include "iroh/io/event_loop.hpp"

#include <algorithm>
#include <limits>
#include <utility>

namespace iroh::io {

namespace {

int64_t SaturatingAddUs(int64_t base_us, int64_t delta_us) {
  if (delta_us <= 0) return base_us;
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  if (base_us > 0 && delta_us > kMax - base_us) return kMax;
  return base_us + delta_us;
}

int64_t MsToUsSaturating(int64_t ms) {
  if (ms <= 0) return 0;
  constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
  if (ms > kMax / 1000LL) return kMax;
  return ms * 1000LL;
}

}  // namespace

MockEventLoop::MockEventLoop(int64_t initial_monotonic_us,
                             int64_t initial_unix_us)
    : now_monotonic_us_(initial_monotonic_us), now_unix_us_(initial_unix_us) {}

TimerId MockEventLoop::schedule_after(int64_t delay_ms,
                                      std::function<void()> cb) {
  TimerId id = next_timer_id_++;
  if (id == kInvalidTimerId) id = next_timer_id_++;
  const int64_t due_us =
      SaturatingAddUs(now_monotonic_us_, MsToUsSaturating(delay_ms));
  timers_.emplace(TimerKey{due_us, id}, std::move(cb));
  timer_due_by_id_.emplace(id, due_us);
  return id;
}

void MockEventLoop::cancel_timer(TimerId id) {
  if (id == kInvalidTimerId) return;
  auto it = timer_due_by_id_.find(id);
  if (it == timer_due_by_id_.end()) return;
  // Extract node and erase tracking entry before destroying the closure so
  // re-entrant destructor calls observe consistent map state.
  auto node = timers_.extract(TimerKey{it->second, id});
  timer_due_by_id_.erase(it);
  (void)node;
}

void MockEventLoop::post(std::function<void()> cb) {
  posts_.push_back(std::move(cb));
}

size_t MockEventLoop::drain_ready() {
  size_t executed = 0;
  for (;;) {
    bool did_work = false;

    while (!posts_.empty()) {
      auto fn = std::move(posts_.front());
      posts_.pop_front();
      if (fn) fn();
      ++executed;
      did_work = true;
    }

    if (!timers_.empty() && timers_.begin()->first.due_us <= now_monotonic_us_) {
      auto node = timers_.extract(timers_.begin());
      timer_due_by_id_.erase(node.key().id);
      if (node.mapped()) node.mapped()();
      ++executed;
      did_work = true;
    }

    if (!did_work) break;
  }
  return executed;
}

void MockEventLoop::advance_us(int64_t delta_us) {
  if (delta_us <= 0) {
    drain_ready();
    return;
  }
  const int64_t target_mono = SaturatingAddUs(now_monotonic_us_, delta_us);
  const int64_t target_unix = SaturatingAddUs(now_unix_us_, delta_us);

  // Step through due timers in chronological order so callbacks observe exact
  // timestamps when scheduling follow-up timers.
  for (;;) {
    drain_ready();
    if (timers_.empty() || timers_.begin()->first.due_us > target_mono) {
      break;
    }
    const int64_t step_us = timers_.begin()->first.due_us - now_monotonic_us_;
    if (step_us > 0) {
      now_monotonic_us_ = SaturatingAddUs(now_monotonic_us_, step_us);
      now_unix_us_ = SaturatingAddUs(now_unix_us_, step_us);
    }
    drain_ready();
  }

  now_monotonic_us_ = target_mono;
  now_unix_us_ = target_unix;
  drain_ready();
}

void MockEventLoop::advance_ms(int64_t delta_ms) {
  if (delta_ms <= 0) {
    advance_us(0);
    return;
  }
  advance_us(MsToUsSaturating(delta_ms));
}

void MockEventLoop::poll_once(int timeout_ms) {
  if (drain_ready() > 0) return;
  if (timeout_ms <= 0) return;
  if (timers_.empty()) {
    advance_ms(timeout_ms);
    return;
  }
  const int64_t max_us = static_cast<int64_t>(timeout_ms) * 1000LL;
  const int64_t next_delta =
      timers_.begin()->first.due_us > now_monotonic_us_
          ? (timers_.begin()->first.due_us - now_monotonic_us_)
          : 0;
  advance_us(std::min(max_us, next_delta));
}

void MockEventLoop::run() {
  stopped_ = false;
  while (!stopped_) {
    drain_ready();
    if (stopped_) break;
    if (timers_.empty()) break;
    const int64_t delta =
        timers_.begin()->first.due_us > now_monotonic_us_
            ? (timers_.begin()->first.due_us - now_monotonic_us_)
            : 0;
    advance_us(delta);
  }
}

void MockEventLoop::stop() { stopped_ = true; }

}  // namespace iroh::io
