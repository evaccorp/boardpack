#include "iroh/wasm/browser_api.hpp"

#include <emscripten.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/endpoint/config.hpp"
#include "iroh/endpoint/connection.hpp"
#include "iroh/endpoint/endpoint.hpp"
#include "iroh/io/wasm.hpp"
#include "iroh/net/discovery/pkarr_lookup.hpp"

namespace {

// Global single-threaded WASM runtime backing all browser endpoints.
struct WasmRuntime {
  iroh::io::WasmEventLoop loop;
  iroh::io::WasmHttpClient http;
  iroh::io::WasmWebSocketClient ws;

  uint32_t next_handle = 1;
  std::string last_error;
  std::string scratch_str;

  struct EndpointSlot {
    iroh::endpoint::Endpoint endpoint;
    std::shared_ptr<iroh::net::PkarrPublisher> pkarr_publisher;
  };

  struct BiStreamSlot {
    iroh::endpoint::SendStream send;
    iroh::endpoint::RecvStream recv;
  };

  std::unordered_map<uint32_t, std::shared_ptr<EndpointSlot>> endpoints;
  std::unordered_map<uint32_t, iroh::endpoint::Connection> connections;
  std::unordered_map<uint32_t, std::shared_ptr<BiStreamSlot>> bistreams;

  uint32_t alloc_handle() {
    uint32_t id = next_handle++;
    if (id == 0) id = next_handle++;
    return id;
  }
};

WasmRuntime& Runtime() {
  static WasmRuntime rt;
  return rt;
}

const char* ReturnScratch(std::string value) {
  auto& rt = Runtime();
  rt.scratch_str = std::move(value);
  return rt.scratch_str.c_str();
}

// Promise resolution bridge into iroh_browser.mjs (globalThis.__irohWasmPromises).
// kind: 0 = void, 1 = u32 handle, 2 = bytes (Uint8Array copy), 3 = utf8 string
EM_JS(void, iroh_wasm_settle_promise,
      (uint32_t promise_id, int ok, int kind, uint32_t val_u32,
       const char* str_ptr, const uint8_t* bytes_ptr, int bytes_len),
      {
        const map = globalThis.__irohWasmPromises;
        if (!map) return;
        const p = map.get(promise_id);
        if (!p) return;
        map.delete(promise_id);
        if (!ok) {
          const msg = str_ptr ? UTF8ToString(str_ptr) : "iroh-wasm error";
          p.reject(new Error(msg));
          return;
        }
        if (kind === 0) {
          p.resolve(undefined);
        } else if (kind === 1) {
          p.resolve(val_u32 >>> 0);
        } else if (kind === 2) {
          const copy = bytes_len > 0
                           ? HEAPU8.slice(bytes_ptr, bytes_ptr + bytes_len)
                           : new Uint8Array(0);
          p.resolve(copy);
        } else if (kind === 3) {
          p.resolve(str_ptr ? UTF8ToString(str_ptr) : "");
        } else {
          p.resolve(undefined);
        }
      });

void ResolveVoid(uint32_t promise_id) {
  iroh_wasm_settle_promise(promise_id, 1, 0, 0, nullptr, nullptr, 0);
}

void ResolveHandle(uint32_t promise_id, uint32_t handle) {
  iroh_wasm_settle_promise(promise_id, 1, 1, handle, nullptr, nullptr, 0);
}

void ResolveBytes(uint32_t promise_id, std::span<const uint8_t> bytes) {
  iroh_wasm_settle_promise(promise_id, 1, 2, 0, nullptr,
                           bytes.empty() ? nullptr : bytes.data(),
                           static_cast<int>(bytes.size()));
}

void RejectPromise(uint32_t promise_id, const std::string& msg) {
  iroh_wasm_settle_promise(promise_id, 0, 3, 0, msg.c_str(), nullptr, 0);
}

}  // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE const char* iroh_wasm_last_error() {
  return Runtime().last_error.c_str();
}

