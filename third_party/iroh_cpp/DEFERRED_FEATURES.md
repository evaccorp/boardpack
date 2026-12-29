# Deferred Features (`iroh-cpp`)

This document tracks crates, modules, and native-only subsystems from `n0-computer/iroh` (`v1.7.0`, commit `21eba9a79aacee3542db5ca2e820c8414e36f26f`) that are **intentionally excluded** from the initial `iroh-cpp` port because they are not required for core iroh P2P QUIC connectivity in a **WASM/browser context** using the official `n0.computer` production/staging relays and Pkarr HTTPS discovery.

Each item below is preserved with its exact upstream location in `iroh-rust/`, compile-time feature/`cfg` gates, rationale for deferral, and implementation notes for tackling it in future phases.

---

## 1. Deferred Workspace Crates

| Upstream Crate | `iroh-rust` Path | LOC (`src/` / `tests/`) | Rationale for Deferral | Future Roadmap Notes |
|---|---|---|---|---|
| `iroh-dns-server` | `iroh-dns-server/` | 4,577 / 252 | Server-only authoritative DNS + DoH + Pkarr HTTP relay + Mainline DHT bridge (`axum`, `hickory-server`, `redb`, `n0-mainline`). Browsers and clients only *talk* to Pkarr/DNS relays; they never host one. | Only needed if self-hosting a C++ Pkarr/DNS server is desired later. Useful today purely as a protocol reference (e.g., CORS behavior on `/pkarr/<z32>`). |
| `iroh-bench` | `iroh/bench/` | 1,041 / 0 | Native multi-threaded throughput/latency benchmark binary comparing `iroh`, `noq`, and `s2n` (`hdrhistogram`, `tokio` multi-thread). Not part of the library surface. | Can be ported later as a standalone Bazel benchmark target under `//bench:` once native UDP + direct path support lands. |

---

## 2. Deferred Subsystems Within In-Scope Crates

### 2.1 `iroh-relay` Server & QUIC Address Discovery (QAD)

| Subsystem | `iroh-rust` Path | Feature / `cfg` Gate | Rationale | Future Roadmap Notes |
|---|---|---|---|---|
| **Relay Server & CLI Binary** | `iroh-relay/src/server.rs`, `iroh-relay/src/server/*.rs`, `iroh-relay/src/main.rs`, `iroh-relay/tests/*.rs` (~7,300 LOC) | `#[cfg(feature = "server")]` | Hosts an HTTP/HTTPS WebSocket relay server with ACME/Let's Encrypt TLS (`tokio-rustls-acme`), rate limiting, `DashMap` client routing table, and metrics. Not needed by WASM/browser clients connecting to `n0.computer` relays. | Implement a lightweight C++ in-process mock relay server for unit/integration testing first (already in scope for tests); a production C++ relay daemon can be added later if self-hosted C++ relays are needed. |
| **QUIC Address Discovery (QAD) Client & Server** | `iroh-relay/src/quic.rs` (557 LOC), `iroh/src/net_report.rs` QAD paths | `#[cfg(not(wasm_browser))]` (client) / `#[cfg(feature = "server")]` (server) | Connects over UDP/QUIC to relay port `7842` with ALPN `/iroh-qad/0` to discover reflexive public IPv4/IPv6 addresses (RFC / `draft-ietf-quic-address-discovery-00`). Browsers have no raw UDP sockets. | Add for native C++ builds when direct UDP transport and NAT traversal are implemented. |
| **Native 0-RTT TLS-Exporter Relay Auth (`KeyMaterialClientAuth`)** | `iroh-relay/src/protos/handshake.rs` (`KeyMaterialClientAuth`), `iroh-relay/src/client.rs` (`x-iroh-relay-client-auth-v1` header) | `#[cfg(not(wasm_browser))]` | Extracts 32 bytes via RFC 5705 TLS exporter (`label = b"iroh-relay handshake v1"`, `context = pubkey`) to save 1 RTT on WebSocket upgrade. Browser WebSocket APIs do not expose TLS keying material or custom HTTP upgrade headers; relays always support the challenge-response fallback. | Easy native optimization later using OpenSSL `SSL_export_keying_material()` on the native TLS WebSocket client; wire encoding is already specified in `docs/PORT_SPEC.md`. |
| **Native HTTP CONNECT Proxy & Happy Eyeballs TCP/TLS Dialer** | `iroh-relay/src/client/streams.rs`, `iroh-relay/src/client/tls.rs`, `iroh-relay/src/client/util.rs` | `#[cfg(not(wasm_browser))]` | Browser `WebSocket` and `fetch()` automatically inherit OS/browser proxy configuration, DNS resolution, and Happy Eyeballs. | Implement RFC 8305 Happy Eyeballs + HTTP CONNECT proxy tunneling in `src/io/native/` when hardening native desktop/server clients. |
| **OS Platform Certificate Verifier (`platform-verifier`)** | `iroh-relay/src/tls.rs` (`Mode::System`) | `#[cfg(feature = "platform-verifier")]` | Browsers handle TLS verification for `wss://` and `https://` natively; end-to-end iroh QUIC connections use RFC 7250 Raw Public Keys (no CA roots). | For native HTTPS/WSS clients, start with OpenSSL default trust store / embedded Mozilla roots and add Windows CryptoAPI / macOS Security.framework / Linux system store integration as needed. |

