# `iroh-cpp` Port Specification (Targeting `n0-computer/iroh` `v1.7.0`)

**Reference Upstream**: `n0-computer/iroh` tag `v1.7.0`, commit `21eba9a79aacee3542db5ca2e820c8414e36f26f` (checked out at `../iroh-rust`).  
**Target Language & Build**: C++20, Bazel Bzlmod subproject (`module(name = "iroh_cpp", version = "1.7.0")`), compiling cleanly to BOTH **native Windows (MSVC) / Linux / macOS** AND **single-threaded `wasm32-emscripten`** (`emsdk`, no `-pthread` / no `SharedArrayBuffer` requirement).  
**Core Dependencies**: `ngtcp2` (`v1.27.1`, sans-I/O QUIC RFC 9000/9001/9002/9221) + `openssl` (`4.1.1.bcr.2`, TLS 1.3 + RFC 7250 Raw Public Keys + Ed25519 + X25519 / `X25519MLKEM768` + `ngtcp2/crypto/ossl`) + `blake3` (`1.8.2.bcr.2`) + `googletest` (`1.18.0.bcr.1`).

---

## 1. Architecture & Zero-Overlap Module Layout

The codebase is layered bottom-up with strict dependency ordering so multiple workers can implement layers in parallel with **zero file overlap**. All protocol/crypto/QUIC/relay/discovery logic is **100% sans-I/O or abstract-I/O** so identical C++ code runs natively and inside `wasm32-emscripten`.

```text
iroh-cpp/
├── include/iroh/
│   ├── base/          # Layer 1: Keys, EndpointAddr, RelayUrl, encodings, VarInt, Postcard
│   ├── dns/           # Layer 2: Pkarr SignedPacket, BEP-44, DNS TXT wire codec, EndpointInfo
│   ├── relay/         # Layer 3: Relay wire protos (handshake v1-v3, FrameType 0..13), RelayMap, KeyCache, PingTracker, sans-I/O RelayClient
│   ├── quic/          # Layer 4: ngtcp2 + OpenSSL TLS 1.3 RFC 7250 RPK engine, MappedAddrs, streams, datagrams, 0-RTT
│   ├── net/           # Layer 5: net_report HTTPS /ping prober, AddressLookup (Memory + Pkarr), PathState, BiasedRttPathSelector, RelayActor/Transport, TestTransport
│   ├── endpoint/      # Layer 6: Endpoint, EndpointBuilder, Connection, Incoming, Router, ProtocolHandler, presets::N0, defaults
│   └── io/            # Layer 7: Platform I/O interfaces + Native (Winsock/POSIX+OpenSSL) & WASM (Emscripten WS/fetch/timers/Embind) adapters
├── src/
│   ├── base/          # BUILD.bazel: //src/base:iroh_base
│   ├── dns/           # BUILD.bazel: //src/dns:iroh_dns
│   ├── relay/         # BUILD.bazel: //src/relay:iroh_relay
│   ├── quic/          # BUILD.bazel: //src/quic:iroh_quic
│   ├── net/           # BUILD.bazel: //src/net:iroh_net
│   ├── endpoint/      # BUILD.bazel: //src/endpoint:iroh_endpoint (re-exported by //:iroh)
│   └── io/
│       ├── native/    # BUILD.bazel: //src/io/native:io_native (select() native-only)
│       └── wasm/      # BUILD.bazel: //src/io/wasm:io_wasm (select() wasm32-only + Embind JS bindings)
└── tests/
    ├── base/          # Unit tests matching iroh-base (18+ tests)
    ├── dns/           # Unit tests matching iroh-dns WASM core (5+ tests)
    ├── relay/         # Unit/property/mock-server tests matching iroh-relay client+protos (46+ tests)
    ├── quic/          # Unit tests for TLS 1.3 RPK, SNI, ALPN, 0-RTT, PQ KEX, MappedAddrs, streams/datagrams
    ├── net/           # Unit tests for net_report, AddressLookup, PathState, BiasedRttPathSelector, RelayActor, TestTransport
    ├── endpoint/      # Unit & loopback tests for Endpoint, Connection, Router, Hooks
    └── integration/   # Live n0 staging relay + Pkarr integration tests (native + real Chrome/Node WASM)
```

### Dependency DAG (Strictly Acyclic)
```text
base  ──►  dns  ──►  relay  ──►  net  ──►  endpoint  ──►  io/{native,wasm}
                        │          ▲           ▲
                        └──► quic ─┴───────────┘
```

### Namespace & Error Convention
- Primary namespace: `iroh` with sub-namespaces `iroh::base`, `iroh::dns`, `iroh::relay`, `iroh::quic`, `iroh::net`, `iroh::endpoint`, `iroh::io`.
- Use a lightweight C++20 `iroh::Result<T, E>` (or `iroh::Expected<T, Error>` — do not require `<expected>` if MSVC/Emscripten stdlib versions differ; a small header `include/iroh/base/result.hpp` guarantees portability across C++20 toolchains).
- **No C++ exceptions required** across WASM boundaries; return typed error enums + human-readable messages.
- **Single-threaded WASM safety**: Never spawn `std::thread` or require `-pthread` in core layers (`base`, `dns`, `relay`, `quic`, `net`, `endpoint`). Core state machines are driven by a single-threaded cooperative event loop / timer / callback interface (`iroh::io::EventLoop`).

---

## 2. Exact Wire Specifications & Constants (Verified from `iroh-rust` v1.7.0)

### 2.1 Layer 1 — `iroh::base` (`iroh-base/src/{key,relay_url,endpoint_addr}.rs`)

#### A. Cryptographic Identity (`PublicKey` / `EndpointId`, `SecretKey`, `Signature`)
- **Algorithm**: Ed25519 (RFC 8032), **strict verification** (`verify_strict` — reject non-canonical `S >= L`, small-order points, and invalid curve decompression).
- **`PublicKey` / `EndpointId`**: 32-byte compressed Edwards Y coordinate (`kLength = 32`).
  - `from_bytes(span<const uint8_t, 32>)`: **MUST validate** that the 32 bytes represent a valid Ed25519 point (OpenSSL `EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, ...)` alone does NOT reject all invalid points — verify point decompression / Edwards curve equation $y^2 - x^2 = 1 + d x^2 y^2 \pmod{2^{255}-19}$ or via strict Ed25519 check! Note: `PublicKey::from_bytes(&[0; 32])` **IS valid** in `ed25519-dalek` — the identity-ish compressed point `(0, 0)` decompresses validly, as tested in `iroh-base/src/key.rs:519` and `527`! Validate carefully against `ed25519-dalek::VerifyingKey::from_bytes` semantics!).
  - **Display (`to_string`)**: 64-character lowercase hex (`0-9a-f`).
  - **`fmt_short()`**: First 5 bytes as 10-character lowercase hex.
  - **`from_str(string_view)`**:
    - If `len == 64`: decode lowercase hex (`HEXLOWER`).
    - Otherwise: uppercase ASCII and decode RFC 4648 unpadded **base32** (`ABCDEFGHIJKLMNOPQRSTUVWXYZ234567`, 52 chars for 32 bytes).
    - Reject wrong length or invalid chars with typed `KeyParsingError`.
  - **`to_z32()` / `from_z32(string_view)`**: **z-base-32** encoding using alphabet:
    ```text
    ybndrfg8ejkmcpqxot1uwisza345h769
    ```
    (52 characters for 32 bytes, no padding; case-sensitive lowercase).
  - **Postcard binary encoding**: 32 raw bytes (**NO length prefix**).
  - **JSON encoding**: 64-char lowercase hex string.