EMSCRIPTEN_KEEPALIVE uint32_t iroh_wasm_endpoint_bind(const char* config_json) {
  auto& rt = Runtime();
  rt.last_error.clear();

  nlohmann::json cfg = nlohmann::json::object();
  if (config_json != nullptr && config_json[0] != '\0') {
    cfg = nlohmann::json::parse(config_json, nullptr, /*allow_exceptions=*/false);
    if (cfg.is_discarded() || !cfg.is_object()) {
      rt.last_error = "Invalid JSON config passed to iroh_wasm_endpoint_bind";
      return 0;
    }
  }

  const std::string relay_mode_str = cfg.value("relayMode", "staging");
  const bool enable_pkarr = cfg.value("enablePkarr", true);
  const std::string pkarr_mode = cfg.value("pkarrMode", "auto");

  // Build manually from Preset::Empty so staging/prod Pkarr URLs match relayMode
  // cleanly inside browsers (where env vars like IROH_FORCE_STAGING_RELAYS do not exist).
  auto builder = iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty);
  auto secret_key = iroh::base::SecretKey::generate();
  if (cfg.contains("secretKeyHex") && cfg["secretKeyHex"].is_string()) {
    auto sk_res = iroh::base::SecretKey::from_str(cfg["secretKeyHex"].get<std::string>());
    if (sk_res.is_err()) {
      rt.last_error = "Invalid secretKeyHex: " + sk_res.error().message;
      return 0;
    }
    secret_key = sk_res.value();
  }
  builder.secret_key(secret_key);
  builder.use_query_token(true);

  if (cfg.contains("alpns") && cfg["alpns"].is_array()) {
    std::vector<std::vector<uint8_t>> alpns;
    for (const auto& item : cfg["alpns"]) {
      if (item.is_string()) {
        const auto s = item.get<std::string>();
        alpns.emplace_back(s.begin(), s.end());
      }
    }
    builder.alpns(std::move(alpns));
  }

  if (relay_mode_str == "staging") {
    builder.relay_mode(iroh::endpoint::RelayMode::staging());
  } else if (relay_mode_str == "default" || relay_mode_str == "prod") {
    builder.relay_mode(iroh::endpoint::RelayMode::default_mode());
  } else if (relay_mode_str == "disabled") {
    builder.relay_mode(iroh::endpoint::RelayMode::disabled());
  } else if (relay_mode_str == "custom") {
    std::vector<iroh::base::RelayUrl> urls;
    if (cfg.contains("customRelayUrls") && cfg["customRelayUrls"].is_array()) {
      for (const auto& u : cfg["customRelayUrls"]) {
        if (!u.is_string()) continue;
        auto parsed = iroh::base::RelayUrl::parse(u.get<std::string>());
        if (parsed.is_err()) {
          rt.last_error = "Invalid customRelayUrl: " + parsed.error().message;
          return 0;
        }
        urls.push_back(std::move(parsed.value()));
      }
    }
    builder.relay_mode(iroh::endpoint::RelayMode::custom_urls(std::move(urls)));
  } else {
    rt.last_error = "Unknown relayMode: " + relay_mode_str;
    return 0;
  }

  std::shared_ptr<iroh::net::PkarrPublisher> pkarr_pub;
  if (enable_pkarr && pkarr_mode != "none") {
    const bool use_staging_pkarr =
        (pkarr_mode == "staging") ||
        (pkarr_mode == "auto" && relay_mode_str == "staging");
    auto pub_opts = use_staging_pkarr
                        ? iroh::net::PkarrPublisherOptions::n0_staging()
                        : iroh::net::PkarrPublisherOptions::n0_prod();
    auto res_opts = use_staging_pkarr
                        ? iroh::net::PkarrResolverOptions::n0_staging()
                        : iroh::net::PkarrResolverOptions::n0_prod();
    pkarr_pub = std::make_shared<iroh::net::PkarrPublisher>(
        secret_key, &rt.http, &rt.loop, std::move(pub_opts));
    auto pkarr_res =
        std::make_shared<iroh::net::PkarrResolver>(&rt.http, std::move(res_opts));
    builder.address_lookup(pkarr_pub);
    builder.address_lookup(std::move(pkarr_res));
  }

  auto ep_res = builder.bind(rt.loop, rt.http, rt.ws);
  if (ep_res.is_err()) {
    rt.last_error = "Endpoint::bind failed: " + ep_res.error().message;
    return 0;
  }

  const uint32_t handle = rt.alloc_handle();
  auto slot = std::make_shared<WasmRuntime::EndpointSlot>();
  slot->endpoint = std::move(ep_res.value());
  slot->pkarr_publisher = std::move(pkarr_pub);
  rt.endpoints.emplace(handle, std::move(slot));
  return handle;
}

