#include "iroh/io/wasm.hpp"

#include <cstdint>
#include <emscripten.h>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "iroh/io/codec.hpp"

namespace iroh::io {

namespace {

constexpr int64_t kMaxJsTimeoutMs = 2'147'483'647LL;
constexpr size_t kDefaultMaxWsMessageBytes = 1024 * 1024;

class WasmWebSocketState;

struct WasmWsRegistry {
  uint32_t next_id = 1;
  std::unordered_map<uint32_t, std::shared_ptr<WasmWebSocketState>> conns;
};

WasmWsRegistry& GetWsRegistry() {
  static WasmWsRegistry reg;
  return reg;
}

EM_JS(void, iroh_wasm_ws_fail_async, (uint32_t id, const char* msg_ptr), {
  const root = (typeof Module !== 'undefined' ? Module : globalThis);
  const g = (root.__irohIo ||= { timers: new Map(), fetches: new Map(), sockets: new Map() });
  const uid = id >>> 0;
  const msg = UTF8ToString(msg_ptr >>> 0);
  const failEntry = { ws: null, timer: null, closed: false };
  failEntry.timer = setTimeout(() => {
    if (failEntry.closed || g.sockets.get(uid) !== failEntry) return;
    g.sockets.delete(uid);
    const n = lengthBytesUTF8(msg) + 1;
    const p = _malloc(n) >>> 0;
    if (p) stringToUTF8(msg, p, n);
    try {
      _iroh_wasm_on_ws_fatal_error(uid, p);
    } finally {
      if (p) _free(p);
    }
  }, 0);
  g.sockets.set(uid, failEntry);
});

EM_JS(void, iroh_wasm_ws_connect,
      (uint32_t id, const char* url_ptr, const char* protos_ptr,
       double timeout_ms, double max_msg_bytes),
      {
        const root = (typeof Module !== 'undefined' ? Module : globalThis);
        const g = (root.__irohIo ||= { timers: new Map(), fetches: new Map(), sockets: new Map() });
        const uid = id >>> 0;
        const url = UTF8ToString(url_ptr >>> 0);
        const protosRaw = UTF8ToString(protos_ptr >>> 0);
        const protos = protosRaw.length > 0 ? protosRaw.split('\x1e') : [];

        const allocUtf8 = (s) => {
          const n = lengthBytesUTF8(s) + 1;
          const p = _malloc(n) >>> 0;
          if (!p) return 0;
          stringToUTF8(s, p, n);
          return p;
        };

        let ws;
        try {
          ws = protos.length > 0 ? new WebSocket(url, protos) : new WebSocket(url);
        } catch (err) {
          const errStr = String(err && err.message ? err.message : err);
          const timer = setTimeout(() => {
            g.sockets.delete(uid);
            const msgPtr = allocUtf8(errStr);
            try {
              _iroh_wasm_on_ws_fatal_error(uid, msgPtr);
            } finally {
              if (msgPtr) _free(msgPtr);
            }
          }, 0);
          g.sockets.set(uid, { ws: null, timer, closed: false });
          return;
        }
        ws.binaryType = 'arraybuffer';

        const socketEntry = { ws, timer: null, closed: false };
        const detachAndFail = (reason, closeCode) => {
          if (socketEntry.closed) return;
          socketEntry.closed = true;
          if (socketEntry.timer !== null) {
            clearTimeout(socketEntry.timer);
            socketEntry.timer = null;
          }
          ws.onopen = null;
          ws.onmessage = null;
          ws.onerror = null;
          ws.onclose = null;
          g.sockets.delete(uid);
          try { ws.close(closeCode || 1002); } catch (_) {
            try { ws.close(); } catch (__) {}
          }
          const msgPtr = allocUtf8(reason);
          try {
            _iroh_wasm_on_ws_fatal_error(uid, msgPtr);
          } finally {
            if (msgPtr) _free(msgPtr);
          }
        };

        let opened = false;
        if (timeout_ms > 0) {
          socketEntry.timer = setTimeout(() => {
            if (!opened && !socketEntry.closed) {
              detachAndFail('WebSocket connect timed out', 1000);
            }
          }, timeout_ms);
        }

        g.sockets.set(uid, socketEntry);

        ws.onopen = () => {
          if (socketEntry.closed) return;
          opened = true;
          if (socketEntry.timer !== null) {
            clearTimeout(socketEntry.timer);
            socketEntry.timer = null;
          }
          const selected = ws.protocol || "";
          if (selected.length > 0 && !protos.includes(selected)) {
            detachAndFail('Server selected unrequested WebSocket subprotocol', 1002);
            return;
          }
          const protoPtr = allocUtf8(selected);
          if (!protoPtr) {
            detachAndFail('WASM OOM allocating WebSocket subprotocol', 1011);
            return;
          }
          try {
            _iroh_wasm_on_ws_open(uid, protoPtr);
          } finally {
            _free(protoPtr);
          }
        };

        ws.onmessage = (ev) => {
          if (socketEntry.closed) return;
          if (typeof ev.data === 'string') {
            const u8 = new TextEncoder().encode(ev.data);
            if (u8.byteLength > max_msg_bytes) {
              detachAndFail('WebSocket text message exceeds max_message_size', 1009);
              return;
            }
            const len = u8.byteLength >>> 0;
            let p = 0;
            try {
              if (len > 0) {
                p = _malloc(len) >>> 0;
                if (!p) {
                  detachAndFail('WASM OOM allocating WebSocket text message', 1011);
                  return;
                }
                HEAPU8.set(u8, p);
              }
              _iroh_wasm_on_ws_text(uid, p, len);
            } finally {
              if (p) _free(p);
            }
          } else if (ev.data instanceof ArrayBuffer) {
            const u8 = new Uint8Array(ev.data);
            if (u8.byteLength > max_msg_bytes) {
              detachAndFail('WebSocket frame exceeds max_message_size', 1009);
              return;
            }
            const len = u8.byteLength >>> 0;
            let p = 0;
            try {
              if (len > 0) {
                p = _malloc(len) >>> 0;
                if (!p) {
                  detachAndFail('WASM OOM allocating WebSocket binary frame', 1011);
                  return;
                }
                HEAPU8.set(u8, p);
              }
              _iroh_wasm_on_ws_binary(uid, p, len);
            } finally {
              if (p) _free(p);
            }
          } else if (ev.data && typeof ev.data.arrayBuffer === 'function') {
            if (typeof ev.data.size === 'number' && ev.data.size > max_msg_bytes) {
              detachAndFail('WebSocket frame exceeds max_message_size', 1009);
              return;
            }
            ev.data.arrayBuffer().then((ab) => {
              if (socketEntry.closed || g.sockets.get(uid) !== socketEntry) return;
              const u8 = new Uint8Array(ab);
              if (u8.byteLength > max_msg_bytes) {
                detachAndFail('WebSocket frame exceeds max_message_size', 1009);
                return;
              }
              const len = u8.byteLength >>> 0;
              let p = 0;
              try {
                if (len > 0) {
                  p = _malloc(len) >>> 0;
                  if (!p) {
                    detachAndFail('WASM OOM allocating WebSocket binary frame', 1011);
                    return;
                  }
                  HEAPU8.set(u8, p);
                }
                _iroh_wasm_on_ws_binary(uid, p, len);
              } finally {
                if (p) _free(p);
              }
            }).catch(() => {});
          }
        };

        ws.onerror = () => {
          if (socketEntry.closed) return;
          const msgPtr = allocUtf8('WebSocket error');
          try {
            _iroh_wasm_on_ws_error(uid, msgPtr);
          } finally {
            if (msgPtr) _free(msgPtr);
          }
        };

        ws.onclose = (ev) => {
          if (socketEntry.closed) return;
          socketEntry.closed = true;
          if (socketEntry.timer !== null) {
            clearTimeout(socketEntry.timer);
            socketEntry.timer = null;
          }
          ws.onopen = null;
          ws.onmessage = null;
          ws.onerror = null;
          ws.onclose = null;
          g.sockets.delete(uid);
          const u8 = new TextEncoder().encode(ev && ev.reason ? String(ev.reason) : "");
          const len = u8.byteLength >>> 0;
          let p = 0;
          try {
            if (len > 0) {
              p = _malloc(len) >>> 0;
              if (p) HEAPU8.set(u8, p);
            }
            _iroh_wasm_on_ws_close(uid, (ev && ev.code) ? ev.code : 1006, p, p ? len : 0);
          } finally {
            if (p) _free(p);
          }
        };
      });

EM_JS(int, iroh_wasm_ws_send_binary,
      (uint32_t id, const uint8_t* ptr, uint32_t len),
      {
        const g = (typeof Module !== 'undefined' ? Module : globalThis).__irohIo;
        if (!g || !g.sockets) return 0;
        const entry = g.sockets.get(id >>> 0);
        if (!entry || entry.closed || !entry.ws || entry.ws.readyState !== 1) return 0;
        const uPtr = ptr >>> 0;
        const uLen = len >>> 0;
        const kMaxBuffered = 16 * 1024 * 1024;
        const buffered = Number(entry.ws.bufferedAmount || 0);
        if (uLen > kMaxBuffered || buffered > kMaxBuffered - uLen) return 0;
        const copy = uLen > 0 ? HEAPU8.slice(uPtr, uPtr + uLen) : new Uint8Array(0);
        try {
          entry.ws.send(copy);
          return 1;
        } catch (_) {
          return 0;
        }
      });

EM_JS(void, iroh_wasm_ws_close,
      (uint32_t id, int code, const char* reason_ptr, uint32_t reason_len),
      {
        const g = (typeof Module !== 'undefined' ? Module : globalThis).__irohIo;
        if (!g || !g.sockets) return;
        const uid = id >>> 0;
        const entry = g.sockets.get(uid);
        if (!entry) return;
        entry.closed = true;
        if (entry.timer !== null) {
          clearTimeout(entry.timer);
          entry.timer = null;
        }
        g.sockets.delete(uid);
        if (entry.ws) {
          entry.ws.onopen = null;
          entry.ws.onmessage = null;
          entry.ws.onerror = null;
          entry.ws.onclose = null;
          try {
            if (code === 1005) {
              entry.ws.close();
            } else {
              const uPtr = reason_ptr >>> 0;
              const uLen = reason_len >>> 0;
              const reason = (uPtr && uLen > 0)
                  ? new TextDecoder('utf-8', { ignoreBOM: true }).decode(HEAPU8.slice(uPtr, uPtr + uLen))
                  : "";
              const wireCode = (code === 1000 || (code >= 3000 && code <= 4999)) ? code : 1000;
              entry.ws.close(wireCode, reason);
            }
          } catch (_) {
            try { entry.ws.close(); } catch (__) {}
          }
        }
      });

class WasmWebSocketState final {
 public:
  WasmWebSocketState(uint32_t id,
                     std::weak_ptr<std::unordered_set<uint32_t>> owner_set,
                     WsCallbacks callbacks)
      : id_(id),
        owner_set_(std::move(owner_set)),
        callbacks_(std::move(callbacks)) {}

