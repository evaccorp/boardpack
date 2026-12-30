#ifndef IROH_IO_WEBSOCKET_HPP
#define IROH_IO_WEBSOCKET_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/io/http_client.hpp"

namespace iroh::io {

struct WsConnectOptions {
  std::string url;
  std::vector<std::string> subprotocols;
  std::vector<HttpHeader> extra_headers;
  // Optional bearer token:
  //   - Native: sent as `Authorization: Bearer <auth_token>` header
  //   - WASM:   appended as `?token=<percent_encoded>` query parameter
  std::string auth_token;
  int64_t timeout_ms = 10'000;
  size_t max_message_size = 1024 * 1024;  // 1 MiB (matches iroh-relay)
  // Test-only escape hatch for self-signed loopback servers. Never set in production.
  bool insecure_skip_verify = false;
  // If true, reject loopback/private/link-local/reserved IP literals,
  // localhost/*.localhost hostnames, and DNS resolutions containing disallowed
  // peer IPs (SSRF protection for untrusted peer relays).
  bool block_private_ips = false;
};

struct WsCallbacks {
  std::function<void(std::string_view selected_subprotocol)> on_open;
  std::function<void(std::span<const uint8_t> payload)> on_binary;
  std::function<void(std::string_view text)> on_text;
  std::function<void(uint16_t code, std::string_view reason)> on_close;
  std::function<void(std::string_view error)> on_error;
};

class WebSocketConnection {
 public:
  virtual ~WebSocketConnection() = default;

  virtual bool send_binary(std::span<const uint8_t> data) = 0;
  virtual void close(uint16_t code = 1000, std::string_view reason = {}) = 0;
  virtual bool is_open() const = 0;
};

class WebSocketClient {
 public:
  virtual ~WebSocketClient() = default;

  virtual std::shared_ptr<WebSocketConnection> connect(
      WsConnectOptions options, WsCallbacks callbacks) = 0;
};

}  // namespace iroh::io

#endif  // IROH_IO_WEBSOCKET_HPP
