#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "iroh/io/native.hpp"

namespace bp::bridge {

// Minimal non-blocking RFC 6455 WebSocket server bound strictly to 127.0.0.1
// (`INADDR_LOOPBACK`) and driven directly on `iroh::io::NativeEventLoop`.
//
// Security invariants:
// 1. Listening socket binds ONLY IPv4 127.0.0.1 (never 0.0.0.0 / INADDR_ANY)
//    and rejects accepted peers outside 127.0.0.0/8.
// 2. HTTP/1.1 Upgrade requires `Host` header whose host part is strictly
//    `127.0.0.1` or `localhost` (defeating DNS-rebinding attacks).
// 3. Every client connection has a strict 5,000 ms deadline from TCP accept to
//    both complete HTTP Upgrade AND call `MarkAuthenticated(conn_id)` after
//    validating `BRIDGE_AUTH` with constant-time token comparison.
// 4. Client-to-server WebSocket frames MUST be masked per RFC 6455 §5.1;
//    unmasked client frames are rejected immediately with Close 1002.
class LoopbackWsServer {
 public:
  using ConnId = uint64_t;

  struct Callbacks {
    std::function<void(ConnId)> on_open;
    std::function<void(ConnId, std::string_view)> on_text_message;
    std::function<void(ConnId)> on_close;
  };

  LoopbackWsServer(iroh::io::NativeEventLoop& loop, Callbacks callbacks,
                   int64_t auth_timeout_ms = 5000);
  ~LoopbackWsServer();

  LoopbackWsServer(const LoopbackWsServer&) = delete;
  LoopbackWsServer& operator=(const LoopbackWsServer&) = delete;

  // Binds strictly to 127.0.0.1:`port` (`port == 0` selects an OS ephemeral
  // port retrievable via `bound_port()`).
  bool Start(uint16_t port, std::string& err_out);

  // Stops listening and closes all client sockets immediately.
  void Stop();

  uint16_t bound_port() const noexcept { return bound_port_; }
  bool is_running() const noexcept {
    return listen_fd_ != iroh::io::kInvalidSocketFd;
  }

  // Cancels the 5-second unauthenticated deadline once BRIDGE_AUTH succeeds.
  void MarkAuthenticated(ConnId conn_id);

  bool IsConnected(ConnId conn_id) const;

  // Sends an unmasked RFC 6455 UTF-8 text frame to `conn_id`.
  bool SendText(ConnId conn_id, std::string_view utf8_text);

  // Sends an RFC 6455 Close frame (if upgraded) and closes the connection.
  void CloseConn(ConnId conn_id, uint16_t close_code = 1000,
                 std::string_view reason = {});

  // Pure helper exposed for unit tests: encodes an unmasked server->client
  // RFC 6455 frame.
  static std::vector<uint8_t> EncodeServerFrame(
      uint8_t opcode, std::span<const uint8_t> payload, bool fin = true);

  // Pure helper exposed for unit tests: validates HTTP Upgrade `Host` header
  // is strictly `127.0.0.1` or `localhost` (with optional valid `:port`).
  static bool IsLoopbackHostHeader(std::string_view host_value);

 private:
  struct ClientState;

  void OnAcceptReady();
  void OnClientEvents(ConnId conn_id, uint32_t revents);
  bool PumpClientRead(ClientState& client);
  bool PumpClientHttpUpgrade(ClientState& client);
  bool PumpClientWsFrames(ClientState& client);
  void QueueRawBytes(ClientState& client, std::vector<uint8_t> bytes);
  void FlushClientWrites(ClientState& client);
  void DestroyClient(ConnId conn_id, bool notify_close);

  iroh::io::NativeEventLoop& loop_;
  Callbacks callbacks_;
  int64_t auth_timeout_ms_ = 5000;
  iroh::io::SocketFd listen_fd_ = iroh::io::kInvalidSocketFd;
  uint16_t bound_port_ = 0;
  ConnId next_conn_id_ = 1;
  std::unordered_map<ConnId, std::shared_ptr<ClientState>> clients_;
};

}  // namespace bp::bridge
