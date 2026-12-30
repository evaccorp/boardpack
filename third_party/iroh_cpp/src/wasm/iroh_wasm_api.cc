#include "iroh/wasm/browser_api.hpp"

#include <emscripten.h>
#include <openssl/crypto.h>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <limits>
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

constexpr int kMaxWasmWriteBytes = 64 * 1024 * 1024;
constexpr uint32_t kMaxWasmReadToEndBytes = 64U * 1024U * 1024U;
constexpr int kMaxWasmDatagramBytes = 65535;
constexpr size_t kMaxPendingAcceptHandshakes = 32;
constexpr size_t kMaxReadyAcceptConns = 64;

enum class OfficialN0Tier {
  kNone,
  kProd,
  kStaging,
};

OfficialN0Tier ClassifyOfficialN0Relay(const iroh::base::RelayUrl& url) {
  if (url.scheme() != "https" && url.scheme() != "wss") {
    return OfficialN0Tier::kNone;
  }
  const std::string_view serialized = url.as_str();
  const size_t auth_start = url.scheme().size() + 3;
  const size_t path_slash = serialized.find('/', auth_start);
  const std::string_view authority =
      (path_slash == std::string_view::npos)
          ? serialized.substr(auth_start)
          : serialized.substr(auth_start, path_slash - auth_start);
  if (authority.find('@') != std::string_view::npos ||
      url.query().has_value() || url.fragment().has_value()) {
    return OfficialN0Tier::kNone;
  }
  const auto eff_port = url.port_or_known_default();
  if (!eff_port.has_value() || *eff_port != 443) {
    return OfficialN0Tier::kNone;
  }
  if (url.path() != "/") {
    return OfficialN0Tier::kNone;
  }
  auto dom_opt = url.domain();
  if (!dom_opt.has_value()) {
    return OfficialN0Tier::kNone;
  }
  std::string_view host = *dom_opt;
  if (!host.empty() && host.back() == '.') {
    host.remove_suffix(1);
  }
  if (host.empty() || host.back() == '.') {
    return OfficialN0Tier::kNone;
  }

  constexpr std::string_view kProdSuffix = ".relay.n0.iroh.link";
  constexpr std::string_view kStagingSuffix = ".staging-relay.n0.iroh.link";
  OfficialN0Tier tier = OfficialN0Tier::kNone;
  std::string_view prefix;
  if (host.size() > kStagingSuffix.size() &&
      host.substr(host.size() - kStagingSuffix.size()) == kStagingSuffix) {
    tier = OfficialN0Tier::kStaging;
    prefix = host.substr(0, host.size() - kStagingSuffix.size());
  } else if (host.size() > kProdSuffix.size() &&
             host.substr(host.size() - kProdSuffix.size()) == kProdSuffix) {
    tier = OfficialN0Tier::kProd;
    prefix = host.substr(0, host.size() - kProdSuffix.size());
  } else {
    return OfficialN0Tier::kNone;
  }

  // Require single-label `<region>-<num>` prefix (no nested subdomain spoofing).
  const size_t dash = prefix.find('-');
  if (dash == std::string_view::npos || dash < 2 || dash > 16 ||
      dash + 1 >= prefix.size() || (prefix.size() - dash - 1) > 4) {
    return OfficialN0Tier::kNone;
  }
  for (size_t i = 0; i < dash; ++i) {
    const unsigned char c = static_cast<unsigned char>(prefix[i]);
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) {
      return OfficialN0Tier::kNone;
    }
  }
  for (size_t i = dash + 1; i < prefix.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(prefix[i]);
    if (!(c >= '0' && c <= '9')) {
      return OfficialN0Tier::kNone;
    }
  }
  return tier;
}

// Global single-threaded WASM runtime backing all browser endpoints.
struct WasmRuntime {
  iroh::io::WasmEventLoop loop;
  iroh::io::WasmHttpClient http;
  iroh::io::WasmWebSocketClient ws;

  uint32_t next_handle = 1;
  uint64_t next_conn_gen = 1;
  std::string last_error;
  std::string scratch_str;

