// BoardPack thin single-threaded C++20/WASM bridge over @iroh_cpp//:iroh.
// Keeps third_party/iroh_cpp 100% pristine while exposing persistent framed
// bi-streams (read_exact / write_all), non-blocking split incoming handshakes,
// RTT telemetry, and hardened relay/QUIC transport bounds to boardpack_online.js.

#include <emscripten.h>

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "iroh/iroh.hpp"
#include "iroh/io/wasm.hpp"
#include "iroh/net/discovery/pkarr_lookup.hpp"

extern "C" void OPENSSL_cleanse(void* ptr, size_t len);

namespace {

constexpr uint32_t kMaxFrameReadBytes = 65536U;
constexpr int kMaxStreamWriteBytes = 1024 * 1024;
constexpr size_t kMaxPendingStreamWriteOps = 128;
constexpr size_t kMaxPendingStreamWriteBytes = 2U * 1024U * 1024U;
constexpr size_t kMaxClosedEndpointsHistory = 256;

void RejectPromise(uint32_t promise_id, const std::string& msg);

struct BpWasmRuntime {
  iroh::io::WasmEventLoop loop;
  iroh::io::WasmHttpClient http;
  iroh::io::WasmWebSocketClient ws;

  uint32_t next_handle = 1;
  std::string last_error;
  std::string scratch_str;
  bool scratch_is_secret = false;

  struct EndpointSlot {
    iroh::endpoint::Endpoint endpoint;
    std::shared_ptr<iroh::net::PkarrPublisher> pkarr_publisher;
    bool closing = false;
    std::vector<uint32_t> online_promise_ids;
  };

  struct IncomingSlot {
    uint32_t ep_id = 0;
    iroh::endpoint::Incoming incoming;
  };

  struct ConnSlot {
    uint32_t ep_id = 0;
    iroh::endpoint::Connection conn;
  };

  struct BiStreamSlot {
    uint32_t ep_id = 0;
    uint32_t conn_id = 0;
    iroh::endpoint::SendStream send;
    iroh::endpoint::RecvStream recv;
    bool finish_called = false;
    std::vector<uint32_t> pending_promises;
    size_t pending_write_ops = 0;
    size_t pending_write_bytes = 0;
  };

  std::unordered_map<uint32_t, std::shared_ptr<EndpointSlot>> endpoints;
  std::unordered_set<uint32_t> closed_endpoints;
  std::deque<uint32_t> closed_endpoints_order;
  std::unordered_map<uint32_t, IncomingSlot> incomings;
  std::unordered_map<uint32_t, ConnSlot> connections;
  std::unordered_map<uint32_t, std::shared_ptr<BiStreamSlot>> bistreams;

  ~BpWasmRuntime() { cleanse_scratch(); }

  void cleanse_scratch() noexcept {
    if (!scratch_str.empty()) {
      OPENSSL_cleanse(scratch_str.data(), scratch_str.size());
      scratch_str.clear();
    }
    scratch_is_secret = false;
  }

  void record_closed_endpoint(uint32_t ep_id) {
    if (closed_endpoints.insert(ep_id).second) {
      closed_endpoints_order.push_back(ep_id);
      while (closed_endpoints_order.size() > kMaxClosedEndpointsHistory) {
        closed_endpoints.erase(closed_endpoints_order.front());
        closed_endpoints_order.pop_front();
      }
    }
  }

  bool handle_in_use(uint32_t id) const {
    return id == 0 || endpoints.count(id) != 0 || incomings.count(id) != 0 ||
           connections.count(id) != 0 || bistreams.count(id) != 0 ||
           closed_endpoints.count(id) != 0;
  }

  uint32_t alloc_handle() {
    for (uint32_t attempt = 0; attempt < 65536; ++attempt) {
      uint32_t id = next_handle++;
      if (!handle_in_use(id)) return id;
    }
    return 0;
  }