### 2.2 `iroh-dns` Native DNS Resolver

| Subsystem | `iroh-rust` Path | Feature / `cfg` Gate | Rationale | Future Roadmap Notes |
|---|---|---|---|---|
| **System/DoT/DoH `DnsResolver` & Staggered Lookups** | `iroh-dns/src/dns.rs` (1,294 LOC), `iroh/src/address_lookup/dns.rs` (125 LOC) | `#[cfg(not(wasm_browser))]` | Performs direct UDP/TCP/DoT/DoH DNS queries (`_iroh.<z32>.dns.iroh.link.` TXT records and A/AAAA staggered lookups). Browsers cannot open raw DNS sockets; `presets::N0` in WASM uses `PkarrPublisher` + `PkarrResolver` over HTTPS `fetch()` instead. | Can be added later for native C++ builds via `c-ares` or a lightweight DoH client over HTTPS (BCR has `c-ares`). |
| **Android JNI DNS Context Hook** | `iroh-dns/src/dns.rs` (`install_android_jni_context`) | `#[cfg(target_os = "android")]` | Android-specific JNI hook to read system DNS nameservers. | Defer until Android native target support is added. |

### 2.3 `iroh` Native Networking, Direct UDP & Hole-Punching

| Subsystem | `iroh-rust` Path | Feature / `cfg` Gate | Rationale | Future Roadmap Notes |
|---|---|---|---|---|
| **Direct IPv4/IPv6 UDP Transports & Socket Binding** | `iroh/src/socket/transports/ip.rs` (499 LOC), `iroh/src/endpoint/bind.rs` (217 LOC), `noq-udp` GSO/GRO & `fast-apple-datapath` | `#[cfg(not(wasm_browser))]`, `feature = "fast-apple-datapath"` | Binds OS UDP sockets (`0.0.0.0:0` / `[::]:0`), manages IP interface bindings, GSO/GRO batching, and Apple `sendmsg_x` datapath. Unavailable in browsers. | Core phase for native P2P direct connections: add `IpTransport` using POSIX/Winsock UDP sockets + `ngtcp2` multipath/migration. |
| **QUIC NAT Traversal (QNT) / Direct UDP Hole-Punching** | `iroh/src/socket/remote_map/remote_state.rs` (UDP address exchange, holepunching paths), `noq` `max_remote_nat_traversal_addresses` | Active only with IP transports | Coordinates simultaneous UDP hole-punching (`ADD_ADDRESS` / `PUNCH_ME_NOW` QUIC NAT traversal frames) to upgrade relayed connections to direct UDP. Requires raw UDP sockets and QUIC Multipath + QNT draft support in the QUIC stack. | `ngtcp2` supports connection migration; full IETF QUIC Multipath + n0 QNT hole-punching can be layered on once native `IpTransport` is added. Note: `BiasedRttPathSelector` and `RemotePathState` pruning logic *are* ported in Phase 3 so the path-selection architecture is ready. |
| **Portmapper (UPnP / PCP / NAT-PMP)** | `iroh/src/portmapper.rs` (90 LOC), external `portmapper` crate | `#[cfg(all(not(wasm_browser), feature = "portmapper"))]` | Sends LAN SSDP/UPnP/PCP/NAT-PMP multicast/UDP requests to local routers. Explicitly stubbed to a no-op under `wasm_browser` in `iroh-rust`. | Add behind a native-only build flag later if needed for residential NAT traversal. |
| **OS Network Interface Monitor (`netwatch`)** | `iroh/src/socket.rs` (`netmon` actor), `netwatch` crate | Partial/no-op in WASM | Subscribes to OS routing table / interface change events (Netlink, `NotifyRouteChange2`, SCDynamicStore) to trigger relay reconnection and IP re-binding. | In browsers, hook `window.addEventListener("online" / "offline")` in the JS/WASM adapter; add OS `netmon` for native targets later. |
| **Captive Portal Detection (`/generate_204`)** | `iroh/src/net_report/reportgen.rs` (`check_captive_portal`) | `#[cfg(not(wasm_browser))]` | Sends plaintext `http://<relay>/generate_204` with `X-Iroh-Challenge` / `X-Iroh-Response`. Blocked by browser mixed-content & CORS rules; explicitly disabled under `wasm_browser`. | Straightforward addition to native `net_report` alongside QAD probes. |
| **Prometheus / `iroh-metrics` Service Exporter** | `iroh/src/metrics.rs`, `iroh-metrics` crate | `#[cfg(feature = "metrics")]` | Exposes Prometheus HTTP scrape endpoints and global metric registries. | Keep lightweight atomic counter structs in `iroh-cpp` for stats/observability; defer Prometheus text exposition server. |
| **qlog Trace File Emission** | `iroh/src/endpoint/quic.rs` (`QlogConfig`, `QlogFactory`), `iroh/src/test_utils/qlog.rs` | `#[cfg(feature = "qlog")]` | Writes qlog JSON-SEQ diagnostic files to disk. | `ngtcp2` natively supports `qlog_write` callbacks; easy to wire up later behind a Bazel flag. |

