#include "iroh/io/wasm.hpp"

#include <cstdint>
#include <emscripten.h>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>

#include "iroh/io/codec.hpp"

namespace iroh::io {

namespace {

class WasmWebSocketConn;

struct WasmWsRegistry {
  uint32_t next_id = 1;
  std::unordered_map<uint32_t, std::shared_ptr<WasmWebSocketConn>> conns;
};

WasmWsRegistry& GetWsRegistry() {
  static WasmWsRegistry reg;
  return reg;
}

EM_JS(void, iroh_wasm_ws_connect,
      (uint32_t id, const char* url_ptr, const char* protos_ptr,
       double timeout_ms),
      {
        const g = (globalThis.__irohIo ||= { timers: new Map(), fetches: new Map(), sockets: new Map() });
        const url = UTF8ToString(url_ptr);
        const protosRaw = UTF8ToString(protos_ptr);
        const protos = protosRaw.length > 0 ? protosRaw.split('\x1e') : [];

        const allocUtf8 = (s) => {
          const n = lengthBytesUTF8(s) + 1;
          const p = _malloc(n);
          stringToUTF8(s, p, n);
          return p;
        };

        let ws;
        try {
          ws = protos.length > 0 ? new WebSocket(url, protos) : new WebSocket(url);
        } catch (err) {
          const msgPtr = allocUtf8(String(err && err.message ? err.message : err));
          setTimeout(() => {
            try {
              _iroh_wasm_on_ws_fatal_error(id, msgPtr);
            } finally {
              _free(msgPtr);
            }
          }, 0);
          return;
        }
        ws.binaryType = 'arraybuffer';

        let opened = false;
        let timer = null;
        if (timeout_ms > 0) {
          timer = setTimeout(() => {
            if (!opened) {
              const msgPtr = allocUtf8('WebSocket connect timed out');
              ws.onopen = null;
              ws.onmessage = null;
              ws.onerror = null;
              ws.onclose = null;
              try { ws.close(); } catch (_) {}
              g.sockets.delete(id);
              try {
                _iroh_wasm_on_ws_fatal_error(id, msgPtr);
              } finally {
                _free(msgPtr);
              }
            }
          }, timeout_ms);
        }

        g.sockets.set(id, { ws, timer });

        ws.onopen = () => {
          opened = true;
          const entry = g.sockets.get(id);
          if (entry && entry.timer !== null) {
            clearTimeout(entry.timer);
            entry.timer = null;
          }
          const protoPtr = allocUtf8(ws.protocol || "");
          _iroh_wasm_on_ws_open(id, protoPtr);
          _free(protoPtr);
        };

        ws.onmessage = (ev) => {
          if (typeof ev.data === 'string') {
            const p = allocUtf8(ev.data);
            _iroh_wasm_on_ws_text(id, p);
            _free(p);
          } else if (ev.data instanceof ArrayBuffer) {
            const u8 = new Uint8Array(ev.data);
            const len = u8.byteLength;
            const p = len > 0 ? _malloc(len) : 0;
            if (len > 0) HEAPU8.set(u8, p);
            _iroh_wasm_on_ws_binary(id, p, len);
            if (p) _free(p);
          } else if (ev.data && typeof ev.data.arrayBuffer === 'function') {
            ev.data.arrayBuffer().then((ab) => {
              const u8 = new Uint8Array(ab);
              const len = u8.byteLength;
              const p = len > 0 ? _malloc(len) : 0;
              if (len > 0) HEAPU8.set(u8, p);
              _iroh_wasm_on_ws_binary(id, p, len);
              if (p) _free(p);
            });
          }
        };

        ws.onerror = () => {
          const msgPtr = allocUtf8('WebSocket error');
          _iroh_wasm_on_ws_error(id, msgPtr);
          _free(msgPtr);
        };

        ws.onclose = (ev) => {
          const entry = g.sockets.get(id);
          if (entry && entry.timer !== null) clearTimeout(entry.timer);
          g.sockets.delete(id);
          const reasonPtr = allocUtf8(ev.reason || "");
          _iroh_wasm_on_ws_close(id, ev.code || 1006, reasonPtr);
          _free(reasonPtr);
        };
      });

EM_JS(int, iroh_wasm_ws_send_binary, (uint32_t id, const uint8_t* ptr, int len), {
  const g = globalThis.__irohIo;
  if (!g || !g.sockets) return 0;
  const entry = g.sockets.get(id);
  if (!entry || !entry.ws || entry.ws.readyState !== 1) return 0;
  const copy = len > 0 ? HEAPU8.slice(ptr, ptr + len) : new Uint8Array(0);
  try {
    entry.ws.send(copy);
    return 1;
  } catch (_) {
    return 0;
  }
});

EM_JS(void, iroh_wasm_ws_close, (uint32_t id, int code, const char* reason_ptr), {
  const g = globalThis.__irohIo;
  if (!g || !g.sockets) return;
  const entry = g.sockets.get(id);
  if (!entry) return;
  if (entry.timer !== null) clearTimeout(entry.timer);
  g.sockets.delete(id);
  const reason = UTF8ToString(reason_ptr);
  try {
    entry.ws.close(code, reason);
  } catch (_) {
    try { entry.ws.close(); } catch (__) {}
  }
});

class WasmWebSocketConn final : public WebSocketConnection {
 public:
  WasmWebSocketConn(uint32_t id, WsCallbacks callbacks)
      : id_(id), callbacks_(std::move(callbacks)) {}