  void sweep_endpoint_handles(uint32_t ep_id) {
    for (auto it = incomings.begin(); it != incomings.end();) {
      if (it->second.ep_id == ep_id) {
        it = incomings.erase(it);
      } else {
        ++it;
      }
    }
    std::vector<std::shared_ptr<BiStreamSlot>> doomed_streams;
    for (auto it = bistreams.begin(); it != bistreams.end();) {
      if (it->second && it->second->ep_id == ep_id) {
        doomed_streams.push_back(std::move(it->second));
        it = bistreams.erase(it);
      } else {
        ++it;
      }
    }
    for (const auto& ds : doomed_streams) {
      if (!ds) continue;
      auto pids = std::move(ds->pending_promises);
      ds->pending_promises.clear();
      (void)ds->recv.stop(0);
      if (!ds->finish_called) {
        (void)ds->send.reset(0);
      }
      for (uint32_t pid : pids) {
        RejectPromise(pid, "Endpoint closed");
      }
    }
    for (auto it = connections.begin(); it != connections.end();) {
      if (it->second.ep_id == ep_id) {
        if (!it->second.conn.is_closed()) {
          it->second.conn.close(0, "endpoint_closed");
        }
        it = connections.erase(it);
      } else {
        ++it;
      }
    }
  }
};

BpWasmRuntime& Runtime() {
  static BpWasmRuntime rt;
  return rt;
}

const char* ReturnScratch(std::string value) {
  auto& rt = Runtime();
  if (rt.scratch_is_secret) {
    rt.cleanse_scratch();
  }
  rt.scratch_str = std::move(value);
  return rt.scratch_str.c_str();
}

// Promise resolution bridge into boardpack_online.js (per-module registry with
// globalThis.__bpIrohPromises fallback).
// kind: 0 = void, 1 = u32 handle, 2 = bytes (Uint8Array copy), 3 = utf8 string
EM_JS(void, bp_iroh_settle_promise,
      (uint32_t promise_id, int ok, int kind, uint32_t val_u32,
       const char* str_ptr, const uint8_t* bytes_ptr, uint32_t bytes_len),
      {
        const pid = promise_id >>> 0;
        const localMap = typeof Module !== 'undefined' &&
                         Module["__bpIrohPromises"] &&
                         Module["__bpIrohPromises"].map;
        const map = (localMap && localMap.has(pid))
                        ? localMap
                        : globalThis.__bpIrohPromises;
        if (!map) return;
        const p = map.get(pid);
        if (!p) return;
        map.delete(pid);
        const sptr = str_ptr >>> 0;
        if (!ok) {
          const msg = sptr ? UTF8ToString(sptr) : "bp-iroh-wasm error";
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
  bp_iroh_settle_promise(promise_id, 1, 0, 0, nullptr, nullptr, 0);
}

void ResolveHandle(uint32_t promise_id, uint32_t handle) {
  bp_iroh_settle_promise(promise_id, 1, 1, handle, nullptr, nullptr, 0);
}

void RejectPromise(uint32_t promise_id, const std::string& msg) {
  bp_iroh_settle_promise(promise_id, 0, 3, 0, msg.c_str(), nullptr, 0);
}

void ResolveBytes(uint32_t promise_id, std::span<const uint8_t> bytes) {
  if (bytes.size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
    RejectPromise(promise_id, "Payload exceeds maximum WASM byte buffer size");
    return;
  }
  bp_iroh_settle_promise(promise_id, 1, 2, 0, nullptr,
                         bytes.empty() ? nullptr : bytes.data(),
                         static_cast<uint32_t>(bytes.size()));
}

void ResolveString(uint32_t promise_id, const std::string& s) {
  bp_iroh_settle_promise(promise_id, 1, 3, 0, s.c_str(), nullptr, 0);
}

void DestroyBiStreamSlot(const std::shared_ptr<BpWasmRuntime::BiStreamSlot>& slot,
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

class OfficialN0PkarrFilterLookup final : public iroh::net::AddressLookup {
 public:
  OfficialN0PkarrFilterLookup(std::shared_ptr<iroh::net::AddressLookup> inner,
                              OfficialN0Tier required_tier)
      : inner_(std::move(inner)), required_tier_(required_tier) {}

  std::string_view provenance() const override {
    return inner_ ? inner_->provenance() : std::string_view("pkarr");
  }

  void publish(const iroh::dns::EndpointData&) override {}

  bool resolve(const iroh::base::EndpointId& endpoint_id,
               iroh::net::ResolveCallbacks callbacks,
               iroh::net::ResolveHandle* out_handle = nullptr) override {
    if (!inner_) return false;
    const OfficialN0Tier required = required_tier_;
    auto orig_on_item = std::move(callbacks.on_item);
    auto orig_on_error = callbacks.on_error;
    const std::string prov(provenance());
    callbacks.on_item = [required, orig_on_item = std::move(orig_on_item),
                         orig_on_error, prov](iroh::net::AddressLookupItem item) {
      std::vector<iroh::base::TransportAddr> filtered;
      if (required != OfficialN0Tier::kNone) {
        for (const auto& addr : item.endpoint_info.data.addrs()) {
          if (addr.is_relay() &&
              ClassifyOfficialN0Relay(addr.as_relay()) == required) {
            filtered.push_back(addr);
          }
        }
      }
      if (!filtered.empty()) {
        iroh::dns::EndpointData new_data(std::move(filtered));
        new_data.set_user_data(item.endpoint_info.data.user_data());
        item.endpoint_info.data = std::move(new_data);
        if (orig_on_item) {
          orig_on_item(std::move(item));
        }
      } else if (orig_on_error) {
        orig_on_error(iroh::net::AddressLookupError{
            prov,
            "Pkarr record contained no official n0 relay matching required tier"});
      }
    };
    return inner_->resolve(endpoint_id, std::move(callbacks), out_handle);
  }

 private:
  std::shared_ptr<iroh::net::AddressLookup> inner_;
  OfficialN0Tier required_tier_ = OfficialN0Tier::kNone;
};

std::vector<std::string_view> SplitCustomUrlTokens(std::string_view raw) {
  std::vector<std::string_view> out;
  size_t i = 0;
  while (i < raw.size()) {
    while (i < raw.size() &&
           (raw[i] == ',' || std::isspace(static_cast<unsigned char>(raw[i])))) {
      ++i;
    }
    if (i >= raw.size()) break;
    size_t j = i;
    while (j < raw.size() && raw[j] != ',' &&
           !std::isspace(static_cast<unsigned char>(raw[j]))) {
      ++j;
    }
    out.push_back(raw.substr(i, j - i));
    i = j;
  }
  return out;
}

std::string FormatCloseReason(const iroh::quic::CloseReason& r) {
  if (!r.reason.empty()) {
    return r.reason;
  }
  switch (r.kind) {
    case iroh::quic::CloseKind::Application:
      return "application_close:" + std::to_string(r.error_code);
    case iroh::quic::CloseKind::Transport:
      return "transport_close:" + std::to_string(r.error_code);
    case iroh::quic::CloseKind::IdleTimeout:
      return "idle_timeout";
    case iroh::quic::CloseKind::HandshakeFailed:
      return "handshake_failed";
    case iroh::quic::CloseKind::LocallyClosed:
      return "locally_closed";
    case iroh::quic::CloseKind::Refused:
      return "refused";
    case iroh::quic::CloseKind::None:
    default:
      return "closed";
  }
}

}  // namespace

extern "C" {

EMSCRIPTEN_KEEPALIVE const char* bp_iroh_last_error() {
  return Runtime().last_error.c_str();
}

EMSCRIPTEN_KEEPALIVE uint32_t bp_iroh_bind(const char* relay_mode_cstr,
                                           const char* custom_relay_url_cstr,
                                           const char* alpn_cstr,
                                           const char* secret_key_hex_cstr,
                                           int pkarr_flags,
                                           int minimal_net_report,
                                           int enforce_v3) {
  auto& rt = Runtime();
  rt.last_error.clear();

  const std::string_view mode_sv =
      (relay_mode_cstr != nullptr && relay_mode_cstr[0] != '\0')
          ? std::string_view(relay_mode_cstr)
          : std::string_view("default");

  // Always start from Preset::Empty so custom non-n0 relays never inherit
  // Preset::N0's automatic Pkarr publisher/resolver.
  auto builder =
      iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty);
  builder.use_query_token(true);

  iroh::base::SecretKey secret_key = iroh::base::SecretKey::generate();
  if (secret_key_hex_cstr != nullptr && secret_key_hex_cstr[0] != '\0') {
    auto sk_res = iroh::base::SecretKey::from_str(secret_key_hex_cstr);
    if (sk_res.is_err()) {
      rt.last_error = "Invalid secret_key_hex: " + sk_res.error().message;
      return 0;
    }
    secret_key = sk_res.value();
  }
  builder.secret_key(secret_key);

  if (alpn_cstr != nullptr && alpn_cstr[0] != '\0') {
    std::string_view alpn_raw(alpn_cstr);
    std::vector<std::vector<uint8_t>> alpns;
    size_t pos = 0;
    while (pos <= alpn_raw.size()) {
      const size_t nl = alpn_raw.find('\n', pos);
      const std::string_view tok = (nl == std::string_view::npos)
                                       ? alpn_raw.substr(pos)
                                       : alpn_raw.substr(pos, nl - pos);
      if (!tok.empty()) {
        alpns.emplace_back(tok.begin(), tok.end());
      }
      if (nl == std::string_view::npos) break;
      pos = nl + 1;
    }
    if (!alpns.empty()) {
      builder.alpns(std::move(alpns));
    }
  }

  OfficialN0Tier pkarr_tier = OfficialN0Tier::kNone;
  if (mode_sv == "default" || mode_sv == "prod" || mode_sv == "n0") {
    builder.relay_mode(iroh::endpoint::RelayMode::default_mode());
    pkarr_tier = OfficialN0Tier::kProd;
  } else if (mode_sv == "staging") {
    builder.relay_mode(iroh::endpoint::RelayMode::staging());
    pkarr_tier = OfficialN0Tier::kStaging;
  } else if (mode_sv == "disabled") {
    builder.relay_mode(iroh::endpoint::RelayMode::disabled());
  } else if (mode_sv == "custom") {
    if (custom_relay_url_cstr == nullptr || custom_relay_url_cstr[0] == '\0') {
      rt.last_error = "custom relay_mode requires non-empty custom_relay_url";
      return 0;
    }
    const auto tokens = SplitCustomUrlTokens(custom_relay_url_cstr);
    if (tokens.empty()) {
      rt.last_error = "custom relay_mode requires non-empty custom_relay_url";
      return 0;
    }
    std::vector<iroh::base::RelayUrl> urls;
    urls.reserve(tokens.size());
    bool all_prod_n0 = true;
    bool all_staging_n0 = true;
    for (std::string_view tok : tokens) {
      auto parsed = iroh::base::RelayUrl::parse(tok);
      if (parsed.is_err()) {
        rt.last_error = "Invalid custom_relay_url: " + parsed.error().message;
        return 0;
      }
      const OfficialN0Tier t = ClassifyOfficialN0Relay(parsed.value());
      if (t != OfficialN0Tier::kProd) all_prod_n0 = false;
      if (t != OfficialN0Tier::kStaging) all_staging_n0 = false;
      urls.push_back(std::move(parsed.value()));
    }
    // Only allow Pkarr on custom_urls when pinning an official n0 region;
    // never leak non-n0 custom relay URLs to dns.iroh.link/pkarr.
    if (all_prod_n0) {
      pkarr_tier = OfficialN0Tier::kProd;
    } else if (all_staging_n0) {
      pkarr_tier = OfficialN0Tier::kStaging;
    }
    builder.relay_mode(iroh::endpoint::RelayMode::custom_urls(std::move(urls)));
  } else {
    rt.last_error = "Unknown relay_mode: " + std::string(mode_sv);
    return 0;
  }

  if (minimal_net_report != 0) {
    builder.net_report_config(
        iroh::net::net_report::NetReportConfig::minimal());
  }

  if (enforce_v3 != 0 || pkarr_tier != OfficialN0Tier::kNone) {
    builder.min_relay_protocol_version(iroh::relay::ProtocolVersion::V3);
  }

  // Hardened QUIC flow-control & stream bounds against stream/datagram DoS and 0-RTT replay.
  iroh::quic::QuicTransportConfig qcfg;
  qcfg.max_concurrent_bidi_streams = 2;
  qcfg.max_concurrent_uni_streams = 0;
  qcfg.max_datagram_frame_size = 0;
  qcfg.initial_max_stream_data = 128ULL * 1024ULL;
  qcfg.initial_max_data = 256ULL * 1024ULL;
  qcfg.enable_0rtt = false;
  builder.transport_config(qcfg);

  std::shared_ptr<iroh::net::PkarrPublisher> pkarr_pub;
  if (pkarr_flags != 0 && pkarr_tier != OfficialN0Tier::kNone) {
    const bool use_staging = (pkarr_tier == OfficialN0Tier::kStaging);
    if ((pkarr_flags & 1) != 0) {
      auto pub_opts = use_staging
                          ? iroh::net::PkarrPublisherOptions::n0_staging()
                          : iroh::net::PkarrPublisherOptions::n0_prod();
      pkarr_pub = std::make_shared<iroh::net::PkarrPublisher>(
          secret_key, &rt.http, &rt.loop, std::move(pub_opts));
      builder.address_lookup(pkarr_pub);
    }
    if ((pkarr_flags & 2) != 0) {
      auto res_opts = use_staging
                          ? iroh::net::PkarrResolverOptions::n0_staging()
                          : iroh::net::PkarrResolverOptions::n0_prod();
      auto pkarr_res = std::make_shared<iroh::net::PkarrResolver>(
          &rt.http, std::move(res_opts));
      builder.address_lookup(std::make_shared<OfficialN0PkarrFilterLookup>(
          std::move(pkarr_res), pkarr_tier));
    }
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
  auto slot = std::make_shared<BpWasmRuntime::EndpointSlot>();
  slot->endpoint = std::move(ep_res.value());
  slot->pkarr_publisher = std::move(pkarr_pub);
  rt.endpoints.emplace(handle, std::move(slot));
  return handle;
}

EMSCRIPTEN_KEEPALIVE const char* bp_iroh_id(uint32_t ep_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end()) return "";
  return ReturnScratch(it->second->endpoint.id().to_string());
}

EMSCRIPTEN_KEEPALIVE const char* bp_iroh_secret_key_hex(uint32_t ep_id) {
  auto& rt = Runtime();
  // Calling with ep_id == 0 immediately cleanses any secret key left in scratch_str.
  if (ep_id == 0) {
    rt.cleanse_scratch();
    return "";
  }
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end()) {
    rt.cleanse_scratch();
    return "";
  }
  rt.cleanse_scratch();
  auto raw = it->second->endpoint.secret_key().to_bytes();
  rt.scratch_str = iroh::base::hex_encode_lower(raw);
  OPENSSL_cleanse(raw.data(), raw.size());
  rt.scratch_is_secret = true;
  return rt.scratch_str.c_str();
}

EMSCRIPTEN_KEEPALIVE const char* bp_iroh_home_relay(uint32_t ep_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end()) return "";
  auto st = it->second->endpoint.home_relay_status();
  if (!st.has_value()) return "";
  return ReturnScratch(st->url.to_string());
}

EMSCRIPTEN_KEEPALIVE void bp_iroh_online(uint32_t ep_id, uint32_t promise_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end() || it->second->closing) {
    RejectPromise(promise_id, "Invalid or closing endpoint handle");
    return;
  }
  auto slot = it->second;
  slot->online_promise_ids.push_back(promise_id);
  std::weak_ptr<BpWasmRuntime::EndpointSlot> weak_slot = slot;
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

EMSCRIPTEN_KEEPALIVE void bp_iroh_accept_incoming(uint32_t ep_id,
                                                  uint32_t promise_id) {
  auto& rt = Runtime();
  if (ep_id == 0) {
    RejectPromise(promise_id, "Invalid endpoint handle");
    return;
  }
  if (rt.closed_endpoints.find(ep_id) != rt.closed_endpoints.end()) {
    ResolveHandle(promise_id, 0);
    return;
  }
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end()) {
    RejectPromise(promise_id, "Invalid endpoint handle");
    return;
  }
  if (it->second->closing || it->second->endpoint.is_closed()) {
    ResolveHandle(promise_id, 0);
    return;
  }

