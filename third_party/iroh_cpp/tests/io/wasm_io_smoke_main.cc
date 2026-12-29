#include <emscripten.h>

#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include "iroh/io/wasm.hpp"

namespace {

iroh::io::WasmEventLoop g_loop;
iroh::io::WasmHttpClient g_http;
iroh::io::WasmWebSocketClient g_ws;
std::shared_ptr<iroh::io::WebSocketConnection> g_ws_conn;

bool g_timer_ok = false;
bool g_http_ok = false;
bool g_ws_ok = false;
bool g_finished = false;
iroh::io::TimerId g_watchdog = iroh::io::kInvalidTimerId;

EM_JS(void, exit_host_process, (int code), {
  if (typeof process !== "undefined" && typeof process.exit === "function") {
    process.exit(code);
  }
});

void MaybeFinish() {
  if (g_finished) return;
  if (g_timer_ok && g_http_ok && g_ws_ok) {
    g_finished = true;
    g_loop.cancel_timer(g_watchdog);
    std::cout << "[wasm-io] ALL CHECKS PASSED (timer + live HTTPS /ping + live WSS ServerChallenge)\n";
    exit_host_process(0);
  }
}

void FailAndExit(const std::string& reason) {
  if (g_finished) return;
  g_finished = true;
  g_loop.cancel_timer(g_watchdog);
  std::cerr << "[wasm-io] FAILED: " << reason << "\n";
  exit_host_process(1);
}

}  // namespace

int main() {
  // Global watchdog timeout (15s).
  g_watchdog = g_loop.schedule_after(15'000, []() { FailAndExit("global timeout"); });

  // 1. Timer + cancel check.
  auto cancelled = g_loop.schedule_after(20, []() {
    FailAndExit("cancelled timer fired");
  });
  g_loop.cancel_timer(cancelled);
  g_loop.schedule_after(30, []() {
    if (g_loop.now_unix_us() < 1'700'000'000'000'000LL) {
      FailAndExit("invalid unix timestamp");
      return;
    }
    g_timer_ok = true;
    std::cout << "[wasm-io] timer ok (mono_us=" << g_loop.now_monotonic_us() << ")\n";
    MaybeFinish();
  });

  // 2. Live HTTPS /ping check via fetch() — explicitly tests trailing-dot FQDN.
  iroh::io::HttpRequest req;
  req.method = iroh::io::HttpMethod::kGet;
  req.url = "https://use1-1.staging-relay.n0.iroh.link./ping";
  req.timeout_ms = 10'000;
  g_http.send(std::move(req), [](iroh::io::HttpResponse resp) {
    if (!resp.error.ok() || resp.status_code != 200) {
      FailAndExit("HTTP /ping failed: status=" + std::to_string(resp.status_code) +
                  " err=" + resp.error.message);
      return;
    }
    g_http_ok = true;
    std::cout << "[wasm-io] HTTP /ping -> 200 OK\n";
    MaybeFinish();
  });

  // 3. Live WSS relay check via WebSocket — explicitly tests trailing-dot FQDN.
  iroh::io::WsConnectOptions opts;
  opts.url = "wss://use1-1.staging-relay.n0.iroh.link./relay";
  opts.subprotocols = {"iroh-relay-v3", "iroh-relay-v2", "iroh-relay-v1"};
  opts.timeout_ms = 10'000;

  iroh::io::WsCallbacks cbs;
  cbs.on_open = [](std::string_view proto) {
    std::cout << "[wasm-io] WSS open subprotocol=" << proto << "\n";
    if (proto != "iroh-relay-v3") {
      FailAndExit("unexpected subprotocol: " + std::string(proto));
    }
  };
  cbs.on_binary = [](std::span<const uint8_t> payload) {
    if (payload.size() != 17 || payload[0] != 0x00) {
      FailAndExit("unexpected first binary frame len=" +
                  std::to_string(payload.size()));
      return;
    }
    std::cout << "[wasm-io] WSS received 17-byte ServerChallenge (tag=0x00)\n";
    if (g_ws_conn) g_ws_conn->close(1000, "wasm smoke done");
    g_ws_ok = true;
    MaybeFinish();
  };
  cbs.on_error = [](std::string_view err) {
    FailAndExit("WSS error: " + std::string(err));
  };

  g_ws_conn = g_ws.connect(std::move(opts), std::move(cbs));
  return 0;
}