  bool send_binary(std::span<const uint8_t> data) override {
    if (!open_ || closed_) return false;
    return iroh_wasm_ws_send_binary(
               id_, data.empty() ? nullptr : data.data(),
               static_cast<int>(data.size())) == 1;
  }

  void close(uint16_t code, std::string_view reason) override {
    if (closed_) return;
    closed_ = true;
    open_ = false;
    std::string r(reason);
    iroh_wasm_ws_close(id_, static_cast<int>(code), r.c_str());
    GetWsRegistry().conns.erase(id_);
    callbacks_ = {};
  }

  bool is_open() const override { return open_ && !closed_; }

  void handle_open(std::string_view proto) {
    if (closed_) return;
    open_ = true;
    auto cb = callbacks_.on_open;
    if (cb) cb(proto);
  }

  void handle_binary(std::span<const uint8_t> data) {
    if (closed_) return;
    auto cb = callbacks_.on_binary;
    if (cb) cb(data);
  }

  void handle_text(std::string_view text) {
    if (closed_) return;
    auto cb = callbacks_.on_text;
    if (cb) cb(text);
  }

  void handle_error(std::string_view err) {
    if (closed_) return;
    auto cb = callbacks_.on_error;
    if (cb) cb(err);
  }

  void handle_fatal_error(std::string_view err) {
    if (closed_) return;
    closed_ = true;
    open_ = false;
    auto cb = std::move(callbacks_.on_error);
    callbacks_ = {};
    if (cb) cb(err);
  }

  void handle_close(uint16_t code, std::string_view reason) {
    if (closed_) return;
    closed_ = true;
    open_ = false;
    auto on_close = std::move(callbacks_.on_close);
    callbacks_ = {};
    if (on_close) on_close(code, reason);
  }

 private:
  uint32_t id_ = 0;
  WsCallbacks callbacks_;
  bool open_ = false;
  bool closed_ = false;
};

}  // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE void iroh_wasm_on_ws_open(uint32_t id,
                                               const char* proto_cstr) {
  auto& reg = GetWsRegistry();
  auto it = reg.conns.find(id);
  if (it == reg.conns.end()) return;
  auto conn = it->second;
  conn->handle_open(proto_cstr != nullptr ? proto_cstr : "");
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_on_ws_binary(uint32_t id,
                                                 const uint8_t* ptr, int len) {
  auto& reg = GetWsRegistry();
  auto it = reg.conns.find(id);
  if (it == reg.conns.end()) return;
  auto conn = it->second;
  conn->handle_binary(
      ptr != nullptr && len > 0
          ? std::span<const uint8_t>(ptr, static_cast<size_t>(len))
          : std::span<const uint8_t>{});
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_on_ws_text(uint32_t id,
                                               const char* text_cstr) {
  auto& reg = GetWsRegistry();
  auto it = reg.conns.find(id);
  if (it == reg.conns.end()) return;
  auto conn = it->second;
  conn->handle_text(text_cstr != nullptr ? text_cstr : "");
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_on_ws_error(uint32_t id,
                                                const char* err_cstr) {
  auto& reg = GetWsRegistry();
  auto it = reg.conns.find(id);
  if (it == reg.conns.end()) return;
  auto conn = it->second;
  conn->handle_error(err_cstr != nullptr ? err_cstr : "WebSocket error");
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_on_ws_fatal_error(uint32_t id,
                                                      const char* err_cstr) {
  auto& reg = GetWsRegistry();
  auto it = reg.conns.find(id);
  if (it == reg.conns.end()) return;
  auto conn = std::move(it->second);
  reg.conns.erase(it);
  conn->handle_fatal_error(err_cstr != nullptr ? err_cstr : "WebSocket error");
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_on_ws_close(uint32_t id, int code,
                                                const char* reason_cstr) {
  auto& reg = GetWsRegistry();
  auto it = reg.conns.find(id);
  if (it == reg.conns.end()) return;
  auto conn = std::move(it->second);
  reg.conns.erase(it);
  conn->handle_close(static_cast<uint16_t>(code),
                     reason_cstr != nullptr ? reason_cstr : "");
}

}  // extern "C"

std::shared_ptr<WebSocketConnection> WasmWebSocketClient::connect(
    WsConnectOptions options, WsCallbacks callbacks) {
  auto& reg = GetWsRegistry();
  uint32_t id = reg.next_id++;
  if (id == 0) id = reg.next_id++;

  auto conn = std::make_shared<WasmWebSocketConn>(id, std::move(callbacks));
  reg.conns.emplace(id, conn);

  std::string url = options.url;
  // Normalize single trailing dot on FQDN hostnames (e.g. *.iroh.link.) so
  // strict browser/Node TLS SAN matching always succeeds.
  if (auto parsed = ParseUrl(url); parsed.has_value() && !parsed->is_ipv6 &&
                                   !parsed->host.empty() &&
                                   parsed->host.back() == '.') {
    url = parsed->scheme + "://" + parsed->sni_host();
    if (parsed->has_explicit_port) {
      url += ":" + std::to_string(parsed->port);
    }
    url += parsed->target;
  }
  if (!options.auth_token.empty()) {
    url = AppendQueryParam(url, "token", options.auth_token);
  }

  std::string protos;
  for (size_t i = 0; i < options.subprotocols.size(); ++i) {
    if (i > 0) protos.push_back('\x1e');
    protos.append(options.subprotocols[i]);
  }

  iroh_wasm_ws_connect(id, url.c_str(), protos.c_str(),
                       static_cast<double>(options.timeout_ms));
  return conn;
}

}  // namespace iroh::io