  it->second->endpoint.accept(
      [ep_id, promise_id](std::optional<iroh::endpoint::Incoming> incoming) {
        if (!incoming.has_value()) {
          // Clean endpoint close resolves 0 so the Host accept loop exits cleanly.
          ResolveHandle(promise_id, 0);
          return;
        }
        auto& runtime = Runtime();
        auto ep_it = runtime.endpoints.find(ep_id);
        if (ep_it == runtime.endpoints.end() || ep_it->second->closing) {
          ResolveHandle(promise_id, 0);
          return;
        }
        const uint32_t inc_id = runtime.alloc_handle();
        if (inc_id == 0) {
          incoming->refuse(0, "handle table exhausted");
          RejectPromise(promise_id, "WASM handle table exhausted");
          return;
        }
        runtime.incomings.emplace(
            inc_id, BpWasmRuntime::IncomingSlot{ep_id, std::move(*incoming)});
        ResolveHandle(promise_id, inc_id);
      });
}

EMSCRIPTEN_KEEPALIVE void bp_iroh_incoming_accept(uint32_t incoming_id,
                                                  uint32_t promise_id) {
  auto& rt = Runtime();
  auto it = rt.incomings.find(incoming_id);
  if (it == rt.incomings.end()) {
    RejectPromise(promise_id, "Invalid incoming handle");
    return;
  }
  BpWasmRuntime::IncomingSlot slot = std::move(it->second);
  rt.incomings.erase(it);

  slot.incoming.accept(
      [ep_id = slot.ep_id,
       promise_id](iroh::Result<iroh::endpoint::Connection,
                                iroh::endpoint::ConnectError>
                       res) {
        if (res.is_err()) {
          RejectPromise(promise_id,
                        "incoming accept failed: " + res.error().message);
          return;
        }
        auto& runtime = Runtime();
        auto ep_it = runtime.endpoints.find(ep_id);
        if (ep_it == runtime.endpoints.end() || ep_it->second->closing) {
          res.value().close(0, "endpoint_closed");
          RejectPromise(promise_id, "Endpoint closed during incoming handshake");
          return;
        }
        const uint32_t cid = runtime.alloc_handle();
        if (cid == 0) {
          res.value().close(0, "handle table exhausted");
          RejectPromise(promise_id, "WASM handle table exhausted");
          return;
        }
        runtime.connections.emplace(
            cid, BpWasmRuntime::ConnSlot{ep_id, std::move(res.value())});
        ResolveHandle(promise_id, cid);
      });
}

