#include "iroh/io/wasm.hpp"

#include <cstdint>
#include <emscripten.h>
#include <unordered_map>
#include <utility>

namespace iroh::io {

namespace {

struct WasmTimerRegistry {
  uint32_t next_id = 1;
  std::unordered_map<uint32_t, std::function<void()>> callbacks;
};

WasmTimerRegistry& GetTimerRegistry() {
  static WasmTimerRegistry reg;
  return reg;
}

EM_JS(double, iroh_wasm_now_unix_ms, (), {
  return Date.now();
});

EM_JS(void, iroh_wasm_schedule_timer, (uint32_t id, double delay_ms), {
  const g = (globalThis.__irohIo ||= { timers: new Map(), fetches: new Map(), sockets: new Map() });
  const handle = setTimeout(() => {
    g.timers.delete(id);
    _iroh_wasm_on_timer(id);
  }, delay_ms > 0 ? delay_ms : 0);
  g.timers.set(id, handle);
});

EM_JS(void, iroh_wasm_cancel_timer, (uint32_t id), {
  const g = globalThis.__irohIo;
  if (!g || !g.timers) return;
  const handle = g.timers.get(id);
  if (handle !== undefined) {
    clearTimeout(handle);
    g.timers.delete(id);
  }
});

}  // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE void iroh_wasm_on_timer(uint32_t id) {
  auto& reg = GetTimerRegistry();
  auto it = reg.callbacks.find(id);
  if (it == reg.callbacks.end()) return;
  auto cb = std::move(it->second);
  reg.callbacks.erase(it);
  if (cb) cb();
}

}  // extern "C"

WasmEventLoop::WasmEventLoop() = default;
WasmEventLoop::~WasmEventLoop() = default;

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
  if (id == 0) id = reg.next_id++;
  reg.callbacks.emplace(id, std::move(cb));
  const double ms = delay_ms < 0 ? 0.0 : static_cast<double>(delay_ms);
  iroh_wasm_schedule_timer(id, ms);
  return static_cast<TimerId>(id);
}

void WasmEventLoop::cancel_timer(TimerId id) {
  if (id == kInvalidTimerId) return;
  const uint32_t u32_id = static_cast<uint32_t>(id);
  GetTimerRegistry().callbacks.erase(u32_id);
  iroh_wasm_cancel_timer(u32_id);
}

void WasmEventLoop::post(std::function<void()> cb) {
  schedule_after(0, std::move(cb));
}

void WasmEventLoop::poll_once(int /*timeout_ms*/) {}
void WasmEventLoop::run() {}
void WasmEventLoop::stop() {}

}  // namespace iroh::io