  struct EndpointSlot {
    iroh::endpoint::Endpoint endpoint;
    std::shared_ptr<iroh::net::PkarrPublisher> pkarr_publisher;
    bool closing = false;
    bool accept_pump_running = false;
    size_t pending_handshakes = 0;
    std::deque<uint32_t> ready_conns;
    std::deque<uint32_t> accept_promise_ids;
    std::vector<uint32_t> online_promise_ids;
  };

  struct ConnSlot {
    uint32_t ep_id = 0;
    iroh::endpoint::Connection conn;
    bool in_ready_queue = false;
    uint64_t gen = 0;
  };

  struct BiStreamSlot {
    uint32_t ep_id = 0;
    uint32_t conn_id = 0;
    iroh::endpoint::SendStream send;
    iroh::endpoint::RecvStream recv;
    bool finish_called = false;
    std::vector<uint32_t> pending_promises;
  };

  std::unordered_map<uint32_t, std::shared_ptr<EndpointSlot>> endpoints;
  std::unordered_map<uint32_t, ConnSlot> connections;
  std::unordered_map<uint32_t, std::shared_ptr<BiStreamSlot>> bistreams;

  bool handle_in_use(uint32_t id) const {
    return id == 0 || endpoints.count(id) != 0 || connections.count(id) != 0 ||
           bistreams.count(id) != 0;
  }

