#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "engine/net/bridge/bridge_tokens.h"
#include "engine/net/bridge/engine_worker.h"
#include "engine/net/bridge/ws_server.h"
#include "engine/net/bridge_protocols/protocol_adapter.h"
#include "engine/net/bridge_rules/bridge_rules.h"
#include "iroh/iroh.hpp"

namespace bp::bridge {

// Transport-agnostic session state machine implementing the identical Browser <->
// Bridge JSON session protocol across BOTH Local WebSocket (`ws://127.0.0.1`)
// text frames AND Encrypted iroh QUIC (`uint32be`-framed JSON):
//
// Inbound:  BRIDGE_INIT, BRIDGE_THINK, BRIDGE_SYNC, BRIDGE_CANCEL,
//           BRIDGE_GAME_OVER, BRIDGE_ERROR, BRIDGE_PING
// Outbound: BRIDGE_MOVE, BRIDGE_RESIGN, BRIDGE_ERROR, BRIDGE_PONG
//
// STRICT FAILURE POLICY ONLY: NEVER falls back to `legalMoves[0]`. Any engine
// crash, timeout, protocol syntax error, or illegal move produces `BRIDGE_ERROR`.
class BrowserBridgeSessionCore {
 public:
  using SendFn = std::function<void(const nlohmann::json&)>;

  BrowserBridgeSessionCore(std::string game_id, std::string default_go_rules,
                           EngineWorker& worker, SendFn send_fn);

  // Called when BRIDGE_AUTH (WS) or BRIDGE_WELCOME (iroh) establishes or
  // re-establishes the paired transport channel.
  bool OnSessionConnected(const nlohmann::json& handshake_msg,
                          std::string& err_out);

  // Cancels any active think when the transport channel drops.
  void OnSessionDisconnected();

  // Processes a session message from the paired browser.
  void HandleMessage(const nlohmann::json& msg);

  int side() const noexcept { return side_; }
  const std::string& role() const noexcept { return role_; }
  const std::string& go_rules() const noexcept { return go_rules_; }

 private:
  bool ExtractHistoryIds(const nlohmann::json& arr,
                         std::vector<int32_t>& out_ids) const;
  EngineConfig MakeCurrentEngineConfig() const;

  std::string game_id_;
  std::string go_rules_;
  std::string role_ = "guest";
  int side_ = 1;
  uint64_t match_id_ = 1;
  uint64_t next_synth_req_id_ = 1;

  std::unique_ptr<GameRulesEngine> rules_;
  EngineWorker& worker_;
  SendFn send_fn_;

  bool has_active_req_ = false;
  nlohmann::json active_raw_req_id_;
  uint64_t active_worker_think_id_ = 0;
};

// Mode 1A: Browser-Paired Local WebSocket Server (`127.0.0.1` ONLY).
// Supports both `--pair bplocal1_...` (browser-first) and `--listen` (bridge-first).
class LocalWsPairedRunner {
 public:
  struct Options {
    std::string game_id;
    uint16_t port = 0;        // 0 = OS ephemeral port (used by --listen)
    std::string token_hex;    // empty = auto-generate 32-hex CSPRNG secret
    std::string go_rules;     // "chinese"/"japanese" for Go, "" otherwise
    bool print_pairing_info = true;
    int64_t auth_timeout_ms = 5000;
  };

  LocalWsPairedRunner(iroh::io::NativeEventLoop& loop, EngineWorker& worker,
                      Options opts);
  ~LocalWsPairedRunner();

  LocalWsPairedRunner(const LocalWsPairedRunner&) = delete;
  LocalWsPairedRunner& operator=(const LocalWsPairedRunner&) = delete;

  bool Start(std::string& err_out);
  void Stop();

  uint16_t bound_port() const noexcept { return ws_.bound_port(); }
  const std::string& token_hex() const noexcept { return token_hex_; }
  const std::string& bplocal_token() const noexcept { return bplocal_token_; }
  const std::string& ws_url() const noexcept { return ws_url_; }
  bool has_authenticated_client() const noexcept {
    return authed_conn_id_ != 0;
  }

 private:
  void OnWsOpen(LoopbackWsServer::ConnId conn_id);
  void OnWsText(LoopbackWsServer::ConnId conn_id, std::string_view text);
  void OnWsClose(LoopbackWsServer::ConnId conn_id);
  void SendSessionFrame(const nlohmann::json& msg);

  EngineWorker& worker_;
  Options opts_;
  std::string token_hex_;
  std::string bplocal_token_;
  std::string ws_url_;

  LoopbackWsServer ws_;
  LoopbackWsServer::ConnId authed_conn_id_ = 0;
  BrowserBridgeSessionCore session_;
};

// Mode 1B: Browser-Paired Encrypted iroh QUIC Client (`--pair bpbot1_...`).
// Dials the Browser's iroh endpoint on `/boardpack/match/1`, authenticates via
// `BRIDGE_HELLO` -> `BRIDGE_WELCOME`, runs `BrowserBridgeSessionCore`, and
// auto-reconnects if the QUIC stream drops while the session is live.
class IrohPairedRunner : public std::enable_shared_from_this<IrohPairedRunner> {
 public:
  struct Options {
    IrohBridgeToken token;
    std::string default_go_rules;
    bool auto_reconnect = true;
    int64_t welcome_timeout_ms = 10000;
    // Optional in-memory TestNetwork hook for deterministic offline unit tests.
    std::shared_ptr<iroh::net::TestNetwork> test_network;
    std::function<void(bool ok, const std::string& reason)> on_terminal;
  };

  IrohPairedRunner(iroh::io::NativeEventLoop& loop,
                   iroh::io::HttpClient& http,
                   iroh::io::WebSocketClient& ws,
                   EngineWorker& worker,
                   Options opts);
  ~IrohPairedRunner();

  bool Start(std::string& err_out);
  void Stop();

  bool is_connected() const noexcept { return welcomed_ && !stopped_; }

 private:
  void DialBrowser(uint64_t gen);
  void StartStreamHandshake(uint64_t gen, iroh::endpoint::Connection conn,
                            iroh::endpoint::SendStream send,
                            iroh::endpoint::RecvStream recv);
  void ReadNextHeader(uint64_t gen);
  void ReadBody(uint64_t gen, uint32_t len);
  void HandleInboundFrame(uint64_t gen, const nlohmann::json& msg);
  void SendQuicFrame(const nlohmann::json& msg);
  void HandleStreamDrop(uint64_t gen, std::string_view reason);
  void ScheduleReconnect();
  void FailFatal(const std::string& reason);

  iroh::io::NativeEventLoop& loop_;
  iroh::io::HttpClient& http_;
  iroh::io::WebSocketClient& ws_;
  EngineWorker& worker_;
  Options opts_;

  iroh::endpoint::Endpoint endpoint_;
  iroh::base::EndpointId target_id_;
  std::optional<iroh::base::RelayUrl> validated_relay_;

  uint64_t conn_gen_ = 0;
  iroh::endpoint::Connection conn_;
  iroh::endpoint::SendStream send_;
  iroh::endpoint::RecvStream recv_;
  iroh::io::TimerId welcome_timer_ = iroh::io::kInvalidTimerId;
  iroh::io::TimerId reconnect_timer_ = iroh::io::kInvalidTimerId;

  bool welcomed_ = false;
  bool stopped_ = false;
  int reconnect_attempts_ = 0;
  size_t pending_write_ops_ = 0;
  size_t pending_write_bytes_ = 0;

  BrowserBridgeSessionCore session_;
};

}  // namespace bp::bridge