  bool send_binary(std::span<const uint8_t> data) {
    if (!open_ || closed_) return false;
    if (data.size() >
        static_cast<size_t>(std::numeric_limits<uint32_t>::max())) {
      return false;
    }
    return iroh_wasm_ws_send_binary(
               id_, data.empty() ? nullptr : data.data(),
               static_cast<uint32_t>(data.size())) == 1;
  }

  void close(uint16_t code, std::string_view reason) {
    if (closed_) return;
    closed_ = true;
    open_ = false;
    if (code == 1005) {
      iroh_wasm_ws_close(id_, 1005, nullptr, 0);
    } else {
      const uint16_t norm_code =
          (code == 1000 || (code >= 3000 && code <= 4999)) ? code : 1000;
      std::string r = TruncateUtf8Bytes(reason, 123);
      iroh_wasm_ws_close(id_, static_cast<int>(norm_code),
                         r.empty() ? nullptr : r.data(),
                         static_cast<uint32_t>(r.size()));
    }
    if (auto owner = owner_set_.lock()) {
      owner->erase(id_);
    }
    GetWsRegistry().conns.erase(id_);
    callbacks_ = {};
  }

  bool is_open() const { return open_ && !closed_; }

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
    if (auto owner = owner_set_.lock()) {
      owner->erase(id_);
    }
    auto cb = std::move(callbacks_.on_error);
    callbacks_ = {};
    if (cb) cb(err);
  }

