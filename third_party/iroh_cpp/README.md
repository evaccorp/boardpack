# iroh-cpp

C++20 port of [`n0-computer/iroh`](https://github.com/n0-computer/iroh) **`v1.7.0`** (upstream commit `21eba9a79aacee3542db5ca2e820c8414e36f26f`), packaged as a self-contained Bazel Bzlmod module supporting:

- **Native C++20** (Windows MSVC, Linux, macOS)
- **Single-threaded `wasm32-emscripten`** browsers with **zero pthreads / zero `SharedArrayBuffer`** (`crossOriginIsolated = false`, no COOP/COEP headers required)
- **Live wire compatibility** with official `n0.computer` dev/hobbyist production and staging relays (`iroh-relay` v1/v2/v3 over WebSockets), Pkarr HTTPS discovery (`dns.iroh.link/pkarr` & `staging-dns.iroh.link/pkarr`), QUIC v1 (`ngtcp2` v1.27.1), and TLS 1.3 RFC 7250 Raw Public Keys with post-quantum hybrid key exchange (`X25519MLKEM768` via OpenSSL 4.1.1)

See [`docs/PORT_SPEC.md`](docs/PORT_SPEC.md) for wire specifications and test parity, and [`DEFERRED_FEATURES.md`](DEFERRED_FEATURES.md) for features intentionally outside browser/relay-only scope (direct UDP hole-punching, QAD, mDNS, captive portal checks, relay server).

---

## Architecture & Module DAG

All core layers are strictly sans-I/O or single-threaded cooperative over `//src/io:io_interface`, compiling identically on native platforms and `wasm32-emscripten`:

```text
Layer 1: //src/base:iroh_base                    Ed25519 keys, EndpointId, RelayUrl, EndpointAddr, varint, postcard
Layer 2: //src/dns:iroh_dns                      DNS wire TXT codec, Pkarr BEP-44 SignedPacket, EndpointInfo, AddrFilter
Layer 3: //src/relay:iroh_relay                  iroh-relay v1/v2/v3 handshake (BLAKE3), framing, RelayMap, KeyCache, PingTracker
Layer 4: //src/quic:iroh_quic                    ngtcp2 QUIC v1 + OpenSSL 4.1.1 TLS 1.3 RFC 7250 RPK, 0-RTT, Retry, MappedAddrs
Layer 5: //src/net/discovery:iroh_net_discovery  AddressLookupServices, MemoryLookup, PkarrPublisher, PkarrResolver, n0 defaults
         //src/net/routing:iroh_net_routing      BiasedRttPathSelector, RemotePathState, RemoteMap, TestNetwork / TestTransport
         //src/net/net_report:iroh_net_net_report HTTPS /ping latency prober, 5-min ReportHistory with 2/3 hysteresis
         //src/net/relay_transport:iroh_net_relay_transport  ActiveRelayActor, RelayActor, RelayTransport, HomeRelayWatch
Layer 6: //src/endpoint:iroh_endpoint            Endpoint, EndpointBuilder, Connection, Incoming, SendStream, RecvStream, Hooks
         //src/protocol:iroh_protocol            Router, RouterBuilder, ProtocolHandler, IncomingFilterOutcome
Layer 7: //src/io:io_interface                   Abstract EventLoop, HttpClient, WebSocketClient, MockEventLoop
         //src/io:io                             Platform-selected //src/io/native:io_native (Winsock/POSIX+OpenSSL) or //src/io/wasm:io_wasm (Emscripten)
SDK:     //src/wasm:iroh_wasm                    Single-threaded browser WASM bundle + Promise JS wrapper (src/wasm/iroh_browser.mjs)
Umbrella: //:iroh_core                           Full stack + io_interface (no concrete OS/WASM I/O)
          //:iroh                                Full stack + platform-selected //src/io:io
```

---

## Using `iroh-cpp` as a Bazel Bzlmod Subproject

`iroh-cpp` uses a self-contained Bzlmod extension (`//bazel:deps.bzl`) for `ngtcp2` and 32-bit `wasm32-emscripten` OpenSSL 4.1.1—downstream consumers need **zero root overrides** for OpenSSL, `ngtcp2`, `blake3`, or `emsdk`.

### `MODULE.bazel`

```starlark
module(name = "my_app", version = "0.1.0")

bazel_dep(name = "rules_cc", version = "0.2.31")
bazel_dep(name = "iroh_cpp", version = "1.7.0")

# During local development (or point via git_override / registry):
local_path_override(
    module_name = "iroh_cpp",
    path = "../iroh-cpp",
)
```

### `BUILD.bazel`

```starlark
load("@rules_cc//cc:defs.bzl", "cc_binary")
load("@iroh_cpp//bazel:cc_defs.bzl", "iroh_wasm_binary")

# Native C++20 binary using the full stack + platform I/O adapter:
cc_binary(
    name = "my_iroh_app",
    srcs = ["main.cc"],
    deps = ["@iroh_cpp//:iroh"],  # or "@iroh_cpp//:iroh_core" for custom/mock I/O
)

# Optional: compile your own single-threaded browser WASM binary:
cc_binary(
    name = "my_wasm_app_cc",
    srcs = ["wasm_main.cc"],
    deps = ["@iroh_cpp//:iroh"],
)

iroh_wasm_binary(
    name = "my_wasm_app",
    cc_target = ":my_wasm_app_cc",
    outputs = ["my_wasm_app.js", "my_wasm_app.wasm"],
)
```

Prebuilt browser SDK bundle is also exported at `@iroh_cpp//src/wasm:iroh_wasm`.

### Windows Setup (Visual Studio 2026 BuildTools)

Bazel 9.4.0 is pinned via `.bazelversion`. On Windows machines with Visual Studio BuildTools (especially VS 18 / 2026), put your machine-local MSVC path in a gitignored `.bazelrc.user` in your workspace root:

```text
startup --windows_enable_symlinks
common --action_env=BAZEL_VC=C:/Program Files (x86)/Microsoft Visual Studio/18/BuildTools/VC
```

---

## Minimal Examples

### Native C++20 (`#include "iroh/iroh.hpp"`)

```cpp
#include "iroh/iroh.hpp"

#include <iostream>
#include <memory>

int main() {
    using namespace iroh;

    io::NativeEventLoop loop;
    io::NativeHttpClient http(&loop);
    io::NativeWebSocketClient ws(&loop);

    // Preset::N0 wires official n0.computer relays + Pkarr publish/resolve.
    // Use RelayMode::staging() to target *.staging-relay.n0.iroh.link. + staging-dns.iroh.link.
    auto ep = endpoint::Endpoint::builder(endpoint::Preset::N0)
                  .relay_mode(endpoint::RelayMode::default_mode())
                  .bind(loop, http, ws)
                  .value();

    auto echo = protocol::make_protocol_handler([](endpoint::Connection conn) {
        conn.accept_bi([conn](auto bi_res) mutable {
            if (bi_res.is_err()) return;
            auto [send, recv] = std::move(bi_res.value());
            recv.read_to_end(65536, [conn, send = std::move(send)](auto data_res) mutable {
                if (data_res.is_err()) return;
                send.write_all(std::move(data_res.value()), [conn, send](auto w_res) mutable {
                    if (w_res.is_ok()) (void)send.finish();
                });
            });
        });
    });

    auto router = protocol::Router::builder(ep)
                      .accept("/my/echo/1", std::move(echo))
                      .spawn();

    ep.online([&]() {
        std::cout << "Endpoint online: " << ep.id().to_string() << "\n";
        if (auto st = ep.home_relay_status()) {
            std::cout << "Home relay: " << st->url.as_str() << "\n";
        }
    });

    loop.run();
    return 0;
}
```

### Browser WASM (`src/wasm/iroh_browser.mjs`, `crossOriginIsolated = false`)

```js
import { loadIrohWasm } from "./iroh_browser.mjs";

const { IrohEndpoint } = await loadIrohWasm("./iroh_wasm.js");

// Server endpoint on official n0.computer relays + Pkarr (use "default" for prod or "staging" for staging):
const server = await IrohEndpoint.bind({
  relayMode: "default",
  enablePkarr: true,
  pkarrMode: "auto",
  alpns: ["my/echo/1"],
});
await server.online();
await server.waitPublished();

const serverLoop = (async () => {
  const conn = await server.accept();
  const bi = await conn.acceptBi();
  const data = await bi.readToEnd(64 * 1024);
  await bi.write(data);
  bi.finish();
})();

// Client dials by EndpointId ONLY (resolved via Pkarr over HTTPS, QUIC+RPK over WSS relay):
const client = await IrohEndpoint.bind({
  relayMode: "default",
  enablePkarr: true,
  pkarrMode: "auto",
});
await client.online();

const conn = await client.connect(server.id(), "my/echo/1");
console.log("Connected:", conn.remoteId(), conn.tlsVersion(), conn.negotiatedGroup());

const bi = await conn.openBi();
await bi.write("Hello from browser WASM!");
bi.finish();
const echoed = new TextDecoder().decode(await bi.readToEnd(64 * 1024));
console.log("Echoed:", echoed);

await conn.close(0, "done");
await serverLoop;
await client.close();
await server.close();
```

---

## Build & Test Commands

Run all commands from `iroh-cpp/` (ensure `bazel` 9.4.0 is on `PATH`).

### 1. Native Unit & Integration Tests (Offline, Deterministic)

```bash
bazel test //tests/base/... //tests/dns/... //tests/relay/... //tests/quic/... \
           //tests/net/... //tests/endpoint/... //tests/protocol/... \
           //tests/io:io_unit_test //smoke:quic_rpk_smoke_test
```

Build the public umbrella targets:

```bash
bazel build //:iroh //:iroh_core
```

### 2. Live `n0.computer` Staging & Production Relay + Pkarr Tests (Native)

Requires outbound HTTPS/WSS TCP port 443 access to `*.relay.n0.iroh.link`, `*.staging-relay.n0.iroh.link`, `dns.iroh.link`, and `staging-dns.iroh.link`:

```bash
bazel test //tests/io:live_n0_io_smoke_test //tests/integration:live_n0_relay_test --test_output=all --nocache_test_results
```

### 3. Single-Threaded `wasm32-emscripten` Builds

Use a dedicated `--output_base` when building `--config=wasm` alongside native builds so Bazel preserves both analysis caches without thrashing:

```bash
bazel --output_base="$HOME/.cache/iroh-bazel-wasm" \
      build --experimental_convenience_symlinks=ignore --config=wasm \
      //:iroh_core //:iroh //src/wasm:iroh_wasm \
      //smoke:quic_rpk_smoke_wasm //tests/base:base_wasm_smoke //tests/io:wasm_io_smoke_wasm
```

### 4. Real Chrome Browser WASM E2E Suite (`tests/browser/`)

Runs real headless Chrome against local HTTP (asserting `crossOriginIsolated === false`) covering QUIC RPK smoke, WASM I/O live `/ping` + WSS `ServerChallenge`, and browser-to-browser `EndpointId`-only connections over live `n0.computer` staging and production relays:

```bash
cd tests/browser
npm install
npm test
```

(Optional Native C++ ↔ Chrome WASM live relay interop: `node run_browser_tests.mjs --with-native-peer`.)

### 5. External Bazel Subproject Consumer E2E (`tests/subproject_e2e/`)

Verifies that an independent Bazel module can depend on `iroh_cpp` via `bazel_dep` with zero root dependency overrides:

```bash
cd tests/subproject_e2e
bazel test //:consumer_test --test_output=all
bazel build //:consumer_wasm
```