- **`SecretKey`**: 32-byte Ed25519 seed (`zeroize` on destruction via `OPENSSL_cleanse`).
  - `generate()`: CSPRNG 32 bytes (`RAND_bytes` / `crypto.getRandomValues`).
  - `from_str`: same hex/base32 decoding as `PublicKey`.
  - `sign(span<const uint8_t>) -> Signature` (64 bytes).
- **`Signature`**: 64 bytes (`kLength = 64`). Postcard binary encoding: 64 raw bytes (**NO length prefix** — `iroh-base/src/key.rs:344` uses `serialize_tuple(64)`).

#### B. `RelayUrl` (`iroh-base/src/relay_url.rs`)
- Wraps a normalized RFC 3986 / WHATWG URL.
- **Construction / Deserialization normalization**:
  - If the URL has a host/base and its path does NOT end with `'/'`, append `'/'` to the path (preserving query/fragment):
    - `"https://example.com"` → `"https://example.com/"`
    - `"https://example.com/prefix"` → `"https://example.com/prefix/"`
    - `"https://example.com/a/b?x=1"` → `"https://example.com/a/b/?x=1"`
  - Preserve trailing dot on domain when dialing (e.g., `"https://example.com./"` keeps `domain = "example.com."`).
- **`signature_canonical() -> std::optional<std::string>`** (CRITICAL for relay v3 handshake!):
  1. Map scheme: `"http"` / `"ws"` → `("http", 80)`; `"https"` / `"wss"` → `("https", 443)`; any other scheme → `std::nullopt`.
  2. Host normalization:
     - Domain: ASCII-lowercased & punycode/IDNA-encoded (e.g. `Bücher.example` → `xn--bcher-kva.example`), strip **at most one** trailing `'.'`. If resulting domain is empty or still ends with `'.'` (e.g. `"."` or `"relay.example.com.."`), return `std::nullopt`.
     - IPv4: dotted decimal (`1.2.3.4`).
     - IPv6: compressed RFC 5952 inside brackets (`[::1]`).
  3. Port: omit if absent or equal to default port (`80` for http/ws, `443` for https/wss); otherwise `:<port>`.
  4. Drop userinfo (`user:pw@`), query (`?q=1`), and fragment (`#f`).
  5. Path: ensure trailing `'/'`.
  6. Format: `"{scheme}://{host}{port}{path}"`.
  - **Verified test cases** (`iroh-base/src/relay_url.rs:188`):
    - `"https://relay.example.com"` → `"https://relay.example.com/"`
    - `"wss://Relay.Example.COM.:443/"` → `"https://relay.example.com/"`
    - `"ws://relay.example.com:80"` → `"http://relay.example.com/"`
    - `"https://user:pw@relay.example.com/a?q=1#f"` → `"https://relay.example.com/a/"`
    - `"https://relay.example.com:8443/a/"` → `"https://relay.example.com:8443/a/"`
    - `"https://Bücher.example/"` → `"https://xn--bcher-kva.example/"`
    - `"http://[0:0::1]:3340/"` → `"http://[::1]:3340/"`
    - Invalid (`nullopt`): `"https://./"`, `"https://relay.example.com../"`, `"foo://relay.example.com/"`.

#### C. `EndpointAddr`, `TransportAddr`, `CustomAddr` (`iroh-base/src/endpoint_addr.rs`)
- **`CustomAddr`**: `{ uint64_t id; std::vector<uint8_t> data; }`.
  - String format (`Display`/`FromStr`): `"{id:x}_{hexlower(data)}"` (no `0x` prefix, no leading zeros on `id`; e.g., `1_a1b2c3d4e5f6`, `0_`, `deadbeef_0102`). Reject missing `_`, non-hex id/data, odd-length hex data.
  - Raw binary (`to_vec`/`from_bytes`): `<8B little-endian u64 id><raw data bytes>` (min 8 bytes).
  - Postcard binary: `<uleb128 id><uleb128 data.size()><raw data bytes>`.
  - Reserved IDs (`TRANSPORTS.md`): `0x00..0x1F` reserved, `0x20` TestTransport, `0x544F52` Tor, `0x424C45` BLE.
- **`TransportAddr`** (`std::variant<RelayUrl, SocketAddr, CustomAddr>`):
  - Display: `"relay:<url>"`, `"ip:<addr>"`, `"custom:<custom>"`.
  - Postcard enum discriminant (uleb128): `0` = `Relay(RelayUrl)` (uleb128 len + UTF-8 URL), `1` = `Ip(SocketAddr)` (Rust `serde` non-human-readable enum: `0x00` = V4 `<4B ipv4 octets><uleb128 u16 port>`, `0x01` = V6 `<16B ipv6 octets><uleb128 u16 port>`), `2` = `Custom(CustomAddr)`.
- **`EndpointAddr`**: `{ EndpointId id; std::set<TransportAddr> addrs; }`.
  - Postcard: `<32B id><uleb128 count><sorted TransportAddr...>`. Deserialization MUST gracefully reject malformed/bit-flipped bytes without crashing or OOMing.

#### D. Two Distinct VarInt Encodings (CRITICAL!)
Implement BOTH explicitly in `include/iroh/base/varint.hpp` and `include/iroh/base/postcard.hpp`:
1. **QUIC VarInt (RFC 9000 §16)** — used for `iroh-relay` `FrameType` tags:
   - Big-endian with 2-bit length prefix in bits 7..6 of byte 0:
     - `00` (1B): `0 .. 2^6 - 1` (`0..63`)
     - `01` (2B): `0 .. 2^14 - 1` (`0..16383`)
     - `10` (4B): `0 .. 2^30 - 1`
     - `11` (8B): `0 .. 2^62 - 1`
2. **Postcard VarInt (Unsigned LEB128)** — used inside postcard-encoded structs (`ClientAuth`, `ServerDeniesAuth`, `EndpointAddr`, `CustomAddr`):
   - Little-endian base-128: 7 payload bits per byte, MSB `0x80` = more bytes follow.
   - `uint8_t` is encoded as 1 raw byte (NOT varint); `u16`/`u32`/`u64`/`usize` are ULEB128; fixed `[u8; N]` arrays have NO length prefix; `serde_bytes` / `Vec<u8>` / `String` have ULEB128 byte length prefix followed by raw bytes.

---

### 2.2 Layer 2 — `iroh::dns` (`iroh-dns/src/{pkarr,attrs,endpoint_info}.rs`)

#### A. Pkarr `SignedPacket` Wire Format (`iroh-dns/src/pkarr.rs`)
- Constants: `kMaxDnsPacketSize = 1000`, `kHeaderSize = 104` (`32 + 64 + 8`), `kMaxSignedPacketSize = 1104`.
- **Full Wire Layout** (`from_bytes` / `as_bytes`):
  ```text
  [0..32)    32B  Ed25519 PublicKey
  [32..96)   64B  Ed25519 Signature
  [96..104)   8B  Big-Endian uint64_t timestamp (microseconds since UNIX epoch, strictly monotonic)
  [104..N) <=1000B RFC 1035 DNS Reply Packet (compressed)
  ```