EMSCRIPTEN_KEEPALIVE void bp_iroh_incoming_refuse(uint32_t incoming_id,
                                                  const char* reason) {
  auto& rt = Runtime();
  auto it = rt.incomings.find(incoming_id);
  if (it == rt.incomings.end()) return;
  auto inc = std::move(it->second.incoming);
  rt.incomings.erase(it);
  inc.refuse(0, (reason != nullptr && reason[0] != '\0')
                    ? std::string_view(reason)
                    : std::string_view("refused"));
}

EMSCRIPTEN_KEEPALIVE void bp_iroh_connect(uint32_t ep_id,
                                          const char* peer_id_hex,
                                          const char* relay_url,
                                          const char* alpn,
                                          uint32_t promise_id) {
  auto& rt = Runtime();
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end() || it->second->closing) {
    RejectPromise(promise_id, "Invalid or closing endpoint handle");
    return;
  }
  if (peer_id_hex == nullptr || peer_id_hex[0] == '\0' || alpn == nullptr ||
      alpn[0] == '\0') {
    RejectPromise(promise_id, "Missing peer_id_hex or alpn");
    return;
  }

  auto id_res = iroh::base::EndpointId::from_str(peer_id_hex);
  if (id_res.is_err()) {
    RejectPromise(promise_id, "Invalid peer EndpointId: " + id_res.error().message);
    return;
  }

  iroh::base::EndpointAddr target_addr(id_res.value());
  if (relay_url != nullptr && relay_url[0] != '\0') {
    auto r_res = iroh::base::RelayUrl::parse(relay_url);
    if (r_res.is_err()) {
      RejectPromise(promise_id, "Invalid relay_url: " + r_res.error().message);
      return;
    }
    target_addr.with_relay_url(std::move(r_res.value()));
  }

  const std::string_view alpn_sv(alpn);
  const std::span<const uint8_t> alpn_bytes(
      reinterpret_cast<const uint8_t*>(alpn_sv.data()), alpn_sv.size());

  iroh::endpoint::ConnectOptions opts;
  opts.allow_0rtt = false;

  it->second->endpoint.connect_with_opts(
      target_addr, alpn_bytes, std::move(opts),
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
        runtime.connections.emplace(
            cid, BpWasmRuntime::ConnSlot{ep_id, std::move(res.value())});
        ResolveHandle(promise_id, cid);
      });
}