  void handle_close(uint16_t code, std::string_view reason) {
    if (closed_) return;
    closed_ = true;
    open_ = false;
    if (auto owner = owner_set_.lock()) {
      owner->erase(id_);
    }
    auto on_close = std::move(callbacks_.on_close);
    callbacks_ = {};
    if (on_close) on_close(code, reason);
  }

 private:
  uint32_t id_ = 0;
  std::weak_ptr<std::unordered_set<uint32_t>> owner_set_;
  WsCallbacks callbacks_;
  bool open_ = false;
  bool closed_ = false;
};

// External RAII connection handle returned to callers. Dropping the last
// user-held WebSocketConnection automatically closes and unregisters the JS
// WebSocket so connections cannot leak in GetWsRegistry().
class WasmWebSocketHandle final : public WebSocketConnection {
 public:
  explicit WasmWebSocketHandle(std::shared_ptr<WasmWebSocketState> state)
      : state_(std::move(state)) {}

  ~WasmWebSocketHandle() override {
    if (state_) {
      state_->close(1000, "");
    }
  }

  bool send_binary(std::span<const uint8_t> data) override {
    return state_ && state_->send_binary(data);
  }

  void close(uint16_t code, std::string_view reason) override {
    if (state_) {
      state_->close(code, reason);
    }
  }

