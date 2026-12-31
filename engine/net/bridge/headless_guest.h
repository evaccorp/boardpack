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
#include "engine/net/bridge/turn_clock.h"
#include "engine/net/bridge_rules/bridge_rules.h"
#include "iroh/iroh.hpp"

namespace bp::bridge {

// Mode 2: Direct Headless Guest Mode (`--join <bp1_...>` or `--peer ...`).
// Connects directly to a `/boardpack/match/1` Host room via iroh QUIC as
// `seatType: "native_bot"`, maintains authoritative local board/hash/legalMoves
// via `GameRulesEngine`, strictly respects `matchStarted` + `MATCH_START`,
// runs `ProtocolAdapter::Think` asynchronously on `EngineWorker`, and enforces
// strict failure semantics (zero silent `legalMoves[0]` fallback).
class HeadlessGuestRunner
    : public std::enable_shared_from_this<HeadlessGuestRunner> {
 public:
  struct Options {
    MatchInviteTicket ticket;
    std::string bot_name = "BoardPack Bridge Bot";
    bool auto_rematch = false;
    bool auto_reconnect = true;
    int64_t hello_timeout_ms = kClientHelloTimeoutMs;

    // Optional in-memory TestNetwork hook for deterministic offline tests.
    std::shared_ptr<iroh::net::TestNetwork> test_network;

    // Optional observability callbacks for CLI and unit/integration tests.
    std::function<void(const nlohmann::json& end_msg)> on_match_end;
    std::function<void(const std::string& code, const std::string& msg)>
        on_engine_error;
    std::function<void(bool ok, const std::string& reason)> on_stopped;
  };

  HeadlessGuestRunner(iroh::io::NativeEventLoop& loop,
                      iroh::io::HttpClient& http,
                      iroh::io::WebSocketClient& ws,
                      EngineWorker& worker,
                      Options opts);
  ~HeadlessGuestRunner();

  bool Start(std::string& err_out);
  void Stop(bool ok = true, std::string reason = {});

  bool is_stopped() const noexcept { return stopped_; }
  bool match_started() const noexcept { return match_started_; }
  bool match_ended() const noexcept { return match_ended_; }
  int assigned_seat() const noexcept { return assigned_seat_; }
  uint64_t match_id() const noexcept { return match_id_; }
  int current_ply() const noexcept {
    return rules_ ? rules_->Status().ply : 0;
  }
  size_t moves_sent_count() const noexcept { return moves_sent_count_; }
  const std::string& session_token() const noexcept { return session_token_; }
  const std::vector<nlohmann::json>& match_chat() const noexcept {
    return match_chat_;
  }
  const std::vector<nlohmann::json>& spectator_chat() const noexcept {
    return spectator_chat_;
  }

  // Sends a chat or rematch offer message on the Guest connection.
  bool SendChat(std::string_view channel, std::string_view text);
  bool SendRematchOffer(bool swap_sides = false);

 private:
  struct PendingMove {
    uint64_t match_id = 0;
    uint64_t state_epoch = 0;
    int pre_ply = 0;
    int post_ply = 0;
    int32_t move_id = 0;
    std::vector<int32_t> pre_history_ids;
  };

  void DialHost(uint64_t gen);
  void StartStreamHandshake(uint64_t gen, iroh::endpoint::Connection conn,
                            iroh::endpoint::SendStream send,
                            iroh::endpoint::RecvStream recv);
  void ReadNextHeader(uint64_t gen);
  void ReadBody(uint64_t gen, uint32_t len);
  void HandleFrame(uint64_t gen, const nlohmann::json& msg);
  bool ApplySnapshot(const nlohmann::json& snap, bool is_initial_or_reconnect,
                     std::string& err_out);
  void MaybePlayTurn();
  void CancelInFlightThink();
  void RequestSnapshot();
  void SendFrame(const nlohmann::json& msg);
  void HandleDisconnect(uint64_t gen, std::string_view reason);
  void ScheduleReconnect();
  static void MergeChatEntries(std::vector<nlohmann::json>& dst,
                               const nlohmann::json& arr,
                               bool force_revealed = false);
  std::vector<int32_t> CurrentHistoryIds() const;
  EngineConfig MakeCurrentEngineConfig() const;

  iroh::io::NativeEventLoop& loop_;
  iroh::io::HttpClient& http_;
  iroh::io::WebSocketClient& ws_;
  EngineWorker& worker_;
  Options opts_;

  std::unique_ptr<GameRulesEngine> rules_;
  TurnClockAuthority clocks_;

  iroh::endpoint::Endpoint endpoint_;
  iroh::base::EndpointId target_id_;
  std::optional<iroh::base::RelayUrl> validated_relay_;

  uint64_t conn_gen_ = 0;
  iroh::endpoint::Connection conn_;
  iroh::endpoint::SendStream send_;
  iroh::endpoint::RecvStream recv_;
  iroh::io::TimerId hello_timer_ = iroh::io::kInvalidTimerId;
  iroh::io::TimerId reconnect_timer_ = iroh::io::kInvalidTimerId;

  bool welcomed_ = false;
  bool has_snapshot_ = false;
  bool snapshot_req_in_flight_ = false;
  bool match_started_ = false;
  bool match_ended_ = false;
  bool superseded_ = false;
  bool room_closed_by_host_ = false;
  bool stopped_ = false;

  uint64_t match_id_ = 1;
  uint64_t state_epoch_ = 0;
  int assigned_seat_ = 0;
  std::string go_rules_;
  std::string session_token_;
  int reconnect_attempts_ = 0;

  bool active_think_in_flight_ = false;
  bool engine_halted_on_error_ = false;
  uint64_t next_req_id_ = 1;
  std::optional<PendingMove> pending_move_;
  size_t moves_sent_count_ = 0;
  std::vector<nlohmann::json> match_chat_;
  std::vector<nlohmann::json> spectator_chat_;

  size_t pending_write_ops_ = 0;
  size_t pending_write_bytes_ = 0;
};

}  // namespace bp::bridge