EMSCRIPTEN_KEEPALIVE const char* iroh_wasm_endpoint_id(uint32_t ep_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end()) return "";
  return ReturnScratch(it->second->endpoint.id().to_string());
}

EMSCRIPTEN_KEEPALIVE const char* iroh_wasm_endpoint_addr_json(uint32_t ep_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end()) return "{}";
  nlohmann::json j = it->second->endpoint.addr();
  return ReturnScratch(j.dump());
}

EMSCRIPTEN_KEEPALIVE const char* iroh_wasm_endpoint_home_relay(uint32_t ep_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end()) return "";
  auto st = it->second->endpoint.home_relay_status();
  if (!st.has_value()) return "";
  return ReturnScratch(st->url.to_string());
}

EMSCRIPTEN_KEEPALIVE int iroh_wasm_endpoint_is_online(uint32_t ep_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end()) return 0;
  return it->second->endpoint.is_online() ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE uint32_t iroh_wasm_endpoint_pkarr_publish_count(uint32_t ep_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end() || !it->second->pkarr_publisher) return 0;
  return static_cast<uint32_t>(
      it->second->pkarr_publisher->successful_publishes());
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_endpoint_online(uint32_t ep_id,
                                                    uint32_t promise_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end()) {
    RejectPromise(promise_id, "Invalid endpoint handle");
    return;
  }
  it->second->endpoint.online([promise_id]() { ResolveVoid(promise_id); });
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_endpoint_connect(uint32_t ep_id,
                                                     const char* peer_id_or_addr,
                                                     const char* alpn,
                                                     uint32_t promise_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end()) {
    RejectPromise(promise_id, "Invalid endpoint handle");
    return;
  }
  if (peer_id_or_addr == nullptr || alpn == nullptr) {
    RejectPromise(promise_id, "Null peer or alpn");
    return;
  }

  std::string_view peer_sv(peer_id_or_addr);
  std::string_view alpn_sv(alpn);

  iroh::base::EndpointAddr target_addr;
  if (!peer_sv.empty() && peer_sv.front() == '{') {
    auto j = nlohmann::json::parse(peer_sv, nullptr, /*allow_exceptions=*/false);
    if (j.is_discarded()) {
      RejectPromise(promise_id, "Malformed EndpointAddr JSON");
      return;
    }
    auto addr_res = iroh::base::endpoint_addr_from_json(j);
    if (addr_res.is_err()) {
      RejectPromise(promise_id,
                    "Invalid EndpointAddr JSON: " + addr_res.error().message);
      return;
    }
    target_addr = std::move(addr_res.value());
  } else {
    auto id_res = iroh::base::EndpointId::from_str(peer_sv);
    if (id_res.is_err()) {
      RejectPromise(promise_id, "Invalid EndpointId: " + id_res.error().message);
      return;
    }
    target_addr = iroh::base::EndpointAddr(id_res.value());
  }

  it->second->endpoint.connect(
      target_addr, alpn_sv,
      [promise_id](
          iroh::Result<iroh::endpoint::Connection, iroh::endpoint::ConnectError>
              res) {
        if (res.is_err()) {
          RejectPromise(promise_id, "connect failed: " + res.error().message);
          return;
        }
        auto& runtime = Runtime();
        const uint32_t cid = runtime.alloc_handle();
        runtime.connections.emplace(cid, std::move(res.value()));
        ResolveHandle(promise_id, cid);
      });
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_endpoint_accept(uint32_t ep_id,
                                                    uint32_t promise_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end()) {
    RejectPromise(promise_id, "Invalid endpoint handle");
    return;
  }

  it->second->endpoint.accept(
      [promise_id](std::optional<iroh::endpoint::Incoming> incoming) {
        if (!incoming.has_value()) {
          RejectPromise(promise_id, "Endpoint closed while accepting");
          return;
        }
        incoming->accept(
            [promise_id](iroh::Result<iroh::endpoint::Connection,
                                      iroh::endpoint::ConnectError>
                             res) {
              if (res.is_err()) {
                RejectPromise(promise_id,
                              "incoming accept failed: " + res.error().message);
                return;
              }
              auto& runtime = Runtime();
              const uint32_t cid = runtime.alloc_handle();
              runtime.connections.emplace(cid, std::move(res.value()));
              ResolveHandle(promise_id, cid);
            });
      });
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_endpoint_close(uint32_t ep_id,
                                                   uint32_t promise_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end()) {
    ResolveVoid(promise_id);
    return;
  }
  auto slot = it->second;
  if (slot->pkarr_publisher) {
    slot->pkarr_publisher->stop();
  }
  slot->endpoint.close([ep_id, promise_id]() {
    Runtime().endpoints.erase(ep_id);
    ResolveVoid(promise_id);
  });
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_endpoint_destroy(uint32_t ep_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end()) return;
  if (it->second->pkarr_publisher) {
    it->second->pkarr_publisher->stop();
  }
  it->second->endpoint.close();
  rt.endpoints.erase(it);
}