  bool is_open() const override { return state_ && state_->is_open(); }

 private:
  std::shared_ptr<WasmWebSocketState> state_;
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
                                                 const uint8_t* ptr,
                                                 uint32_t len) {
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
                                               const char* text_ptr,
                                               uint32_t text_len) {
  auto& reg = GetWsRegistry();
  auto it = reg.conns.find(id);
  if (it == reg.conns.end()) return;
  auto conn = it->second;
  conn->handle_text(
      text_ptr != nullptr && text_len > 0
          ? std::string_view(text_ptr, static_cast<size_t>(text_len))
          : std::string_view{});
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
                                                const char* reason_ptr,
                                                uint32_t reason_len) {
  auto& reg = GetWsRegistry();
  auto it = reg.conns.find(id);
  if (it == reg.conns.end()) return;
  auto conn = std::move(it->second);
  reg.conns.erase(it);
  conn->handle_close(
      static_cast<uint16_t>(code),
      reason_ptr != nullptr && reason_len > 0
          ? std::string_view(reason_ptr, static_cast<size_t>(reason_len))
          : std::string_view{});
}

}  // extern "C"

WasmWebSocketClient::WasmWebSocketClient()
    : owned_sockets_(std::make_shared<std::unordered_set<uint32_t>>()) {}

