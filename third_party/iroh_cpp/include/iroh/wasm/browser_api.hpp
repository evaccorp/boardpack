#ifndef IROH_WASM_BROWSER_API_HPP
#define IROH_WASM_BROWSER_API_HPP

#include <cstdint>

#ifdef __cplusplus
extern "C" {
#endif

// C ABI exposed by //src/wasm:iroh_wasm and consumed by src/wasm/iroh_browser.mjs.
// All async operations resolve/reject JS Promises registered in
// globalThis.__irohWasmPromises via promise_id.

// Creates & binds a new IrohEndpoint from a JSON config string:
//   {
//     "relayMode": "staging" | "default" | "disabled" | "custom",
//     "customRelayUrls": ["https://..."],
//     "alpns": ["iroh/echo"],
//     "enablePkarr": true,
//     "pkarrMode": "auto" | "staging" | "prod" | "none"
//   }
// Returns handle (> 0) on success, or 0 on error (error stored in last_error).
uint32_t iroh_wasm_endpoint_bind(const char* config_json);

const char* iroh_wasm_last_error();

// Synchronous endpoint accessors (returned strings are valid until next call).
const char* iroh_wasm_endpoint_id(uint32_t ep_id);
const char* iroh_wasm_endpoint_addr_json(uint32_t ep_id);
const char* iroh_wasm_endpoint_home_relay(uint32_t ep_id);
int iroh_wasm_endpoint_is_online(uint32_t ep_id);
uint32_t iroh_wasm_endpoint_pkarr_publish_count(uint32_t ep_id);

// Async endpoint operations (resolve/reject JS promise_id).
void iroh_wasm_endpoint_online(uint32_t ep_id, uint32_t promise_id);
void iroh_wasm_endpoint_connect(uint32_t ep_id, const char* peer_id_or_addr,
                                const char* alpn, uint32_t promise_id);
void iroh_wasm_endpoint_accept(uint32_t ep_id, uint32_t promise_id);
void iroh_wasm_endpoint_close(uint32_t ep_id, uint32_t promise_id);
void iroh_wasm_endpoint_destroy(uint32_t ep_id);

// Connection accessors & operations.
const char* iroh_wasm_conn_remote_id(uint32_t conn_id);
const char* iroh_wasm_conn_alpn(uint32_t conn_id);
const char* iroh_wasm_conn_tls_version(uint32_t conn_id);
const char* iroh_wasm_conn_negotiated_group(uint32_t conn_id);
const char* iroh_wasm_conn_cipher_name(uint32_t conn_id);
int iroh_wasm_conn_is_0rtt_accepted(uint32_t conn_id);
uint32_t iroh_wasm_conn_open_bi(uint32_t conn_id);
void iroh_wasm_conn_accept_bi(uint32_t conn_id, uint32_t promise_id);
int iroh_wasm_conn_send_datagram(uint32_t conn_id, const uint8_t* ptr, int len);
void iroh_wasm_conn_read_datagram(uint32_t conn_id, uint32_t promise_id);
void iroh_wasm_conn_close(uint32_t conn_id, uint32_t app_code,
                          const char* reason);
void iroh_wasm_conn_destroy(uint32_t conn_id);

// Bidirectional stream operations.
void iroh_wasm_bistream_write_all(uint32_t stream_id, const uint8_t* ptr,
                                  int len, uint32_t promise_id);
int iroh_wasm_bistream_finish(uint32_t stream_id);
void iroh_wasm_bistream_read_to_end(uint32_t stream_id, uint32_t max_bytes,
                                    uint32_t promise_id);
void iroh_wasm_bistream_destroy(uint32_t stream_id);

#ifdef __cplusplus
}
#endif

#endif  // IROH_WASM_BROWSER_API_HPP