EMSCRIPTEN_KEEPALIVE void bp_iroh_close(uint32_t ep_id, uint32_t promise_id) {
  auto& rt = Runtime();
  if (rt.scratch_is_secret) {
    rt.cleanse_scratch();
  }
  auto it = rt.endpoints.find(ep_id);
  if (it == rt.endpoints.end()) {
    ResolveVoid(promise_id);
    return;
  }
  auto slot = it->second;
  slot->closing = true;
  rt.record_closed_endpoint(ep_id);
  auto online_pids = std::move(slot->online_promise_ids);
  slot->online_promise_ids.clear();
  for (uint32_t pid : online_pids) {
    RejectPromise(pid, "Endpoint closed before coming online");
  }
  if (slot->pkarr_publisher) {
    slot->pkarr_publisher->stop();
  }
  rt.sweep_endpoint_handles(ep_id);
  slot->endpoint.close([ep_id, promise_id]() {
    auto& runtime = Runtime();
    if (runtime.scratch_is_secret) {
      runtime.cleanse_scratch();
    }
    runtime.sweep_endpoint_handles(ep_id);
    runtime.endpoints.erase(ep_id);
    ResolveVoid(promise_id);
  });
}

EMSCRIPTEN_KEEPALIVE const char* bp_iroh_conn_remote_id(uint32_t conn_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return "";
  auto rid = it->second.conn.try_remote_id();
  return rid.has_value() ? ReturnScratch(rid->to_string()) : "";
}