  uint32_t alloc_handle() {
    for (uint32_t attempt = 0; attempt < 65536; ++attempt) {
      uint32_t id = next_handle++;
      if (!handle_in_use(id)) return id;
    }
    return 0;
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

// Promise resolution bridge into iroh_browser.mjs (per-module registry with
// globalThis.__irohWasmPromises fallback for raw C-ABI callers).
// kind: 0 = void, 1 = u32 handle, 2 = bytes (Uint8Array copy), 3 = utf8 string
EM_JS(void, iroh_wasm_settle_promise,
      (uint32_t promise_id, int ok, int kind, uint32_t val_u32,
       const char* str_ptr, const uint8_t* bytes_ptr, uint32_t bytes_len),
      {
        const pid = promise_id >>> 0;
        const localMap = typeof Module !== 'undefined' &&
                         Module["__irohWasmPromises"] &&
                         Module["__irohWasmPromises"].map;
        const map = (localMap && localMap.has(pid))
                        ? localMap
                        : globalThis.__irohWasmPromises;
        if (!map) return;
        const p = map.get(pid);
        if (!p) return;
        map.delete(pid);
        const sptr = str_ptr >>> 0;
        if (!ok) {
          const msg = sptr ? UTF8ToString(sptr) : "iroh-wasm error";
          p.reject(new Error(msg));
          return;
        }
        if (kind === 0) {
          p.resolve(undefined);
        } else if (kind === 1) {
          p.resolve(val_u32 >>> 0);
        } else if (kind === 2) {
          const bptr = bytes_ptr >>> 0;
          const blen = bytes_len >>> 0;
          const copy = blen > 0
                           ? HEAPU8.slice(bptr, bptr + blen)
                           : new Uint8Array(0);
          p.resolve(copy);
        } else if (kind === 3) {
          p.resolve(sptr ? UTF8ToString(sptr) : "");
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

void RejectPromise(uint32_t promise_id, const std::string& msg) {
  iroh_wasm_settle_promise(promise_id, 0, 3, 0, msg.c_str(), nullptr, 0);
}

void ResolveBytes(uint32_t promise_id, std::span<const uint8_t> bytes) {
  if (bytes.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
    RejectPromise(promise_id, "Payload exceeds maximum WASM byte buffer size");
    return;
  }
  iroh_wasm_settle_promise(promise_id, 1, 2, 0, nullptr,
                           bytes.empty() ? nullptr : bytes.data(),
                           static_cast<uint32_t>(bytes.size()));
}

void DestroyBiStreamSlot(const std::shared_ptr<WasmRuntime::BiStreamSlot>& slot,
                         const std::string& reason) {
  if (!slot) return;
  auto pids = std::move(slot->pending_promises);
  slot->pending_promises.clear();
  (void)slot->recv.stop(0);
  if (!slot->finish_called) {
    (void)slot->send.reset(0);
  }
  for (uint32_t pid : pids) {
    RejectPromise(pid, reason);
  }
}

void PruneClosedReadyConns(WasmRuntime& rt, WasmRuntime::EndpointSlot& slot) {
  for (auto it = slot.ready_conns.begin(); it != slot.ready_conns.end();) {
    const uint32_t cid = *it;
    auto cit = rt.connections.find(cid);
    if (cit == rt.connections.end()) {
      it = slot.ready_conns.erase(it);
    } else if (cit->second.conn.is_closed()) {
      const bool owned_by_queue = cit->second.in_ready_queue;
      it = slot.ready_conns.erase(it);
      if (owned_by_queue) {
        cit->second.in_ready_queue = false;
        rt.connections.erase(cit);
      }
    } else {
      ++it;
    }
  }
}

void SweepEndpointHandles(WasmRuntime& rt, uint32_t ep_id,
                          const std::shared_ptr<WasmRuntime::EndpointSlot>& slot) {
  if (slot) {
    auto online_pids = std::move(slot->online_promise_ids);
    slot->online_promise_ids.clear();
    for (uint32_t pid : online_pids) {
      RejectPromise(pid, "Endpoint closed before coming online");
    }

    auto accept_pids = std::move(slot->accept_promise_ids);
    slot->accept_promise_ids.clear();
    for (uint32_t pid : accept_pids) {
      RejectPromise(pid, "Endpoint closed while accepting");
    }
    slot->ready_conns.clear();
    slot->accept_pump_running = false;
  }

  std::vector<std::shared_ptr<WasmRuntime::BiStreamSlot>> doomed_streams;
  for (auto it = rt.bistreams.begin(); it != rt.bistreams.end();) {
    if (it->second && it->second->ep_id == ep_id) {
      doomed_streams.push_back(std::move(it->second));
      it = rt.bistreams.erase(it);
    } else {
      ++it;
    }
  }
  for (const auto& ds : doomed_streams) {
    DestroyBiStreamSlot(ds, "Endpoint closed");
  }
  for (auto it = rt.connections.begin(); it != rt.connections.end();) {
    if (it->second.ep_id == ep_id) {
      it->second.in_ready_queue = false;
      if (!it->second.conn.is_closed()) {
        it->second.conn.close(0, "endpoint_closed");
      }
      it = rt.connections.erase(it);
    } else {
      ++it;
    }
  }
}

void PumpEndpointAccept(uint32_t ep_id,
                        std::weak_ptr<WasmRuntime::EndpointSlot> weak_slot) {
  auto slot = weak_slot.lock();
  if (!slot || slot->closing || slot->endpoint.is_closed()) {
    if (slot) slot->accept_pump_running = false;
    return;
  }
  slot->accept_pump_running = true;
  slot->endpoint.accept(
      [ep_id, weak_slot](std::optional<iroh::endpoint::Incoming> incoming) {
        auto s = weak_slot.lock();
        if (!s) return;
        if (!incoming.has_value() || s->closing) {
          s->accept_pump_running = false;
          auto pids = std::move(s->accept_promise_ids);
          s->accept_promise_ids.clear();
          for (uint32_t pid : pids) {
            RejectPromise(pid, "Endpoint closed while accepting");
          }
          return;
        }

        // Re-arm immediately so a stalled peer handshake never HOL-blocks
        // subsequent legitimate incoming connections.
        PumpEndpointAccept(ep_id, weak_slot);

        PruneClosedReadyConns(Runtime(), *s);
        if (s->pending_handshakes >= kMaxPendingAcceptHandshakes ||
            s->ready_conns.size() >= kMaxReadyAcceptConns) {
          incoming->refuse(0, "accept backlog full");
          return;
        }

        ++s->pending_handshakes;
        incoming->accept(
            [ep_id, weak_slot](iroh::Result<iroh::endpoint::Connection,
                                            iroh::endpoint::ConnectError>
                                   res) {
              auto locked = weak_slot.lock();
              if (locked && locked->pending_handshakes > 0) {
                --locked->pending_handshakes;
              }
              if (res.is_err()) {
                return;
              }
              if (res.value().is_closed()) {
                return;
              }
              auto& runtime = Runtime();
              auto ep_it = runtime.endpoints.find(ep_id);
              if (!locked || locked->closing ||
                  ep_it == runtime.endpoints.end() ||
                  ep_it->second.get() != locked.get()) {
                res.value().close(0, "endpoint_closed");
                return;
              }
              const uint32_t cid = runtime.alloc_handle();
              if (cid == 0) {
                res.value().close(0, "handle table exhausted");
                return;
              }
              const uint64_t cgen = runtime.next_conn_gen++;
              auto [cit, inserted] = runtime.connections.emplace(
                  cid, WasmRuntime::ConnSlot{ep_id, std::move(res.value()),
                                             false, cgen});
              if (!inserted) {
                return;
              }
              if (!locked->accept_promise_ids.empty()) {
                const uint32_t pid = locked->accept_promise_ids.front();
                locked->accept_promise_ids.pop_front();
                ResolveHandle(pid, cid);
              } else {
                PruneClosedReadyConns(runtime, *locked);
                if (locked->ready_conns.size() < kMaxReadyAcceptConns) {
                  cit->second.in_ready_queue = true;
                  locked->ready_conns.push_back(cid);
                  cit->second.conn.on_closed(
                      [weak_slot, cid, cgen](const iroh::quic::CloseReason&) {
                        auto& rt_cb = Runtime();
                        auto c = rt_cb.connections.find(cid);
                        if (c == rt_cb.connections.end() ||
                            c->second.gen != cgen ||
                            !c->second.in_ready_queue) {
                          return;
                        }
                        c->second.in_ready_queue = false;
                        if (auto s_cb = weak_slot.lock()) {
                          s_cb->ready_conns.erase(
                              std::remove(s_cb->ready_conns.begin(),
                                          s_cb->ready_conns.end(), cid),
                              s_cb->ready_conns.end());
                        }
                        auto keepalive = std::move(c->second.conn);
                        rt_cb.connections.erase(c);
                      });
                } else {
                  cit->second.conn.close(0, "accept backlog full");
                  runtime.connections.erase(cit);
                }
              }
            });
      });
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

  std::string relay_mode_str = "staging";
  if (cfg.contains("relayMode")) {
    if (!cfg["relayMode"].is_string()) {
      rt.last_error = "Invalid relayMode: expected string";
      return 0;
    }
    relay_mode_str = cfg["relayMode"].get<std::string>();
  }

  bool enable_pkarr = true;
  bool enable_pkarr_explicit = false;
  if (cfg.contains("enablePkarr")) {
    if (!cfg["enablePkarr"].is_boolean()) {
      rt.last_error = "Invalid enablePkarr: expected boolean";
      return 0;
    }
    enable_pkarr = cfg["enablePkarr"].get<bool>();
    enable_pkarr_explicit = true;
  }

  std::string pkarr_mode = "auto";
  if (cfg.contains("pkarrMode")) {
    if (!cfg["pkarrMode"].is_string()) {
      rt.last_error = "Invalid pkarrMode: expected string";
      return 0;
    }
    pkarr_mode = cfg["pkarrMode"].get<std::string>();
  }
  if (pkarr_mode != "auto" && pkarr_mode != "staging" &&
      pkarr_mode != "prod" && pkarr_mode != "none") {
    rt.last_error = "Unknown pkarrMode: " + pkarr_mode;
    return 0;
  }

  // Build manually from Preset::Empty so staging/prod Pkarr URLs match relayMode
  // cleanly inside browsers (where env vars like IROH_FORCE_STAGING_RELAYS do not exist).
  auto builder = iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty);
  auto secret_key = iroh::base::SecretKey::generate();
  if (cfg.contains("secretKeyHex")) {
    if (!cfg["secretKeyHex"].is_string()) {
      rt.last_error = "Invalid secretKeyHex: expected string";
      return 0;
    }
    auto* sk_str = cfg["secretKeyHex"].get_ptr<std::string*>();
    struct SecretStringCleanseGuard {
      std::string* s;
      ~SecretStringCleanseGuard() {
        if (s != nullptr && !s->empty()) {
          OPENSSL_cleanse(s->data(), s->size());
          s->clear();
        }
      }
    } sk_guard{sk_str};
    auto sk_res = iroh::base::SecretKey::from_str(*sk_str);
    if (sk_res.is_err()) {
      rt.last_error = "Invalid secretKeyHex: " + sk_res.error().message;
      return 0;
    }
    secret_key = std::move(sk_res.value());
  }
  builder.secret_key(secret_key);
  builder.use_query_token(true);

  if (cfg.contains("alpns")) {
    if (!cfg["alpns"].is_array()) {
      rt.last_error = "Invalid alpns: expected array of strings";
      return 0;
    }
    std::vector<std::vector<uint8_t>> alpns;
    for (const auto& item : cfg["alpns"]) {
      if (!item.is_string()) {
        rt.last_error = "Invalid alpn entry: expected string";
        return 0;
      }
      const auto s = item.get<std::string>();
      if (s.empty() || s.size() > 255 || s.find('\0') != std::string::npos) {
        rt.last_error = "Invalid alpn entry: must be 1..255 bytes without NUL";
        return 0;
      }
      alpns.emplace_back(s.begin(), s.end());
    }
    builder.alpns(std::move(alpns));
  }

  OfficialN0Tier custom_n0_tier = OfficialN0Tier::kNone;
  if (relay_mode_str == "staging") {
    builder.relay_mode(iroh::endpoint::RelayMode::staging());
  } else if (relay_mode_str == "default" || relay_mode_str == "prod") {
    builder.relay_mode(iroh::endpoint::RelayMode::default_mode());
  } else if (relay_mode_str == "disabled") {
    builder.relay_mode(iroh::endpoint::RelayMode::disabled());
  } else if (relay_mode_str == "custom") {
    if (!cfg.contains("customRelayUrls") || !cfg["customRelayUrls"].is_array() ||
        cfg["customRelayUrls"].empty()) {
      rt.last_error = "custom relayMode requires non-empty customRelayUrls array";
      return 0;
    }
    std::vector<iroh::base::RelayUrl> urls;
    bool all_prod_n0 = true;
    bool all_staging_n0 = true;
    for (const auto& u : cfg["customRelayUrls"]) {
      if (!u.is_string()) {
        rt.last_error = "Invalid customRelayUrl: expected string";
        return 0;
      }
      auto parsed = iroh::base::RelayUrl::parse(u.get<std::string>());
      if (parsed.is_err()) {
        rt.last_error = "Invalid customRelayUrl: " + parsed.error().message;
        return 0;
      }
      const OfficialN0Tier t = ClassifyOfficialN0Relay(parsed.value());
      if (t != OfficialN0Tier::kProd) all_prod_n0 = false;
      if (t != OfficialN0Tier::kStaging) all_staging_n0 = false;
      urls.push_back(std::move(parsed.value()));
    }
    if (all_prod_n0) {
      custom_n0_tier = OfficialN0Tier::kProd;
    } else if (all_staging_n0) {
      custom_n0_tier = OfficialN0Tier::kStaging;
    }
    builder.relay_mode(iroh::endpoint::RelayMode::custom_urls(std::move(urls)));
  } else {
    rt.last_error = "Unknown relayMode: " + relay_mode_str;
    return 0;
  }

  // Never auto-publish private/non-n0 custom relay URLs to public dns.iroh.link/pkarr.
  // For custom non-n0 relays, require explicit enablePkarr: true AND explicit pkarrMode
  // ("prod" or "staging"); official n0 custom relays still match their tier under "auto".
  bool should_enable_pkarr = enable_pkarr && pkarr_mode != "none";
  if (relay_mode_str == "custom" && custom_n0_tier == OfficialN0Tier::kNone) {
    should_enable_pkarr = enable_pkarr_explicit && enable_pkarr &&
                          (pkarr_mode == "prod" || pkarr_mode == "staging");
  }

  std::shared_ptr<iroh::net::PkarrPublisher> pkarr_pub;
  if (should_enable_pkarr) {
    const bool use_staging_pkarr =
        (pkarr_mode == "staging") ||
        (pkarr_mode == "auto" &&
         (relay_mode_str == "staging" ||
          custom_n0_tier == OfficialN0Tier::kStaging));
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
  if (handle == 0) {
    ep_res.value().close();
    if (pkarr_pub) pkarr_pub->stop();
    rt.last_error = "WASM handle table exhausted";
    return 0;
  }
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
  if (it == rt.endpoints.end() || it->second->closing) {
    RejectPromise(promise_id, "Invalid or closing endpoint handle");
    return;
  }
  auto slot = it->second;
  slot->online_promise_ids.push_back(promise_id);
  std::weak_ptr<WasmRuntime::EndpointSlot> weak_slot = slot;
  slot->endpoint.online([weak_slot, promise_id]() {
    auto s = weak_slot.lock();
    if (!s) return;
    auto pid_it = std::find(s->online_promise_ids.begin(),
                            s->online_promise_ids.end(), promise_id);
    if (pid_it == s->online_promise_ids.end()) return;
    s->online_promise_ids.erase(pid_it);
    ResolveVoid(promise_id);
  });
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_endpoint_connect(uint32_t ep_id,
                                                     const char* peer_id_or_addr,
                                                     const char* alpn,
                                                     uint32_t promise_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end() || it->second->closing) {
    RejectPromise(promise_id, "Invalid or closing endpoint handle");
    return;
  }
  if (peer_id_or_addr == nullptr || alpn == nullptr) {
    RejectPromise(promise_id, "Null peer or alpn");
    return;
  }

  std::string_view peer_sv(peer_id_or_addr);
  std::string_view alpn_sv(alpn);
  if (alpn_sv.empty() || alpn_sv.size() > 255) {
    RejectPromise(promise_id, "Invalid alpn: must be 1..255 bytes");
    return;
  }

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
      [ep_id, promise_id](
          iroh::Result<iroh::endpoint::Connection, iroh::endpoint::ConnectError>
              res) {
        if (res.is_err()) {
          RejectPromise(promise_id, "connect failed: " + res.error().message);
          return;
        }
        auto& runtime = Runtime();
        auto ep_it = runtime.endpoints.find(ep_id);
        if (ep_it == runtime.endpoints.end() || ep_it->second->closing) {
          res.value().close(0, "endpoint_closed");
          RejectPromise(promise_id, "Endpoint closed while connecting");
          return;
        }
        const uint32_t cid = runtime.alloc_handle();
        if (cid == 0) {
          res.value().close(0, "handle table exhausted");
          RejectPromise(promise_id, "WASM handle table exhausted");
          return;
        }
        const uint64_t cgen = runtime.next_conn_gen++;
        runtime.connections.emplace(
            cid, WasmRuntime::ConnSlot{ep_id, std::move(res.value()), false,
                                       cgen});
        ResolveHandle(promise_id, cid);
      });
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_endpoint_accept(uint32_t ep_id,
                                                    uint32_t promise_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end() || it->second->closing) {
    RejectPromise(promise_id, "Invalid or closing endpoint handle");
    return;
  }
  auto slot = it->second;
  PruneClosedReadyConns(rt, *slot);
  while (!slot->ready_conns.empty()) {
    const uint32_t cid = slot->ready_conns.front();
    slot->ready_conns.pop_front();
    auto cit = rt.connections.find(cid);
    if (cit != rt.connections.end()) {
      if (cit->second.conn.is_closed()) {
        if (cit->second.in_ready_queue) {
          cit->second.in_ready_queue = false;
          rt.connections.erase(cit);
        }
        continue;
      }
      cit->second.in_ready_queue = false;
      ResolveHandle(promise_id, cid);
      return;
    }
  }
  slot->accept_promise_ids.push_back(promise_id);
  if (!slot->accept_pump_running) {
    PumpEndpointAccept(ep_id, slot);
  }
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
  slot->closing = true;
  if (slot->pkarr_publisher) {
    slot->pkarr_publisher->stop();
  }
  SweepEndpointHandles(rt, ep_id, slot);
  slot->endpoint.close([ep_id, slot, promise_id]() {
    auto& runtime = Runtime();
    SweepEndpointHandles(runtime, ep_id, slot);
    runtime.endpoints.erase(ep_id);
    ResolveVoid(promise_id);
  });
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_endpoint_destroy(uint32_t ep_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end()) return;
  auto slot = it->second;
  slot->closing = true;
  if (slot->pkarr_publisher) {
    slot->pkarr_publisher->stop();
  }
  SweepEndpointHandles(rt, ep_id, slot);
  slot->endpoint.close();
  rt.endpoints.erase(ep_id);
}

EMSCRIPTEN_KEEPALIVE const char* iroh_wasm_conn_remote_id(uint32_t conn_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return "";
  auto rid = it->second.conn.try_remote_id();
  return rid.has_value() ? ReturnScratch(rid->to_string()) : "";
}

EMSCRIPTEN_KEEPALIVE const char* iroh_wasm_conn_alpn(uint32_t conn_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return "";
  const auto bytes = it->second.conn.alpn();
  return ReturnScratch(std::string(bytes.begin(), bytes.end()));
}

EMSCRIPTEN_KEEPALIVE const char* iroh_wasm_conn_tls_version(uint32_t conn_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return "";
  return ReturnScratch(it->second.conn.tls_version());
}

EMSCRIPTEN_KEEPALIVE const char* iroh_wasm_conn_negotiated_group(
    uint32_t conn_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return "";
  return ReturnScratch(it->second.conn.negotiated_group());
}

EMSCRIPTEN_KEEPALIVE const char* iroh_wasm_conn_cipher_name(uint32_t conn_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return "";
  return ReturnScratch(it->second.conn.cipher_name());
}

EMSCRIPTEN_KEEPALIVE int iroh_wasm_conn_is_0rtt_accepted(uint32_t conn_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return 0;
  return it->second.conn.is_0rtt_accepted() ? 1 : 0;
}

EMSCRIPTEN_KEEPALIVE uint32_t iroh_wasm_conn_open_bi(uint32_t conn_id) {
  auto& rt = Runtime();
  rt.last_error.clear();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) {
    rt.last_error = "Invalid connection handle";
    return 0;
  }
  auto bi_res = it->second.conn.open_bi();
  if (bi_res.is_err()) {
    rt.last_error = "open_bi failed: " + bi_res.error().message;
    return 0;
  }
  const uint32_t sid = rt.alloc_handle();
  if (sid == 0) {
    (void)bi_res.value().first.reset(0);
    (void)bi_res.value().second.stop(0);
    rt.last_error = "WASM handle table exhausted";
    return 0;
  }
  auto slot = std::make_shared<WasmRuntime::BiStreamSlot>();
  slot->ep_id = it->second.ep_id;
  slot->conn_id = conn_id;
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
  const uint32_t ep_id = it->second.ep_id;
  it->second.conn.accept_bi(
      [ep_id, conn_id, promise_id](
          iroh::Result<
              std::pair<iroh::endpoint::SendStream, iroh::endpoint::RecvStream>,
              iroh::quic::StreamError>
              res) {
        if (res.is_err()) {
          RejectPromise(promise_id, "accept_bi failed: " + res.error().message);
          return;
        }
        auto& runtime = Runtime();
        if (runtime.connections.find(conn_id) == runtime.connections.end()) {
          (void)res.value().first.reset(0);
          (void)res.value().second.stop(0);
          RejectPromise(promise_id, "Connection destroyed while accepting bi-stream");
          return;
        }
        const uint32_t sid = runtime.alloc_handle();
        if (sid == 0) {
          (void)res.value().first.reset(0);
          (void)res.value().second.stop(0);
          RejectPromise(promise_id, "WASM handle table exhausted");
          return;
        }
        auto slot = std::make_shared<WasmRuntime::BiStreamSlot>();
        slot->ep_id = ep_id;
        slot->conn_id = conn_id;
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
  if (len < 0 || len > kMaxWasmDatagramBytes || (len > 0 && ptr == nullptr)) {
    rt.last_error = "Invalid datagram buffer or length";
    return 0;
  }
  std::span<const uint8_t> data =
      (len > 0) ? std::span<const uint8_t>(ptr, static_cast<size_t>(len))
                : std::span<const uint8_t>{};
  auto res = it->second.conn.send_datagram(data);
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
  it->second.conn.read_datagram(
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
  it->second.conn.close(app_code, reason != nullptr ? std::string_view(reason)
                                                    : std::string_view{});
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_conn_destroy(uint32_t conn_id) {
  auto& rt = Runtime();
  std::vector<std::shared_ptr<WasmRuntime::BiStreamSlot>> doomed_streams;
  for (auto it = rt.bistreams.begin(); it != rt.bistreams.end();) {
    if (it->second && it->second->conn_id == conn_id) {
      doomed_streams.push_back(std::move(it->second));
      it = rt.bistreams.erase(it);
    } else {
      ++it;
    }
  }
  for (const auto& ds : doomed_streams) {
    DestroyBiStreamSlot(ds, "Connection destroyed");
  }
  auto it = rt.connections.find(conn_id);
  if (it != rt.connections.end()) {
    it->second.in_ready_queue = false;
    if (!it->second.conn.is_closed()) {
      it->second.conn.close(0, "destroyed");
    }
    rt.connections.erase(it);
  }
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
  if (len < 0 || len > kMaxWasmWriteBytes || (len > 0 && ptr == nullptr)) {
    RejectPromise(promise_id, "Invalid write buffer or length");
    return;
  }
  std::vector<uint8_t> data;
  if (len > 0) {
    data.assign(ptr, ptr + len);
  }
  auto slot = it->second;
  slot->pending_promises.push_back(promise_id);
  std::weak_ptr<WasmRuntime::BiStreamSlot> weak_slot = slot;
  slot->send.write_all(
      std::move(data),
      [weak_slot, promise_id](iroh::Result<void, iroh::quic::StreamError> res) {
        auto s = weak_slot.lock();
        if (!s) return;
        auto pid_it = std::find(s->pending_promises.begin(),
                                s->pending_promises.end(), promise_id);
        if (pid_it == s->pending_promises.end()) return;
        s->pending_promises.erase(pid_it);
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
  it->second->finish_called = true;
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
  if (max_bytes > kMaxWasmReadToEndBytes) {
    RejectPromise(promise_id, "read_to_end max_bytes exceeds 64 MiB limit");
    return;
  }
  auto slot = it->second;
  slot->pending_promises.push_back(promise_id);
  std::weak_ptr<WasmRuntime::BiStreamSlot> weak_slot = slot;
  slot->recv.read_to_end(
      max_bytes,
      [weak_slot, promise_id](
          iroh::Result<std::vector<uint8_t>, iroh::quic::StreamError> res) {
        auto s = weak_slot.lock();
        if (!s) return;
        auto pid_it = std::find(s->pending_promises.begin(),
                                s->pending_promises.end(), promise_id);
        if (pid_it == s->pending_promises.end()) return;
        s->pending_promises.erase(pid_it);
        if (res.is_err()) {
          RejectPromise(promise_id,
                        "read_to_end failed: " + res.error().message);
          return;
        }
        ResolveBytes(promise_id, res.value());
      });
}

EMSCRIPTEN_KEEPALIVE void iroh_wasm_bistream_destroy(uint32_t stream_id) {
  auto& rt = Runtime();
  auto it = rt.bistreams.find(stream_id);
  if (it == rt.bistreams.end()) return;
  auto slot = std::move(it->second);
  rt.bistreams.erase(it);
  DestroyBiStreamSlot(slot, "Stream destroyed");
}

}  // extern "C"

int main() { return 0; }
