#include "iroh/io/wasm.hpp"

#include <cstdint>
#include <emscripten.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace iroh::io {

namespace {

// HTML5 / Node.js setTimeout clamps delays > INT32_MAX (24.8 days) to 0-1ms.
constexpr int64_t kMaxJsTimeoutMs = 2'147'483'647LL;

struct WasmTimerEntry {
  std::weak_ptr<std::unordered_set<uint32_t>> owner_set;
  std::function<void()> cb;
};

struct WasmTimerRegistry {
  uint32_t next_id = 1;
  std::unordered_map<uint32_t, WasmTimerEntry> callbacks;
};

WasmTimerRegistry& GetTimerRegistry() {
  static WasmTimerRegistry reg;
  return reg;
}

EM_JS(double, iroh_wasm_now_unix_ms, (), {
  return Date.now();
});

EM_JS(void, iroh_wasm_schedule_timer, (uint32_t id, double delay_ms), {
  const root = (typeof Module !== 'undefined' ? Module : globalThis);
  const g = (root.__irohIo ||= { timers: new Map(), fetches: new Map(), sockets: new Map() });
  const uid = id >>> 0;
  const handle = setTimeout(() => {
    g.timers.delete(uid);
    _iroh_wasm_on_timer(uid);
  }, delay_ms > 0 ? delay_ms : 0);
  g.timers.set(uid, handle);
});

EM_JS(void, iroh_wasm_cancel_timer, (uint32_t id), {
  const g = (typeof Module !== 'undefined' ? Module : globalThis).__irohIo;
  if (!g || !g.timers) return;
  const uid = id >>> 0;
  const handle = g.timers.get(uid);
  if (handle !== undefined) {
    clearTimeout(handle);
    g.timers.delete(uid);
  }
});

}  // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE void iroh_wasm_on_timer(uint32_t id) {
  auto& reg = GetTimerRegistry();
  auto it = reg.callbacks.find(id);
  if (it == reg.callbacks.end()) return;
  auto entry = std::move(it->second);
  reg.callbacks.erase(it);
  if (auto owner = entry.owner_set.lock()) {
    owner->erase(id);
  }
  if (entry.cb) entry.cb();
}

}  // extern "C"

WasmEventLoop::WasmEventLoop()
    : owned_timers_(std::make_shared<std::unordered_set<uint32_t>>()) {}

WasmEventLoop::~WasmEventLoop() {
  if (!owned_timers_) return;
  const std::vector<uint32_t> ids(owned_timers_->begin(),
                                  owned_timers_->end());
  owned_timers_->clear();
  auto& reg = GetTimerRegistry();
  std::vector<WasmTimerEntry> graveyard;
  graveyard.reserve(ids.size());
  for (uint32_t id : ids) {
    iroh_wasm_cancel_timer(id);
    auto it = reg.callbacks.find(id);
    if (it != reg.callbacks.end()) {
      graveyard.push_back(std::move(it->second));
      reg.callbacks.erase(it);
    }
  }
}

int64_t WasmEventLoop::now_monotonic_us() const {
  return static_cast<int64_t>(emscripten_get_now() * 1000.0);
}

int64_t WasmEventLoop::now_unix_us() const {
  return static_cast<int64_t>(iroh_wasm_now_unix_ms() * 1000.0);
}

TimerId WasmEventLoop::schedule_after(int64_t delay_ms,
                                      std::function<void()> cb) {
  auto& reg = GetTimerRegistry();
  uint32_t id = reg.next_id++;
  while (id == 0 || reg.callbacks.count(id) > 0) {
    id = reg.next_id++;
  }
  if (owned_timers_) {
    owned_timers_->insert(id);
  }
  reg.callbacks.emplace(id, WasmTimerEntry{owned_timers_, std::move(cb)});
  const int64_t clamped_ms =
      delay_ms < 0 ? 0 : (delay_ms > kMaxJsTimeoutMs ? kMaxJsTimeoutMs : delay_ms);
  iroh_wasm_schedule_timer(id, static_cast<double>(clamped_ms));
  return static_cast<TimerId>(id);
}

void WasmEventLoop::cancel_timer(TimerId id) {
  if (id == kInvalidTimerId || id > 0xFFFF'FFFFULL) return;
  const uint32_t u32_id = static_cast<uint32_t>(id);
  if (!owned_timers_ || owned_timers_->erase(u32_id) == 0) return;
  WasmTimerEntry entry;
  auto& reg = GetTimerRegistry();
  auto it = reg.callbacks.find(u32_id);
  if (it != reg.callbacks.end()) {
    entry = std::move(it->second);
    reg.callbacks.erase(it);
  }
  iroh_wasm_cancel_timer(u32_id);
}

void WasmEventLoop::post(std::function<void()> cb) {
  schedule_after(0, std::move(cb));
}

void WasmEventLoop::poll_once(int /*timeout_ms*/) {}
void WasmEventLoop::run() {}
void WasmEventLoop::stop() {}

}  // namespace iroh::io