EMSCRIPTEN_KEEPALIVE uint32_t bp_iroh_conn_rtt_us(uint32_t conn_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return 0;
  const uint64_t rtt = it->second.conn.rtt_us();
  return static_cast<uint32_t>(
      std::min<uint64_t>(rtt, std::numeric_limits<uint32_t>::max()));
}

EMSCRIPTEN_KEEPALIVE const char* bp_iroh_conn_tls_info(uint32_t conn_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return "";
  const std::string ver = it->second.conn.tls_version();
  const std::string grp = it->second.conn.negotiated_group();
  const std::string cip = it->second.conn.cipher_name();
  std::string out = ver;
  if (!grp.empty()) {
    if (!out.empty()) out += " / ";
    out += grp;
  }
  if (!cip.empty()) {
    if (!out.empty()) out += " / ";
    out += cip;
  }
  return ReturnScratch(std::move(out));
}

EMSCRIPTEN_KEEPALIVE void bp_iroh_conn_on_closed(uint32_t conn_id,
                                                 uint32_t promise_id) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) {
    ResolveString(promise_id, "closed");
    return;
  }
  it->second.conn.on_closed([promise_id](const iroh::quic::CloseReason& reason) {
    ResolveString(promise_id, FormatCloseReason(reason));
  });
}

