#include "iroh/io/event_loop.hpp"

#include <algorithm>
#include <utility>

namespace iroh::io {

MockEventLoop::MockEventLoop(int64_t initial_monotonic_us,
                             int64_t initial_unix_us)
    : now_monotonic_us_(initial_monotonic_us), now_unix_us_(initial_unix_us) {}

TimerId MockEventLoop::schedule_after(int64_t delay_ms,
                                      std::function<void()> cb) {
  const int64_t clamped_ms = delay_ms < 0 ? 0 : delay_ms;
  const TimerId id = next_timer_id_++;
  timers_.push(TimerEntry{
      now_monotonic_us_ + clamped_ms * 1000LL,
      id,
      std::move(cb),
  });
  return id;
}

void MockEventLoop::cancel_timer(TimerId id) {
  if (id != kInvalidTimerId) {
    cancelled_.insert(id);
  }
}

void MockEventLoop::post(std::function<void()> cb) {
  posts_.push_back(std::move(cb));
}

void MockEventLoop::prune_cancelled_top() {
  while (!timers_.empty() && cancelled_.count(timers_.top().id) > 0) {
    cancelled_.erase(timers_.top().id);
    timers_.pop();
  }
}

bool MockEventLoop::has_active_timers() {
  prune_cancelled_top();
  return !timers_.empty();
}

size_t MockEventLoop::pending_timers() const {
  auto copy = timers_;
  size_t active = 0;
  while (!copy.empty()) {
    if (cancelled_.count(copy.top().id) == 0) ++active;
    copy.pop();
  }
  return active;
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

    prune_cancelled_top();
    if (!timers_.empty() && timers_.top().due_us <= now_monotonic_us_) {
      TimerEntry entry = std::move(const_cast<TimerEntry&>(timers_.top()));
      timers_.pop();
      if (entry.cb) entry.cb();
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
  const int64_t target_mono = now_monotonic_us_ + delta_us;
  const int64_t target_unix = now_unix_us_ + delta_us;

  // Step through due timers in chronological order so callbacks observe exact
  // timestamps when scheduling follow-up timers.
  for (;;) {
    drain_ready();
    prune_cancelled_top();
    if (timers_.empty() || timers_.top().due_us > target_mono) {
      break;
    }
    const int64_t step_us = timers_.top().due_us - now_monotonic_us_;
    if (step_us > 0) {
      now_monotonic_us_ += step_us;
      now_unix_us_ += step_us;
    }
    drain_ready();
  }

  now_monotonic_us_ = target_mono;
  now_unix_us_ = target_unix;
  drain_ready();
}

void MockEventLoop::advance_ms(int64_t delta_ms) {
  advance_us(delta_ms * 1000LL);
}

void MockEventLoop::poll_once(int timeout_ms) {
  if (drain_ready() > 0) return;
  if (timeout_ms <= 0) return;
  prune_cancelled_top();
  if (timers_.empty()) {
    advance_ms(timeout_ms);
    return;
  }
  const int64_t max_us = static_cast<int64_t>(timeout_ms) * 1000LL;
  const int64_t next_delta = timers_.top().due_us - now_monotonic_us_;
  advance_us(std::min(max_us, std::max<int64_t>(0, next_delta)));
}

void MockEventLoop::run() {
  stopped_ = false;
  while (!stopped_) {
    drain_ready();
    if (stopped_) break;
    if (!has_active_timers()) break;
    const int64_t delta = timers_.top().due_us - now_monotonic_us_;
    advance_us(std::max<int64_t>(0, delta));
  }
}

void MockEventLoop::stop() { stopped_ = true; }

}  // namespace iroh::io