WasmWebSocketClient::~WasmWebSocketClient() {
  if (!owned_sockets_) return;
  auto& reg = GetWsRegistry();
  // Snapshot IDs because state->close() mutates owned_sockets_ and reg.conns.
  const std::vector<uint32_t> ids(owned_sockets_->begin(),
                                  owned_sockets_->end());
  owned_sockets_->clear();
  for (uint32_t id : ids) {
    auto it = reg.conns.find(id);
    if (it != reg.conns.end() && it->second) {
      auto st = it->second;
      st->close(1000, "");
    } else {
      iroh_wasm_ws_close(id, 1000, nullptr, 0);
      reg.conns.erase(id);
    }
  }
}

std::shared_ptr<WebSocketConnection> WasmWebSocketClient::connect(
    WsConnectOptions options, WsCallbacks callbacks) {
  auto& reg = GetWsRegistry();
  uint32_t id = reg.next_id++;
  while (id == 0 || reg.conns.count(id) > 0) {
    id = reg.next_id++;
  }

  if (owned_sockets_) {
    owned_sockets_->insert(id);
  }
  auto state = std::make_shared<WasmWebSocketState>(
      id, owned_sockets_, std::move(callbacks));
  reg.conns.emplace(id, state);
  auto handle = std::make_shared<WasmWebSocketHandle>(state);

  std::string parse_err;
  auto parsed = ParseUrl(options.url, &parse_err);
  if (!parsed.has_value() ||
      (parsed->scheme != "ws" && parsed->scheme != "wss")) {
    const std::string msg =
        parse_err.empty() ? "WebSocket URL must use ws:// or wss://"
                          : parse_err;
    iroh_wasm_ws_fail_async(id, msg.c_str());
    return handle;
  }

  const bool effective_block_private =
      block_private_ips_ || options.block_private_ips;
  if (effective_block_private &&
      IsDisallowedPeerHost(parsed->host, parsed->is_ipv6)) {
    iroh_wasm_ws_fail_async(id, "Blocked private/disallowed peer host");
    return handle;
  }

  if (!options.auth_token.empty() &&
      !IsValidHttpHeaderValue(options.auth_token)) {
    iroh_wasm_ws_fail_async(id, "Invalid characters in WebSocket auth_token");
    return handle;
  }

  std::unordered_set<std::string> seen_protos;
  for (const auto& proto : options.subprotocols) {
    if (!IsValidHttpToken(proto)) {
      iroh_wasm_ws_fail_async(id, "Invalid WebSocket subprotocol token");
      return handle;
    }
    if (!seen_protos.insert(proto).second) {
      iroh_wasm_ws_fail_async(id, "Duplicate WebSocket subprotocol");
      return handle;
    }
  }

  if (!options.extra_headers.empty()) {
    iroh_wasm_ws_fail_async(
        id, "Custom WebSocket extra_headers are not supported in WASM");
    return handle;
  }

  // Normalize single trailing dot on FQDN hostnames (e.g. *.iroh.link.) and
  // always serialize from ParsedUrl to avoid raw C-string NUL truncation.
  std::string url = parsed->canonical_url(/*strip_trailing_dot=*/true);
  if (!options.auth_token.empty()) {
    url = AppendQueryParam(url, "token", options.auth_token);
  }

  std::string protos;
  for (size_t i = 0; i < options.subprotocols.size(); ++i) {
    if (i > 0) protos.push_back('\x1e');
    protos.append(options.subprotocols[i]);
  }

  const int64_t clamped_timeout_ms =
      options.timeout_ms < 0
          ? 0
          : (options.timeout_ms > kMaxJsTimeoutMs ? kMaxJsTimeoutMs
                                                  : options.timeout_ms);
  const size_t max_msg_size = options.max_message_size > 0
                                  ? options.max_message_size
                                  : kDefaultMaxWsMessageBytes;

  iroh_wasm_ws_connect(id, url.c_str(), protos.c_str(),
                       static_cast<double>(clamped_timeout_ms),
                       static_cast<double>(max_msg_size));
  return handle;
}

}  // namespace iroh::io