EMSCRIPTEN_KEEPALIVE uint32_t bp_iroh_conn_open_bi(uint32_t conn_id) {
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
  auto slot = std::make_shared<BpWasmRuntime::BiStreamSlot>();
  slot->ep_id = it->second.ep_id;
  slot->conn_id = conn_id;
  slot->send = std::move(bi_res.value().first);
  slot->recv = std::move(bi_res.value().second);
  rt.bistreams.emplace(sid, std::move(slot));
  return sid;
}

EMSCRIPTEN_KEEPALIVE void bp_iroh_conn_accept_bi(uint32_t conn_id,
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
        auto slot = std::make_shared<BpWasmRuntime::BiStreamSlot>();
        slot->ep_id = ep_id;
        slot->conn_id = conn_id;
        slot->send = std::move(res.value().first);
        slot->recv = std::move(res.value().second);
        runtime.bistreams.emplace(sid, std::move(slot));
        ResolveHandle(promise_id, sid);
      });
}

EMSCRIPTEN_KEEPALIVE void bp_iroh_conn_close(uint32_t conn_id,
                                             uint32_t app_code,
                                             const char* reason) {
  auto& rt = Runtime();
  auto it = rt.connections.find(conn_id);
  if (it == rt.connections.end()) return;
  it->second.conn.close(
      app_code, reason != nullptr ? std::string_view(reason) : std::string_view{});
}

