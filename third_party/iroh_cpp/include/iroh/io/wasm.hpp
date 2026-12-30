#ifndef IROH_IO_WASM_HPP
#define IROH_IO_WASM_HPP

#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_set>

#include "iroh/io/event_loop.hpp"
#include "iroh/io/http_client.hpp"
#include "iroh/io/websocket.hpp"

namespace iroh::io {

// EventLoop backed by Emscripten emscripten_get_now() + JS Date.now() + setTimeout/clearTimeout.
class WasmEventLoop final : public EventLoop {
 public:
  WasmEventLoop();
  ~WasmEventLoop() override;

  WasmEventLoop(const WasmEventLoop&) = delete;
  WasmEventLoop& operator=(const WasmEventLoop&) = delete;

  int64_t now_monotonic_us() const override;
  int64_t now_unix_us() const override;

  TimerId schedule_after(int64_t delay_ms, std::function<void()> cb) override;
  void cancel_timer(TimerId id) override;
  void post(std::function<void()> cb) override;

  // In browser/Node WASM, the JS runtime drives the event loop asynchronously.
  void poll_once(int timeout_ms) override;
  void run() override;
  void stop() override;

 private:
  std::shared_ptr<std::unordered_set<uint32_t>> owned_timers_;
};

// HttpClient backed by JS fetch() + AbortController timeout (browser & Node 22+).
class WasmHttpClient final : public HttpClient {
 public:
  WasmHttpClient();
  ~WasmHttpClient() override;

  WasmHttpClient(const WasmHttpClient&) = delete;
  WasmHttpClient& operator=(const WasmHttpClient&) = delete;

  void set_block_private_ips(bool block) { block_private_ips_ = block; }
  bool block_private_ips() const { return block_private_ips_; }

  RequestHandle send(HttpRequest request,
                     std::function<void(HttpResponse)> callback) override;

 private:
  std::shared_ptr<std::unordered_set<uint32_t>> owned_requests_;
  bool block_private_ips_ = false;
};

// WebSocketClient backed by JS WebSocket (browser & Node 22+), binaryType="arraybuffer",
// appending ?token=<percent_encoded> when auth_token is set.
class WasmWebSocketClient final : public WebSocketClient {
 public:
  WasmWebSocketClient();
  ~WasmWebSocketClient() override;

  WasmWebSocketClient(const WasmWebSocketClient&) = delete;
  WasmWebSocketClient& operator=(const WasmWebSocketClient&) = delete;

  void set_block_private_ips(bool block) { block_private_ips_ = block; }
  bool block_private_ips() const { return block_private_ips_; }

  std::shared_ptr<WebSocketConnection> connect(WsConnectOptions options,
                                               WsCallbacks callbacks) override;

 private:
  std::shared_ptr<std::unordered_set<uint32_t>> owned_sockets_;
  bool block_private_ips_ = false;
};

}  // namespace iroh::io

#endif  // IROH_IO_WASM_HPP