- **HTTP Relay Payload** (`to_relay_payload` / `from_relay_payload`, max 1072 bytes): bytes `[32..N)` (omits leading 32B public key since it's in the URL path `/pkarr/<z32>`).
- **BEP-44 Signable Message**:
  ```text
  "3:seqi" + decimal_ascii(timestamp_micros) + "e1:v" + decimal_ascii(dns_packet.size()) + ":" + dns_packet_bytes
  ```
  Signed/verified with Ed25519 (`SecretKey::sign` / `PublicKey::verify`).
- **Monotonic `Timestamp::now()`**: Atomic `max(system_micros, last + 1)` so rapid or NTP-adjusted publishes always have strictly increasing `seq`.
- **Comparison (`more_recent_than`)**: Compare `timestamp` first; tie-break lexicographically on `encoded_packet`.

#### B. DNS Packet & TXT Record Encoding (`iroh-dns/src/{pkarr,attrs,endpoint_info}.rs`)
- **Record Name**: `_iroh.<z32-endpoint-id>` (normalized relative to `<z32-endpoint-id>` origin; strip optional trailing `.`).
- **DNS Packet Header (12 bytes)**:
  - `ID = 0x0000`, `FLAGS = 0x8000` (QR=1 reply), `QDCOUNT = 0`, `ANCOUNT = num_txt_records`, `NSCOUNT = 0`, `ARCOUNT = 0`.
- **Answer RRs**:
  - `NAME`: DNS wire labels (`\x05_iroh\x34<52B z32>\x00` for first RR; use standard RFC 1035 compression pointer `0xC0 0x0C` for subsequent RRs to stay under 1000 bytes!).
  - `TYPE = 16` (`TXT`), `CLASS = 1` (`IN`), `TTL = u32 BE` (default `30`), `RDLENGTH = u16 BE`.
  - `RDATA`: Sequence of `<u8 chunk_len><chunk_bytes>` character-strings (each chunk `<= 255` bytes; on parse, concatenate all character-strings in a TXT RR into a single UTF-8 string).
- **TXT Attribute Strings** (`IROH_TXT_NAME = "_iroh"`, RFC 1464 `key=value`):
  - `relay=<RelayUrl>` (e.g., `relay=https://use1-1.relay.n0.iroh.link./`)
  - `addr=<SocketAddr or CustomAddr>` (e.g., `addr=127.0.0.1:1234` or `addr=2a_abab...`)
  - `user-data=<utf8>` (`UserData::kMaxLength = 245` bytes, since `10 + 245 = 255` max single TXT chunk).
  - Note: Multiple TXT RRs are emitted (one per attribute value, ordered by key `relay`, `addr`, `user-data` in `BTreeMap` order). On parse, split on first `'='` (`parts.next(), parts.next()`), unknown keys error, malformed `relay`/`addr` values are skipped via `filter_map`, and `EndpointData` preserves order with deduplication.
- **`AddrFilter`**: `unfiltered()`, `relay_only()` (default for `PkarrPublisher`), `ip_only()`, or custom predicate.

---

### 2.3 Layer 3 — `iroh::relay` (`iroh-relay/src/{http,client,relay_map,key_cache,ping_tracker,protos/*}.rs`)

#### A. HTTP / WebSocket Upgrade & Protocol Negotiation (`iroh-relay/src/http.rs`, `client.rs`)
- **Relative Paths** (joined onto `RelayUrl`, which has trailing `/`):
  - Relay WebSocket path: `"relay"` (`https://host/prefix/` → `wss://host/prefix/relay`; `http://` → `ws://`).
  - Latency probe path: `"ping"` (`https://host/prefix/` → `https://host/prefix/ping`).
- **Auth Token**:
  - Native: HTTP header `Authorization: Bearer <token>` (reject invalid HTTP header values).
  - WASM/Browser: query param `?token=<percent_encoded_token>` on the `wss://.../relay` URL.
- **Subprotocol Negotiation (`Sec-WebSocket-Protocol`)**:
  - Enum `ProtocolVersion`:
    - `V1 = "iroh-relay-v1"`
    - `V2 = "iroh-relay-v2"` (replaces `Health` frame 11 with `Status` frame 13)
    - `V3 = "iroh-relay-v3"` (binds challenge signature to `RelayUrl::signature_canonical()`)
  - Client offers all versions `>= min_protocol_version`, **newest first**: `["iroh-relay-v3", "iroh-relay-v2", "iroh-relay-v1"]` (default `min_protocol_version = V1`).
  - Server selects highest mutually supported version in `101 Switching Protocols` `Sec-WebSocket-Protocol` header (or rejects with HTTP `426 Upgrade Required`).
  - **CRITICAL security check**: Client MUST validate the server's chosen subprotocol is known AND `>= min_protocol_version` **BEFORE** running the handshake or signing any challenge!

#### B. Handshake Protocol (`iroh-relay/src/protos/handshake.rs`)
All handshake messages travel in **WebSocket Binary messages** (`opcode = 0x2`; Text frames are protocol errors).
- **Flow (WASM / Challenge-Response)**:
  1. Server sends `FrameType::ServerChallenge (0x00)`:
     - Wire (17 bytes): `[0x00][16B random challenge]`
  2. Client computes 32-byte digest `msg`:
     - If `protocol_version < V3` (`V1` or `V2`):
       ```cpp
       // blake3::derive_key("iroh-relay handshake v1 challenge signature", challenge[16])
       ```
     - If `protocol_version >= V3`:
       ```cpp
       // blake3_hasher_init_derive_key(&h, "iroh-relay handshake v3 challenge signature");
       // blake3_hasher_update(&h, challenge, 16);
       // blake3_hasher_update(&h, canonical_url.data(), canonical_url.size());
       // blake3_hasher_finalize(&h, msg, 32);
       ```
       where `canonical_url = relay_url.signature_canonical()`.
  3. Client signs 32-byte `msg` with Ed25519 `SecretKey` → 64-byte `signature`.
  4. Client sends `FrameType::ClientAuth (0x01)`:
     - Wire (**98 bytes** exact!): `[0x01][32B public_key][0x40][64B signature]`
     - *(Note: `0x40` = 64 is the postcard `serde_bytes` length prefix for `signature`, while `public_key` has NO length prefix!)*
  5. Server replies with either:
     - `FrameType::ServerConfirmsAuth (0x02)`: Wire (**1 byte**): `[0x02]`
     - `FrameType::ServerDeniesAuth (0x03)`: Wire: `[0x03][uleb128 reason_len][utf8 reason]`
- *(Native optional fast-path for future use)*: HTTP header `x-iroh-relay-client-auth-v1: BASE64URL_NOPAD(postcard(KeyMaterialClientAuth))` (113 raw bytes: `[32B pubkey][0x40][64B sig][16B suffix]`, derived from 32B TLS exporter with label `b"iroh-relay handshake v1"`, context `pubkey`; if server cannot verify it, server falls back transparently by sending `ServerChallenge`).

#### C. Relay Send/Recv Frame Wire Formats (`iroh-relay/src/protos/{common,relay}.rs`)
Every WebSocket binary message starts with QUIC VarInt `FrameType` (`0x04..0x0d`):

| Tag | `FrameType` | Direction | Wire Layout (after 1B QUIC VarInt tag) | Rules |
|---|---|---|---|---|
| `0x04` | `ClientToRelayDatagram` | C → S | `<32B dst EndpointId><1B ECN><datagram bytes>` | Total frame `<= 65536` (`MAX_PACKET_SIZE`) |
| `0x05` | `ClientToRelayDatagramBatch` | C → S | `<32B dst EndpointId><1B ECN><2B BE u16 segment_size><batched bytes>` | `segment_size != 0` when batch; total `<= 65536` |
| `0x06` | `RelayToClientDatagram` | S → C | `<32B src EndpointId><1B ECN><datagram bytes>` | Payload len `<= 65536` |
| `0x07` | `RelayToClientDatagramBatch` | S → C | `<32B src EndpointId><1B ECN><2B BE u16 segment_size><batched bytes>` | `segment_size == 0` decoded as `std::nullopt` |
| `0x08` | `EndpointGone` | S → C | `<32B peer EndpointId>` | Exact payload len = 32 |
| `0x09` | `Ping` | Both | `<8B opaque payload>` | Exact payload len = 8; echo back in `Pong` |
| `0x0a` | `Pong` | Both | `<8B echoed payload>` | Exact payload len = 8 |
| `0x0b` | `Health` | S → C | `<UTF-8 problem string>` | **V1 ONLY** (`FrameNotAllowedInVersion` in `>= V2`) |
| `0x0c` | `Restarting` | S → C | `<4B BE u32 reconnect_in_ms><4B BE u32 try_for_ms>` | Exact payload len = 8 |
| `0x0d` | `Status` | S → C | `<1B discriminant>`: `0`=Healthy, `1`=SameEndpointIdConnected, `2`=RateLimited, `n`=Unknown(n) | **`>= V2` ONLY** (`FrameNotAllowedInVersion` in `V1`) |

- **ECN byte values** (matching `noq_proto::EcnCodepoint` / RFC 3168): `0x00` = None, `0x01` = Ect1, `0x02` = Ect0, `0x03` = Ce (any other bits → None).
- **Verified Snapshot Hex Vectors** (`SecretKey::from_bytes([42u8; 32])`, whose `PublicKey` is `197f6b23e16c8532c6abc838facd5ea789be0c76b2920334039bfa8b3d368d61`, from `iroh-relay/src/protos/relay.rs:610-760`):
  - `Health("Hello? Yes this is dog.")`: `0b 48 65 6c 6c 6f 3f 20 59 65 73 20 74 68 69 73 20 69 73 20 64 6f 67 2e`
  - `EndpointGone(pk)`: `08 19 7f 6b 23 e1 6c 85 32 c6 ab c8 38 fa cd 5e a7 89 be 0c 76 b2 92 03 34 03 9b fa 8b 3d 36 8d 61`
  - `Ping([42; 8])`: `09 2a 2a 2a 2a 2a 2a 2a 2a`
  - `Pong([42; 8])`: `0a 2a 2a 2a 2a 2a 2a 2a 2a`
  - `RelayToClientDatagramBatch(pk, CE, seg=6, "Hello World!")`: `07 <32B pk> 03 00 06 48 65 6c 6c 6f 20 57 6f 72 6c 64 21`
  - `RelayToClientDatagram(pk, CE, None, "Hello World!")`: `06 <32B pk> 03 48 65 6c 6c 6f 20 57 6f 72 6c 64 21`
  - `ClientToRelayDatagramBatch(pk, CE, seg=6, "Hello World!")`: `05 <32B pk> 03 00 06 48 65 6c 6c 6f 20 57 6f 72 6c 64 21`
  - `ClientToRelayDatagram(pk, CE, None, "Hello World!")`: `04 <32B pk> 03 48 65 6c 6c 6f 20 57 6f 72 6c 64 21`
  - `Restarting(10ms, 20ms)`: `0c 00 00 00 0a 00 00 00 14`
  - `Status(SameEndpointIdConnected)`: `0d 01`; `Status(RateLimited)`: `0d 02`.
- **`Datagrams::take_segments(num_segments)`**: Splits up to `num_segments * segment_size` bytes off the front; clears `segment_size` to `nullopt` if remaining bytes `<= segment_size` or returned batch has `<= 1` segment.
- **`PingTracker`**: `PING_TIMEOUT = 5s`, `MIN_HEALTH_CHECK_TIMEOUT = 500ms`; dynamic ping timeout = `clamp(last_rtt * 3, 500ms, max_timeout)`. Only tracks the latest ping; ignores stale pongs.
- **`KeyCache`**: LRU cache (`default client capacity = 128`, `0` = disabled) mapping `[u8; 32]` → validated `PublicKey`.

---

### 2.4 Layer 4 — `iroh::quic` (`iroh/src/tls*.rs`, `endpoint/quic.rs`, `socket/mapped_addrs.rs`)

#### A. TLS 1.3 with RFC 7250 Raw Public Keys (CRITICAL!)
- **TLS Version**: **TLS 1.3 ONLY** (`TLS1_3_VERSION`). TLS 1.2 MUST be disabled.
- **RFC 7250 Raw Public Keys (NO X.509 certificates!)**:
  - Enable `TLSEXT_cert_type_rpk` (value `2`) on BOTH `client_certificate_type` and `server_certificate_type` extensions (`SSL_CTX_set_options` / OpenSSL `SSL_CTRL_SET_CLIENT_CERT_TYPES` & `SSL_CTRL_SET_SERVER_CERT_TYPES` via `SSL_set1_client_cert_type` / `SSL_set1_server_cert_type` with `{TLSEXT_cert_type_rpk}`).
  - Present local Ed25519 keypair via `SSL_CTX_use_PrivateKey` + `SSL_CTX_use_PublicKey` (OpenSSL 3.2+/4.x emits the RFC 7250 44-byte SubjectPublicKeyInfo DER automatically when RPK is negotiated).
  - **Exact 44-byte Ed25519 SPKI DER**:
    ```text
    30 2a 30 05 06 03 2b 65 70 03 21 00  <32 bytes raw Ed25519 public key>
    ```
  - **Mutual Authentication**:
    - Server requests & requires client RPK (`SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT`).
    - Client verifies server's RPK matches the exact dialed `EndpointId` (byte-for-byte comparison of the 32-byte raw Ed25519 public key / 44-byte SPKI).
    - Server extracts client's authenticated `EndpointId` from `SSL_get0_peer_rpk(ssl)` (32-byte raw Ed25519 pubkey) after handshake completion.
    - Signature scheme: **Ed25519 only** (`ed25519`, `0x0807`).
- **SNI**: **Disabled on the wire** (`enable_sni = false`; do NOT call `SSL_set_tlsext_host_name`). Local session-ticket bucket key uses synthetic `<BASE32_DNSSEC(endpoint_id)>.iroh.invalid` (e.g., `[0; 32]`'s pubkey → `7dl2ff6emqi2qol3l382krodedij45bn3nh479hqo14a32qpr8kg.iroh.invalid`).
- **ALPN**: Mandatory non-empty application-defined byte slices (wire format: length-prefixed list in OpenSSL `SSL_set_alpn_protos` / server ALPN select callback). Connection fails if no common ALPN is negotiated.
- **Key Exchange & Ciphers**:
  - Must support `TLS_AES_128_GCM_SHA256` (RFC 9001 QUIC Initial cipher suite), plus `TLS_AES_256_GCM_SHA384` and `TLS_CHACHA20_POLY1305_SHA256`.
  - Default KEX group preference: `X25519MLKEM768:X25519:P-256:P-384` (matches `iroh-rust`'s `tls-ring-ml-kem` / `tls-aws-lc-rs` default, seamlessly interoperating with both PQ-capable and classical `iroh-rust` peers!).
- **0-RTT Early Data**: Enabled (`max_early_data_size = 0xFFFFFFFF`), session ticket cache capacity = `256` (`8 * 32`) keyed by target `EndpointId`.

#### B. QUIC Engine (`ngtcp2` + `ngtcp2/crypto/ossl`)
- **QUIC Version**: `NGTCP2_PROTO_VER_V1` (RFC 9000, `0x00000001`), QUIC Datagrams enabled (RFC 9221, `max_datagram_frame_size`).
- **Transport Defaults** (matching `iroh/src/endpoint/quic.rs` & `socket.rs`):
  - `max_idle_timeout = 30s` (relay path idle timeout = `30s`; direct path idle timeout = `15s`)
  - `keep_alive_interval = 5s` (`HEARTBEAT_INTERVAL`)
  - `initial_mtu = 1200`, `min_mtu = 1200`, `max_udp_payload_size = 1452` (or default 1200–1452 safe over WS relay)
  - `max_concurrent_bidi_streams` / `max_concurrent_uni_streams` = `100` (configurable)
  - `initial_max_data` / `initial_max_stream_data_*` = `1.25 MiB` / `1 MiB` (configurable)
  - `handshake_token` AEAD & stateless reset HMAC: BLAKE3 keyed hash (32-byte key).
- **Virtual Mapped Addresses (`include/iroh/quic/mapped_addrs.hpp`)**:
  - Maps non-IP peers to synthetic IPv6 ULAs (RFC 4193) with fixed dummy port `12345`:
    - Prefix `fd15:70a:510b:` (`[0xfd, 0x15, 0x07, 0x0a, 0x51, 0x0b]`)
    - `EndpointIdMappedAddr`: `fd15:70a:510b:0000::/64` (random 64-bit host ID)
    - `RelayMappedAddr`: `fd15:70a:510b:0001::/64` (`(RelayUrl, EndpointId)`)
    - `CustomMappedAddr`: `fd15:70a:510b:0003::/64` (`CustomAddr`)
    - `DEFAULT_FAKE_ADDR`: `[fd15:70a:510b:0:ffff:ffff:ffff:ffff]:12345`
  - Bidirectional `AddrMap<K, V>` with random collision-free generation.

---

### 2.5 Layer 5 — `iroh::net` (`net_report`, `address_lookup`, `socket/remote_map`, `socket/transports/relay`, `test_transport`)

#### A. Default `n0.computer` Infrastructure (`include/iroh/endpoint/defaults.hpp`)
- **Production Relays (`RelayMode::Default`)**:
  - `https://use1-1.relay.n0.iroh.link.` (NA East)
  - `https://usw1-1.relay.n0.iroh.link.` (NA West)
  - `https://euc1-1.relay.n0.iroh.link.` (EU)
  - `https://aps1-1.relay.n0.iroh.link.` (Asia-Pacific)
- **Staging Relays (`RelayMode::Staging`, or env `IROH_FORCE_STAGING_RELAYS` non-empty)**:
  - `https://use1-1.staging-relay.n0.iroh.link.` (NA East)
  - `https://euc1-1.staging-relay.n0.iroh.link.` (EU)
- **Pkarr HTTP Relays**:
  - Prod: `https://dns.iroh.link/pkarr` (DNS origin: `dns.iroh.link.`)
  - Staging: `https://staging-dns.iroh.link/pkarr` (DNS origin: `staging-dns.iroh.link.`)

#### B. `net_report` HTTPS Prober (`iroh/src/net_report/`)
- **Timeouts**: `OVERALL_REPORT_TIMEOUT = 5s`, `PROBES_TIMEOUT = 3s`, `NET_REPORT_TIMEOUT = 10s`, `FULL_REPORT_INTERVAL = 5 min`.
- **ProbePlan (WASM/HTTPS)**:
  - For each relay in `RelayMap`, schedule 3 staggered `Probe::Https` attempts at delays `200ms`, `300ms`, `400ms` (`HTTPS_OFFSET = 200ms`, `DEFAULT_INITIAL_RETRANSMIT = 100ms`).
  - Each probe sends `GET <relay_url>ping`, measures RTT until response headers arrive, expects HTTP 2xx (`200 OK` with `Access-Control-Allow-Origin: *`), drains up to `8 KiB` body.
  - First successful probe in a `ProbeSet` cancels remaining retries for that relay.
  - `Report::preferred_relay` = relay with minimum measured latency (with history hysteresis across reports).

#### C. `AddressLookup` (`iroh/src/address_lookup.rs`, `memory.rs`, `pkarr.rs`)
- Abstract interface: `publish(const EndpointData&)`, `resolve(EndpointId, callback/stream)`, `provenance()`.
- `AddressLookupServices`: fans out `publish()` (applying optional `AddrFilter`) and merges concurrent `resolve()` streams across registered services; errors from one resolver do NOT abort others.
- **`MemoryLookup`**: in-memory map `EndpointId -> (EndpointData, last_updated_us)`, `PROVENANCE = "memory_lookup"`, supports `set_endpoint_info`, `add_endpoint_info` (merges addrs), `get_endpoint_info`, `remove_endpoint_info`.
- **`PkarrPublisher`**:
  - Default filter: `AddrFilter::relay_only()`. Default TTL: `30s`. Default republish interval: `5 min`.
  - On endpoint address change (or every 5 min), builds `SignedPacket` and sends `PUT <pkarr_relay>/<z32(endpoint_id)>` with body `signed_packet.to_relay_payload()`.
  - On failure, linear backoff retry after `failed_attempts` seconds (`1s, 2s, 3s, ...`).
- **`PkarrResolver`**:
  - Sends `GET <pkarr_relay>/<z32(endpoint_id)>`, verifies Ed25519 signature via `SignedPacket::from_relay_payload(&endpoint_id, body)`, parses `EndpointInfo::from_pkarr_signed_packet()`, emits `Item` with `provenance = "pkarr"`.
- **`presets::N0`**: Sets default `RelayMode` (Staging if `IROH_FORCE_STAGING_RELAYS` set, else Default prod) + `PkarrPublisher::n0_dns()` + `PkarrResolver::n0_dns()`.

#### D. `RelayActor` & `ActiveRelayActor` (`iroh/src/socket/transports/relay{,/actor}.rs`)
- Constants:
  - `RELAY_INACTIVE_CLEANUP_TIME = 60s` (non-home relays shut down when idle; home relay stays alive indefinitely)
  - `PING_INTERVAL = 15s` (immediate first ping on connect, then every 15s)
  - `SEND_DATAGRAM_BATCH_SIZE = 20`
  - `CONNECT_TIMEOUT = 10s`
  - `UNDELIVERABLE_DATAGRAM_TIMEOUT = 3s` (flushes stale queued datagrams while dialing)
  - `CLOSE_TIMEOUT = 1s`
  - Reconnect backoff: exponential `10ms` min → `16s` max with jitter, unlimited retries while active/home.
- Handles `Status::SameEndpointIdConnected`, `Status::RateLimited`, `Restarting { reconnect_in, try_for }`, `EndpointGone(peer_id)`, `Ping`→`Pong`, `Pong`→`PingTracker::pong_received`.
- Tracks `HomeRelayWatch` (`RelayStatus`: `Connecting` / `Connected` / `Disconnected` + `RelayUrl`).

#### E. `RemotePathState` & `BiasedRttPathSelector` (`iroh/src/socket/`)
- **`RemotePathState`**: `MAX_NON_RELAY_PATHS = 30`, `MAX_INACTIVE_NON_RELAY_PATHS = 10`. Relay paths are never pruned. Pruning drops `Unusable` paths (keeping at least `MAX_NON_RELAY_PATHS` if ALL are unusable) and oldest `Inactive` paths beyond `10`; never prunes `Open` or `Unknown`. Wakes pending resolve waiters on empty→non-empty transition or lookup completion.
- **`BiasedRttPathSelector`**:
  - Tiers: `Primary` (`IpV4`, `IpV6`, `Custom`) always beats `Backup` (`Relay`) regardless of RTT.
  - `IPV6_RTT_ADVANTAGE = 3ms` (subtracted from IPv6 RTT).
  - `RTT_SWITCHING_MIN = 5ms` (same-tier switch only when `best_biased + 5ms <= current_biased`).
- **`TestNetwork` / `TestTransport`** (`TEST_TRANSPORT_ID = 0x20`): In-memory packet queue transport + built-in `AddressLookup` for deterministic, zero-network unit & integration testing of full `Endpoint` + QUIC + `Router` flows.

---

### 2.6 Layer 6 — `iroh::endpoint` (`Endpoint`, `Connection`, `Router`)
- **`EndpointBuilder`**:
  - `Endpoint::builder(Preset)` (`Empty`, `Minimal`, `N0`, `N0DisableRelay`)
  - `.secret_key(SecretKey)`, `.alpns(vector<bytes>)`, `.relay_mode(RelayMode)`, `.min_relay_protocol_version(ProtocolVersion)`, `.address_lookup(...)`, `.addr_filter(...)`, `.transport_config(QuicTransportConfig)`, `.hooks(...)`, `.net_report_config(...)`, `.add_custom_transport(...)`, `.bind()`.
- **`Endpoint`**:
  - `id() -> EndpointId`, `secret_key()`, `addr() -> EndpointAddr`, `online()` (resolves once home relay is connected), `connect(EndpointAddr | EndpointId, alpn) -> Connection`, `connect_with_opts(...)`, `accept() -> Incoming`, `close()`.
  - Self-connection check (`test_connect_self`), empty ALPN rejection (`test_connect_empty_alpn`), `EndpointHooks` (`before_connect`, `after_handshake`).
- **`Connection`**:
  - `remote_id() -> EndpointId`, `alpn() -> bytes`, `open_bi()`, `accept_bi()`, `open_uni()`, `accept_uni()`, `send_datagram()`, `read_datagram()`, `max_datagram_size()`, `close(error_code, reason)`, `closed()`, `rtt()`, `stats()`, `export_keying_material(label, context, out)`.
  - `SendStream`: `write()`, `write_all()`, `finish()`, `reset(error_code)`, `stopped()`.
  - `RecvStream`: `read()`, `read_exact()`, `read_to_end(max_len)`, `stop(error_code)`.
- **`Router` & `ProtocolHandler`**:
  - `Router::builder(endpoint).accept(alpn, handler).incoming_filter(fn).spawn()`, `shutdown()`.
  - `IncomingFilterOutcome`: `Accept`, `Retry` (QUIC Retry token), `Reject` (`CONNECTION_REFUSED`), `Ignore` (silent drop).

---

### 2.7 Layer 7 — `iroh::io` (Native vs. WASM Platform Adapters)
Abstract interfaces in `include/iroh/io/`:
1. **`EventLoop` / `Timer`**: `now_us()`, `schedule_after(delay, fn)`, `cancel(timer_id)`, `post(fn)`, `poll_once()` / `run()`.
2. **`HttpClient`**: `request(method, url, headers, body, on_complete(status, headers, body))` (used by `net_report` `GET /ping` and `PkarrRelayClient` `GET`/`PUT /pkarr/<z32>`).
3. **`WebSocketClient`**: `connect(wss_url, subprotocols, extra_headers, callbacks{on_open(selected_subprotocol), on_binary(bytes), on_close(code, reason), on_error(msg)})`, `send_binary(bytes)`, `close()`.

Platform implementations:
- **WASM (`src/io/wasm/`)**:
  - `WebSocketClient`: Emscripten `EM_JS` / `<emscripten/websocket.h>` wrapping browser/Node22+ `new WebSocket(url, subprotocols)` with `binaryType = "arraybuffer"`. Appends `?token=` when auth token is set.
  - `HttpClient`: Emscripten `EM_JS` wrapping `fetch(url, { method, body })` (`arrayBuffer()` response).
  - `EventLoop`: `setTimeout` / `clearTimeout` / `performance.now()` + `Date.now() * 1000` for UNIX microsecond Pkarr timestamps.
  - **Embind Browser JS API** (`src/io/wasm/bindings.cpp`): Exposes clean Promise-based JS API (`IrohEndpoint.bind({ relayMode: "staging"|"default", alpns: [...] })`, `ep.id()`, `ep.online()`, `ep.connect(peerId, alpn)`, `ep.accept()`, `conn.openBi()`, `conn.acceptBi()`, `conn.sendDatagram()`, `conn.close()`, `ep.close()`) so browser tests and web apps can drive `iroh-cpp` directly from JS!
- **Native (`src/io/native/`)**:
  - `EventLoop`: single-threaded `select`/`WSAPoll`/`poll` loop + timer min-heap (works identically on Windows Winsock2 and POSIX).
  - `HttpClient` & `WebSocketClient`: Minimal non-blocking TCP + OpenSSL TLS 1.3 client + HTTP/1.1 client & RFC 6455 WebSocket framer (client masking, binary frames, ping/pong, close, `Sec-WebSocket-Protocol`, `Authorization: Bearer`, `GET`/`PUT` with `Content-Length` & chunked decoding). Zero extra BCR socket library dependencies required!

---

## 3. Complete In-Scope Test Parity Matrix

Every in-scope Rust test from `iroh-base`, `iroh-dns`, `iroh-relay`, and `iroh` is listed below with its target C++ test file. Workers MUST port all tests in their owned layer (using `googletest` + `TestNetwork`/mock relay where Rust uses in-process test relay/Tokio) and verify both native `bazel test` and WASM execution.

### 3.1 `iroh-base` → `tests/base/` (18 tests)
- `iroh-base/src/key.rs` (6):
  1. `test_public_key_postcard` — hex `ae58ff8833241ac82d6ff7611046ed67b5072d142c588d0063e942d9a75502b6` postcard encodes to exact 32 raw bytes.
  2. `public_key_postcard` — `[0; 32]` postcard roundtrip.
  3. `public_key_json` — `[0; 32]` JSON hex roundtrip.
  4. `test_from_str` — `SecretKey` & `PublicKey` hex/base32 `FromStr` roundtrip.
  5. `test_regression_parse_endpoint_id_panic` — `"foobarbaz"` returns error without panic.
  6. `signature_postcard` — 64-byte `Signature` postcard roundtrip (no length prefix).
  *(Plus explicit `to_z32`/`from_z32` & invalid-point rejection tests.)*
- `iroh-base/src/relay_url.rs` (5):
  7. `test_relay_url_debug_display` — `"https://example.com"` displays `"https://example.com/"`.
  8. `test_relay_url_absolute` — trailing dot preservation on domain (`example.com.` vs `example.com`).
  9. `test_relay_url_path_trailing_slash` — `/prefix` → `/prefix/`, `/a/b?x=1` → `/a/b/?x=1`.
  10. `test_relay_url_deserialize_trailing_slash` — JSON & postcard roundtrip enforce trailing `/`.
  11. `test_relay_url_signature_canonical` — all 7 canonicalization vectors + 3 invalid-URL rejections (Section 2.1.B).
- `iroh-base/src/endpoint_addr.rs` (7):
  12. `test_roundtrip_new_addr_type` — `TransportAddr` postcard forward-compatible enum roundtrip.
  13. `test_custom_addr_roundtrip` — string roundtrips (`1_a1b2c3d4e5f6`, `2a_ab...`, `0_`, `deadbeef_0102`).
  14. `test_custom_addr_serde_roundtrip` — lengths `[0, 1, 29, 30, 31, 32, 255]` postcard & JSON roundtrip matching `(u64, bytes)`.
  15. `test_custom_addr_deserialize_is_canonical` — equal addresses compare equal regardless of inline/heap cutoff.
  16. `test_custom_addr_deserialize_oversized_inline` — crafted length byte `255` does not crash.
  17. `test_endpoint_addr_deserialize_arbitrary_bytes` — single-bit flips across serialized `EndpointAddr` never crash.
  18. `test_custom_addr_parse_errors` — rejects `"abc123"`, `"xyz_0102"`, `"1_ghij"`, `"1_abc"`.

### 3.2 `iroh-dns` (WASM Core) → `tests/dns/` (5 tests + Pkarr/BEP-44 unit tests)
- `iroh-dns/src/endpoint_info.rs` (5):
  1. `txt_attr_roundtrip` — `relay` + `ip` + `user-data` TXT attr roundtrip (`vpnk377obfvzlipnsfbqba7ywkkenc4xlpmovt5tsfujoa75zqia`).
  2. `signed_packet_roundtrip` — full `SignedPacket` build + Ed25519 verify + DNS decode roundtrip.
  3. `txt_attr_roundtrip_with_custom_addr` — includes BT (`id=1`) & Tor (`id=42`) `CustomAddr`.
  4. `signed_packet_roundtrip_with_custom_addr` — `SignedPacket` with IP + Relay + CustomAddr + UserData.
  5. `test_from_txt_lookup` — parses `_iroh.dgjpkxyn3zyrk3zfads5duwdgbqpkwbjxfj4yt7rezidr3fijccy.dns.iroh.link.` → EndpointId `1992d53c02cdc04566e5c0edb1ce83305cd550297953a047a445ea3264b54b18` with multiple `addr=` + `relay=` records.
- Additional Pkarr tests covering `iroh-dns/src/pkarr.rs`:
  - BEP-44 signable byte verification, tampered signature rejection, >1000B DNS rejection, `<104B` / `>1104B` rejection, monotonic `Timestamp::now()`, `more_recent_than()`, `to_relay_payload()`/`from_relay_payload()`, `UserData` 245B limit, `AddrFilter::{unfiltered, relay_only, ip_only}`.

### 3.3 `iroh-relay` (Client & Wire Protocols) → `tests/relay/` (39+ tests)
- `iroh-relay/src/http.rs` (2):
  1. `paths_join_onto_the_relay_url` — `/relay` & `/ping` join with and without path prefix.
  2. `all_is_exhaustive` — `ProtocolVersion::ALL` matches all enum variants and parses roundtrip.
- `iroh-relay/src/relay_map.rs` (1):
  3. `relay_map_extend` — `RelayMap::extend`, equality, `len`, `with_auth_token`.
- `iroh-relay/src/protos/relay.rs` (13):
  4. `test_relay_client_frames_snapshot` — exact hex byte match for `Health`, `EndpointGone`, `Ping`, `Pong`, `DatagramBatch`, `Datagram`, `Restarting`, `Status(SameEndpointIdConnected)`, `Status(RateLimited)` (Section 2.3.C).
  5. `test_client_relay_frames_snapshot` — exact hex byte match for `Ping`, `Pong`, `ClientToRelayDatagramBatch`, `ClientToRelayDatagram`.
  6. `regression_client_to_relay_undersized_datagram_rejected` — 1-byte tag-only datagram returns `InvalidFrame`.
  7. `client_to_relay_frame_size_limit` — accepts exact `MAX_PACKET_SIZE` (65536), rejects `MAX_PACKET_SIZE + 1` (`FrameTooLarge`).
  8. `v1health_rejected_in_v2` — `FrameType::Health` rejected under `V2`/`V3`.
  9. `status_rejected_in_v1` — `FrameType::Status` rejected under `V1`.
  10–16. Randomized property tests (ported as seeded deterministic fuzz/property tests in GTest): `relay_client_frame_roundtrip`, `client_relay_frame_roundtrip`, `relay_client_frame_encoded_len`, `client_relay_frame_encoded_len`, `datagrams_encoded_len`, `client_relay_frame_decode_no_panic`, `relay_client_frame_decode_no_panic` (arbitrary bytes, bit-flips, truncations).
- `iroh-relay/src/protos/handshake.rs` (17):
  17. `test_handshake_via_challenge` (v1/v2 challenge-response happy path).
  18. `test_handshake_with_auth_positive` & `test_handshake_with_auth_negative` (allow/deny authorization).
  19. `test_client_auth_roundtrip` — exact 97-byte postcard (`32 + 1 + 64`) roundtrip.
  20. `test_challenge_verification` — v1/v2 BLAKE3 `derive_key` signature verify.
  21. `test_handshake_v3_via_challenge` — canonical URL normalization (`wss://Relay.Example.com.:443` matches `https://relay.example.com/`).
  22. `test_handshake_v3_rejects_signature_for_other_relay` — cross-relay replay attack fails.
  23. `test_handshake_version_mismatch_fails` — v2 client vs v3 server and v3 client vs v2 server both fail.
  24. `test_challenge_verification_binds_url` — scheme/port/path/host differences all rejected.
  25–33. Key-material auth tests (`test_km_client_auth_roundtrip`, `test_key_material_verification`, `test_handshake_via_shared_secrets`, `test_handshake_mismatching_shared_secrets`, `test_handshake_challenge_fallback`, `test_handshake_via_shared_secret_with_auth_negative`, `test_handshake_v3_via_shared_secrets`, `test_handshake_v3_mismatching_shared_secrets`) — unit-tested on the sans-I/O state machine so even native 0-RTT wire compatibility is verified.
- `iroh-relay/src/client.rs` (3, using in-memory mock relay WS peer):
  34. `oversized_payload_does_not_disconnect_recipient` — client A sending `MAX_PACKET_SIZE + 1` is disconnected without hurting client B.
  35. `protocol_negotiation` — full negotiation matrix across `(V1/V3 client min) x (V1/V2/V3 server min) x (relay_urls present/absent)`.
  36. `rejects_downgrade_before_signing` — malicious server picking downgraded subprotocol is aborted before client signs challenge.
- `iroh-relay/src/protos/streams.rs` (3) — WS binary framing, close handling, rejecting text frames, ping/pong handling.

### 3.4 `iroh` Core Subsystems → `tests/{quic,net,endpoint,integration}/`
- **TLS & QUIC (`tests/quic/`)** — covers `iroh/src/tls/name.rs` (2) + `iroh/src/endpoint/connection.rs` (11):
  - `tls/name.rs`: `test_roundtrip`, `test_snapshot` (`[0; 32]` → `"7dl2ff6emqi2qol3l382krodedij45bn3nh479hqo14a32qpr8kg.iroh.invalid"`).
  - `connection.rs`: `test_0rtt`, `test_0rtt_non_consecutive`, `test_0rtt_after_server_restart`, `test_0rtt_handshake_completed_errs_if_handshake_never_completes`, `test_key_exchange_group_classical`, `test_key_exchange_group_post_quantum_hybrid`, `test_key_exchange_group_default_is_post_quantum_hybrid`, `test_key_exchange_group_classical_0rtt`, `test_key_exchange_group_post_quantum_hybrid_0rtt`, `test_paths_watcher`, `test_paths_wait_helpers`.
  - Plus wrong-EndpointId RPK rejection, TLS 1.2 rejection, SNI absent on wire, ALPN mismatch rejection, bi/uni streams & QUIC datagrams, `export_keying_material`.
- **Net / Routing / Discovery / Relay Actor (`tests/net/`)**:
  - `socket/biased_rtt_path_selector.rs` (5): `ipv6_wins_over_ipv4_within_bias`, `primary_wins_over_backup_regardless_of_rtt`, `same_tier_only_switches_with_significant_rtt_diff`, `no_current_path_selects_best`, `empty_paths_returns_none`.
  - `socket/remote_map/remote_state/path_state.rs` (12): all 12 `test_prune_*`, `test_insert_open_path`, `test_abandoned_path`, `empty_insert_does_not_drain_pending`, `address_lookup_finished_empty_emits_no_results`.
  - `socket/remote_map.rs` (6): pending initial send non-blocking, expiry, cancellation, bounded congestion, cleanup preserves restarted sender.
  - `address_lookup/memory.rs` (2): `test_basic`, `test_provenance`.
  - `address_lookup.rs` (12 non-DNS tests): `address_lookup_simple_shared`, `address_lookup_combined_with_empty_and_right`, `address_lookup_combined_with_empty_and_wrong`, `address_lookup_succeeds_after_other_resolver_errors`, `concurrent_connects_not_blocked_by_slow_lookup`, `pending_resolve_survives_actor_idle_timeout`, `concurrent_connects_do_not_race_on_empty_resolve`, `address_lookup_combined_wrong_only`, `address_lookup_with_wrong_existing_addr`, `address_lookup_metrics`, `concurrent_address_lookup_addr_filter`.
  - `net_report/probes.rs` (2): `test_initial_probeplan`, `test_initial_probeplan_some_protocols`.
  - `net_report/reportgen.rs` & `net_report.rs`: `test_measure_https_latency`, `test_add_report_history_set_preferred_relay`, `relay_tls_server_names`, `test_basic`.
  - `socket/transports/relay.rs` (5) & `relay/actor.rs` (11): `test_relay_datagram_queue`, `relay_recv_outputs_are_contiguous_after_drops`, `relay_recv_wakes_after_exhausting_drop_budget`, `no_preferred_relay_demotes_home_relay`, `test_active_relay_reconnect`, `test_active_relay_inactive`, `undialable_relay_actor_exits_when_inactive`, `undialable_relay_does_not_block_datagrams_to_other_relays`, `test_ping_tracker`, `test_prio_inbox_answered_during_backoff`, `test_home_relay_watch_url_guard`, `close_all_active_relays_survives_a_cancelled_task`.
  - `test_utils/test_transport.rs` (5): `test_custom_transport_only`, `test_custom_transport_local_addr`, `test_custom_transport_wins_over_relay` (+ priority ordering tests).
- **Endpoint & Router (`tests/endpoint/`)**:
  - `endpoint.rs` (relay/WASM-applicable subset, ~25 tests): `test_connect_self`, `test_connect_empty_alpn`, `endpoint_connect_close`, `endpoint_relay_connect_loop`, `endpoint_send_relay`, `endpoint_two_relay_only_no_ip`, `endpoint_relay_map_change`, `removed_relay_stops_being_home_relay`, `endpoint_bidi_send_recv`, `graceful_close`, `connect_multiple_alpn_negotiated`, `connect_multi_time`, `test_custom_relay`, `same_endpoint_id_relay`, `test_closed_endpoint_behaviour`, `test_endpoint_online_add_relay`, `test_endpoint_online_close`, `test_endpoint_relay_auth_token`, `test_endpoint_relay_protocol_incompatible`, `watch_net_report`, `metrics_smoke`.
  - `protocol.rs` (12): `test_shutdown`, `test_limiter_hook`, `test_accepting_remote_addr`, `relay_reject`, `relay_ignore`, `relay_retry_then_validated`, `test_graceful_shutdown`, `protocol_negotiation` (+ `addr_*` tests via `TestTransport`).
- **Live End-to-End Integration (`tests/integration/`)** — matching `iroh/tests/integration.rs`:
  1. `simple_endpoint_id_based_connection_transfer` (Native C++ AND WASM in **real browser** via Playwright/Chrome AND Node 22+):
     - Spawns two `iroh-cpp` `Endpoint`s configured with `presets::N0` + `RelayMode::Staging` (connecting over live `wss://use1-1.staging-relay.n0.iroh.link./relay` / `euc1-1.staging-relay.n0.iroh.link./relay` and `https://staging-dns.iroh.link/pkarr`).
     - Server waits for `online()`, publishes its Pkarr `SignedPacket`, accepts bidirectional stream on ALPN `"echo"`, echoes `"Hello, World!"`.
     - Client resolves server's `EndpointId` via `PkarrResolver`, dials via `EndpointId` only, completes full QUIC + TLS 1.3 RFC 7250 RPK mutual-auth handshake over the live n0 staging relay, exchanges `"Hello, World!"`, and gracefully closes both endpoints.
  2. Additional live production-relay smoke test (`RelayMode::Default` against `*.relay.n0.iroh.link.` + `https://dns.iroh.link/pkarr`) and optional cross-implementation `iroh-cpp` (WASM/browser) ↔ `iroh-rust` interop check if Rust is installed.