EMSCRIPTEN_KEEPALIVE void bp_iroh_conn_destroy(uint32_t conn_id) {
  auto& rt = Runtime();
  std::vector<std::shared_ptr<BpWasmRuntime::BiStreamSlot>> doomed_streams;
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
    if (!it->second.conn.is_closed()) {
      it->second.conn.close(0, "destroyed");
    }
    rt.connections.erase(it);
  }
}

EMSCRIPTEN_KEEPALIVE void bp_iroh_stream_write_all(uint32_t sid,
                                                   const uint8_t* ptr,
                                                   int len,
                                                   uint32_t promise_id) {
  auto& rt = Runtime();
  auto it = rt.bistreams.find(sid);
  if (it == rt.bistreams.end()) {
    RejectPromise(promise_id, "Invalid stream handle");
    return;
  }
  if (len < 0 || len > kMaxStreamWriteBytes || (len > 0 && ptr == nullptr)) {
    RejectPromise(promise_id, "Invalid write buffer or length in bp_iroh_stream_write_all");
    return;
  }
  auto slot = it->second;
  const size_t write_len = static_cast<size_t>(len);
  if (slot->pending_write_ops >= kMaxPendingStreamWriteOps ||
      write_len > kMaxPendingStreamWriteBytes - slot->pending_write_bytes) {
    RejectPromise(promise_id, "Too many pending stream writes");
    return;
  }
  std::vector<uint8_t> data;
  if (len > 0) {
    data.assign(ptr, ptr + len);
  }
  ++slot->pending_write_ops;
  slot->pending_write_bytes += write_len;
  slot->pending_promises.push_back(promise_id);
  std::weak_ptr<BpWasmRuntime::BiStreamSlot> weak_slot = slot;
  slot->send.write_all(
      std::move(data),
      [weak_slot, promise_id, write_len](
          iroh::Result<void, iroh::quic::StreamError> res) {
        auto s = weak_slot.lock();
        if (!s) return;
        if (s->pending_write_ops > 0) --s->pending_write_ops;
        if (s->pending_write_bytes >= write_len) {
          s->pending_write_bytes -= write_len;
        } else {
          s->pending_write_bytes = 0;
        }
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

EMSCRIPTEN_KEEPALIVE void bp_iroh_stream_read_exact(uint32_t sid,
                                                    uint32_t num_bytes,
                                                    uint32_t promise_id) {
  // Enforce strict frame size cap BEFORE RecvStream::read_exact reserves heap memory.
  if (num_bytes == 0 || num_bytes > kMaxFrameReadBytes) {
    RejectPromise(
        promise_id,
        "Invalid read_exact byte count (must be between 1 and 65536)");
    return;
  }
  auto& rt = Runtime();
  auto it = rt.bistreams.find(sid);
  if (it == rt.bistreams.end()) {
    RejectPromise(promise_id, "Invalid stream handle");
    return;
  }
  auto slot = it->second;
  slot->pending_promises.push_back(promise_id);
  std::weak_ptr<BpWasmRuntime::BiStreamSlot> weak_slot = slot;
  slot->recv.read_exact(
      static_cast<size_t>(num_bytes),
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
                        "read_exact failed: " + res.error().message);
          return;
        }
        ResolveBytes(promise_id, res.value());
      });
}

EMSCRIPTEN_KEEPALIVE int bp_iroh_stream_finish(uint32_t sid) {
  auto& rt = Runtime();
  rt.last_error.clear();
  auto it = rt.bistreams.find(sid);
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

EMSCRIPTEN_KEEPALIVE void bp_iroh_stream_destroy(uint32_t sid) {
  auto& rt = Runtime();
  auto it = rt.bistreams.find(sid);
  if (it == rt.bistreams.end()) return;
  auto slot = std::move(it->second);
  rt.bistreams.erase(it);
  DestroyBiStreamSlot(slot, "Stream destroyed");
}

}  // extern "C"

int main() { return 0; }