EMSCRIPTEN_KEEPALIVE const char* iroh_wasm_conn_remote_id(uint32_t conn_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return "";
  auto rid = it->second.try_remote_id();
  return rid.has_value() ? ReturnScratch(rid->to_string()) : "";
}

EMSCRIPTEN_KEEPALIVE const char* iroh_wasm_conn_alpn(uint32_t conn_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return "";
  const auto bytes = it->second.alpn();
  return ReturnScratch(std::string(bytes.begin(), bytes.end()));
}

EMSCRIPTEN_KEEPALIVE const char* iroh_wasm_conn_tls_version(uint32_t conn_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return "";
  return ReturnScratch(it->second.tls_version());
}

EMSCRIPTEN_KEEPALIVE const char* iroh_wasm_conn_negotiated_group(
    uint32_t conn_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return "";
  return ReturnScratch(it->second.negotiated_group());
}

EMSCRIPTEN_KEEPALIVE const char* iroh_wasm_conn_cipher_name(uint32_t conn_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return "";
  return ReturnScratch(it->second.cipher_name());
}

EMSCRIPTEN_KEEPALIVE int iroh_wasm_conn_is_0rtt_accepted(uint32_t conn_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return 0;
  return it->second.is_0rtt_accepted() ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE uint32_t iroh_wasm_conn_open_bi(uint32_t conn_id) {
  auto& rt = Runtime();
  rt.last_error.clear();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) {
    rt.last_error = "Invalid connection handle";
    return 0;
  }
  auto bi_res = it->second.open_bi();
  if (bi_res.is_err()) {
    rt.last_error = "open_bi failed: " + bi_res.error().message;
    return 0;
  }
  const uint32_t sid = rt.alloc_handle();
  auto slot = std::make_shared<WasmRuntime::BiStreamSlot>();
  slot->send = std::move(bi_res.value().first);
  slot->recv = std::move(bi_res.value().second);
  rt.bistreams.emplace(sid, std::move(slot));
  return sid;
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_conn_accept_bi(uint32_t conn_id,
                                                   uint32_t promise_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) {
    RejectPromise(promise_id, "Invalid connection handle");
    return;
  }
  it->second.accept_bi(
      [promise_id](
          iroh::Result<
              std::pair<iroh::endpoint::SendStream, iroh::endpoint::RecvStream>,
              iroh::quic::StreamError>
              res) {
        if (res.is_err()) {
          RejectPromise(promise_id, "accept_bi failed: " + res.error().message);
          return;
        }
        auto& runtime = Runtime();
        const uint32_t sid = runtime.alloc_handle();
        auto slot = std::make_shared<WasmRuntime::BiStreamSlot>();
        slot->send = std::move(res.value().first);
        slot->recv = std::move(res.value().second);
        runtime.bistreams.emplace(sid, std::move(slot));
        ResolveHandle(promise_id, sid);
      });
}

