#ifndef IROH_IO_WASM_HPP
#define IROH_IO_WASM_HPP

#include <cstdint>
#include <functional>
#include <memory>

#include "iroh/io/event_loop.hpp"
#include "iroh/io/http_client.hpp"
#include "iroh/io/websocket.hpp"

namespace iroh::io {

// EventLoop backed by Emscripten emscripten_get_now() + JS Date.now() + setTimeout/clearTimeout.
class WasmEventLoop final : public EventLoop {
 public:
  WasmEventLoop();
  ~WasmEventLoop() override;

  int64_t now_monotonic_us() const override;
  int64_t now_unix_us() const override;

  TimerId schedule_after(int64_t delay_ms, std::function<void()> cb) override;
  void cancel_timer(TimerId id) override;
  void post(std::function<void()> cb) override;

  // In browser/Node WASM, the JS runtime drives the event loop asynchronously.
  void poll_once(int timeout_ms) override;
  void run() override;
  void stop() override;
};

// HttpClient backed by JS fetch() + AbortController timeout (browser & Node 22+).
class WasmHttpClient final : public HttpClient {
 public:
  WasmHttpClient() = default;
  ~WasmHttpClient() override = default;

  RequestHandle send(HttpRequest request,
                     std::function<void(HttpResponse)> callback) override;
};

// WebSocketClient backed by JS WebSocket (browser & Node 22+), binaryType="arraybuffer",
// appending ?token=<percent_encoded> when auth_token is set.
class WasmWebSocketClient final : public WebSocketClient {
 public:
  WasmWebSocketClient() = default;
  ~WasmWebSocketClient() override = default;

  std::shared_ptr<WebSocketConnection> connect(WsConnectOptions options,
                                               WsCallbacks callbacks) override;
};

}  // namespace iroh::io

#endif  // IROH_IO_WASM_HPP