### 2.4 External Ecosystem Crates (Outside `n0-computer/iroh` Workspace)

| Crate | Upstream Status | Notes |
|---|---|---|
| `iroh-tickets` (`EndpointTicket`) | External crate (`docs.rs/iroh-tickets`), removed from `iroh-base` before v1.7.0 | `EndpointAddr` serialization (postcard + JSON) is in scope in `iroh-cpp/src/base/`. Optional `EndpointTicket` base32 wrapper (`endpoint<base32(variant + postcard(EndpointAddr))>`) can be added later as an optional helper if desired. |
| `iroh-mdns-address-lookup` | External crate (`docs.rs/iroh-mdns-address-lookup`) | LAN mDNS peer discovery; requires UDP multicast sockets (native-only). |
| `iroh-mainline-address-lookup` | External crate (`docs.rs/iroh-mainline-address-lookup`) | Direct BitTorrent Mainline DHT Pkarr publishing/resolving; requires UDP sockets (native-only). |

### 2.5 Deferred Test Suites

| Test Suite | `iroh-rust` Path | Count | Reason Deferred |
|---|---|---|---|
| **Patchbay Linux Network Simulation** | `iroh/tests/patchbay.rs`, `iroh/tests/patchbay/*.rs`, `iroh-dns-server/tests/patchbay.rs` | 76 tests (75 `iroh` + 1 `iroh-dns-server`) | Strictly `#[cfg(target_os = "linux")]` user-namespace virtual router/NAT simulation (`patchbay` crate). Requires Linux kernel netns + direct UDP/NAT traversal. |
| **Relay Server & Embedding Integration Tests** | `iroh-relay/tests/{accept_emfile,relay_axum,relay_hyper,runtime_auth,timeouts}.rs` + `iroh-relay/src/server/*.rs` unit tests | 71 tests | Test the deferred `iroh-relay` server daemon & Axum/Hyper server embedding. |
| **Native DNS Resolver Tests** | `iroh-dns/src/dns.rs` (9), `iroh/src/defaults.rs` (1), `iroh/src/address_lookup.rs` DNS tests (3) | 13 tests | Test native UDP/DoT/DoH `DnsResolver` (gated `#[cfg(not(wasm_browser))]`). |
| **Native IP Binding & QAD Tests** | `iroh/src/endpoint.rs` `test_bind_addr_*` (8) + direct-only/holepunch tests, `iroh/src/socket/transports/ip.rs` (1), `iroh/src/net_report/reportgen.rs` `test_qad_probe_v4` (1), `iroh/src/net_report.rs` `qad_probe_accepts_ipv6_literal_relay_url` (1) | ~18 tests | Exercise OS UDP socket binding, QAD UDP probes, and relay-to-direct hole-punching upgrades. |