EMSCRIPTEN_KEEPALIVE int iroh_wasm_conn_send_datagram(uint32_t conn_id,
                                                      const uint8_t* ptr,
                                                      int len) {
  auto& rt = Runtime();
  rt.last_error.clear();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) {
    rt.last_error = "Invalid connection handle";
    return 0;
  }
  std::span<const uint8_t> data =
      (ptr != nullptr && len > 0)
          ? std::span<const uint8_t>(ptr, static_cast<size_t>(len))
          : std::span<const uint8_t>{};
  auto res = it->second.send_datagram(data);
  if (res.is_err()) {
    rt.last_error = "send_datagram failed: " + res.error().message;
    return 0;
  }
  return 1;
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_conn_read_datagram(uint32_t conn_id,
                                                       uint32_t promise_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) {
    RejectPromise(promise_id, "Invalid connection handle");
    return;
  }
  it->second.read_datagram(
      [promise_id](
          iroh::Result<std::vector<uint8_t>, iroh::quic::DatagramError> res) {
        if (res.is_err()) {
          RejectPromise(promise_id,
                        "read_datagram failed: " + res.error().message);
          return;
        }
        ResolveBytes(promise_id, res.value());
      });
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_conn_close(uint32_t conn_id,
                                               uint32_t app_code,
                                               const char* reason) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return;
  it->second.close(app_code, reason != nullptr ? std::string_view(reason)
                                             : std::string_view{});
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_conn_destroy(uint32_t conn_id) {
  Runtime().connections.erase(conn_id);
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_bistream_write_all(uint32_t stream_id,
                                                       const uint8_t* ptr,
                                                       int len,
                                                       uint32_t promise_id) {
  auto& rt = Runtime();
  auto it = rt.bistreams.find(stream_id);
  if (it == rt.bistreams.end()) {
    RejectPromise(promise_id, "Invalid stream handle");
    return;
  }
  std::vector<uint8_t> data;
  if (ptr != nullptr && len > 0) {
    data.assign(ptr, ptr + len);
  }
  it->second->send.write_all(
      std::move(data),
      [promise_id](iroh::Result<void, iroh::quic::StreamError> res) {
        if (res.is_err()) {
          RejectPromise(promise_id, "write_all failed: " + res.error().message);
          return;
        }
        ResolveVoid(promise_id);
      });
}

EMSCRIPTEN_KEEPALIVE int iroh_wasm_bistream_finish(uint32_t stream_id) {
  auto& rt = Runtime();
  rt.last_error.clear();
  auto it = rt.bistreams.find(stream_id);
  if (it == rt.bistreams.end()) {
    rt.last_error = "Invalid stream handle";
    return 0;
  }
  auto res = it->second->send.finish();
  if (res.is_err()) {
    rt.last_error = "finish failed: " + res.error().message;
    return 0;
  }
  return 1;
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_bistream_read_to_end(uint32_t stream_id,
                                                         uint32_t max_bytes,
                                                         uint32_t promise_id) {
  auto& rt = Runtime();
  auto it = rt.bistreams.find(stream_id);
  if (it == rt.bistreams.end()) {
    RejectPromise(promise_id, "Invalid stream handle");
    return;
  }
  it->second->recv.read_to_end(
      max_bytes,
      [promise_id](
          iroh::Result<std::vector<uint8_t>, iroh::quic::StreamError> res) {
        if (res.is_err()) {
          RejectPromise(promise_id,
                        "read_to_end failed: " + res.error().message);
          return;
        }
        ResolveBytes(promise_id, res.value());
      });
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_bistream_destroy(uint32_t stream_id) {
  Runtime().bistreams.erase(stream_id);
}

}  // extern "C"

int main() { return 0; }
