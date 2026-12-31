#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "engine/net/bridge/bridge_tokens.h"
#include "engine/net/bridge/engine_worker.h"
#include "engine/net/bridge/turn_clock.h"
#include "engine/net/bridge_rules/bridge_rules.h"
#include "iroh/iroh.hpp"
#include "iroh/net/discovery/pkarr_lookup.hpp"

namespace bp::bridge {

// Mode 3: Direct Headless Host Mode (`--host --game <id> ...`).
// Full C++20 authoritative `/boardpack/match/1` room host parity with
// `MatchRoomHost` in `boardpack_online.js`:
// - Binds iroh QUIC endpoint on `/boardpack/match/1`, prints `bp1_...` and
//   `#join=bp1_...` to stdout
// - Concurrent `PROBE` -> `ROOM_STATUS` and `HELLO` for Guest + up to 16
//   Spectators (configurable up to 100)
// - Enforces `allowAiSeats`, `sessionToken` reconnect + `4005 ERR_SESSION_SUPERSEDED`,
//   4-byte `uint32be` framing bounds (`2..65536`), rate limits (>45 frames/5s),
//   spectator backpressure drop (`4007 ERR_SLOW_SPECTATOR`)
// - `MATCH_START` (auto-starts on guest join by default, or waits when
//   `wait_start == true` until `StartMatch()` is called)
// - Authoritative move validation via `GameRulesEngine`, drift-bank turn clocks
//   (`TurnClockAuthority`), Othello `-1` auto-pass, Fair Play spectator chat
//   isolation + `SPECTATOR_CHAT_UNLOCK`, and drives the Host seat via
//   `EngineWorker` with strict zero-fallback failure semantics.
class HeadlessHostRunner
    : public std::enable_shared_from_this<HeadlessHostRunner> {
 public:
  struct Options {
    std::string game_id;
    int host_seat = 1;  // 1 or 2
    std::string host_seat_type = "native_bot";
    std::string host_name = "BoardPack Host Bot";
    ClockConfig clock_cfg;
    std::string go_rules;         // "chinese"/"japanese" for Go, "" otherwise
    std::string policy = "fair";  // "fair" or "open"
    std::string relay_spec = "auto";
    bool enable_pkarr = true;
    bool allow_spectators = true;
    int max_spectators = kDefaultMaxSpectators;
    bool allow_ai_seats = true;
    bool wait_start = false;
    bool auto_rematch = false;
    bool exit_on_match_end = false;
    bool print_ticket = true;

    // Optional in-memory TestNetwork hook for deterministic offline tests.
    std::shared_ptr<iroh::net::TestNetwork> test_network;

    // Optional observability callbacks for CLI and unit/integration tests.
    std::function<void(const std::string& ticket)> on_ready;
    std::function<void(const nlohmann::json& end_msg)> on_match_end;
    std::function<void(const std::string& code, const std::string& msg)>
        on_engine_error;
    std::function<void()> on_stopped;
  };

  HeadlessHostRunner(iroh::io::NativeEventLoop& loop,
                     iroh::io::HttpClient& http,
                     iroh::io::WebSocketClient& ws,
                     EngineWorker& worker,
                     Options opts);
  ~HeadlessHostRunner();

  bool Start(std::string& err_out);
  void Stop(bool notify_closed = false);

  // Explicitly starts the match and broadcasts `MATCH_START` when started with
  // `wait_start == true`.
  bool StartMatch();

  // Applies an authoritative mutual takeback to `target_ply` (used by tests to
  // verify `TAKEBACK_APPLIED` handling across peers).
  bool ApplyAuthoritativeTakeback(int target_ply);

  const std::string& ticket() const noexcept { return ticket_; }
  std::string endpoint_id_hex() const;
  bool is_stopped() const noexcept { return closed_; }
  bool match_started() const noexcept { return match_started_; }
  bool match_ended() const noexcept { return match_ended_; }
  uint64_t match_id() const noexcept { return match_id_; }
  int host_seat() const noexcept { return host_seat_; }
  int guest_seat() const noexcept { return guest_seat_; }
  int current_ply() const noexcept {
    return rules_ ? rules_->Status().ply : 0;
  }
  size_t spectator_count() const noexcept { return spectators_.size(); }
  bool has_connected_guest() const noexcept { return guest_peer_ != nullptr; }
  bool both_seats_are_bots() const noexcept { return BothSeatsAreBots(); }

 private:
  struct PeerSession;

  struct GuestProfile {
    std::string name;
    std::string seat_type;
  };

  void OnEndpointOnline();
  void RunAcceptLoop();
  void HandleAcceptedConn(iroh::endpoint::Connection conn);
  void HandleInitialFrame(const std::shared_ptr<PeerSession>& peer,
                          const nlohmann::json& first_msg);
  void HandleProbe(const std::shared_ptr<PeerSession>& peer);
  void SendFatalAndClose(const std::shared_ptr<PeerSession>& peer,
                         std::string_view code, std::string_view message,
                         uint64_t close_code);
  void AttachSpectator(const std::shared_ptr<PeerSession>& peer,
                       const nlohmann::json& hello);
  void AttachPlayer(const std::shared_ptr<PeerSession>& peer,
                    const nlohmann::json& hello);
  void ReadPeerLoop(const std::shared_ptr<PeerSession>& peer);
  void HandlePeerMessage(const std::shared_ptr<PeerSession>& peer,
                         const nlohmann::json& msg);
  void HandleSpectatorFrame(const std::shared_ptr<PeerSession>& spec,
                            const nlohmann::json& msg);
  void HandleGuestFrame(const std::shared_ptr<PeerSession>& guest,
                        const nlohmann::json& msg);

  void EnqueueToPeer(const std::shared_ptr<PeerSession>& peer,
                     const nlohmann::json& msg, bool is_snapshot = false);
  void EnqueueEncodedToPeer(const std::shared_ptr<PeerSession>& peer,
                            std::vector<uint8_t> frame,
                            bool is_snapshot = false);
  void EnqueueSnapshotWithCooldown(const std::shared_ptr<PeerSession>& peer);
  void RemoveSpectator(uint64_t spec_id, uint64_t app_code,
                       std::string_view reason);
  void DisconnectGuestPeer(uint64_t conn_seq, uint64_t app_code,
                           std::string_view reason, bool silent = false);
  void HandleGuestPeerLeft(uint64_t conn_seq);

  nlohmann::json BuildSeatsDescriptor(
      const GuestProfile* override_guest = nullptr,
      std::optional<bool> override_guest_connected = std::nullopt) const;
  nlohmann::json BuildRoomSnapshot(
      std::string_view for_role, int assigned_seat, bool include_session_token,
      std::optional<size_t> override_spec_count = std::nullopt,
      const GuestProfile* override_guest = nullptr,
      std::optional<bool> override_guest_connected = std::nullopt,
      std::optional<bool> override_match_started = std::nullopt,
      std::string_view override_session_token = {}) const;
  void BroadcastRoomMeta();

  bool ProcessMoveFromSeat(int seat, const nlohmann::json& msg, bool is_remote,
                           const std::shared_ptr<PeerSession>& remote_peer);
  void ScheduleAuthoritativeAutoPass(int expected_pre_ply, int pass_seat);
  void ProcessResign(int resigning_seat, uint64_t match_id);
  void CommitMatchEnd(std::string_view reason, int winner,
                      std::string_view title, std::string_view score_text,
                      std::string_view sub_text);
  void StartRematch(bool swap_sides);

  void MaybePlayHostBotTurn();
  void CancelHostThink();
  void ClearTurnTimers();
  void RescheduleTimers();
  void CheckAuthoritativeClockNow();
  bool BothSeatsAreBots(const GuestProfile* override_guest = nullptr) const noexcept;
  std::vector<int32_t> CurrentHistoryIds() const;
  EngineConfig MakeHostEngineConfig() const;

  iroh::io::NativeEventLoop& loop_;
  iroh::io::HttpClient& http_;
  iroh::io::WebSocketClient& ws_;
  EngineWorker& worker_;
  Options opts_;

  std::string room_id_;
  int host_seat_ = 1;
  int guest_seat_ = 2;
  int max_spectators_ = kDefaultMaxSpectators;
  std::string go_rules_;

  std::unique_ptr<GameRulesEngine> rules_;
  TurnClockAuthority clocks_;
  FairPlayChatStore chat_;

  iroh::endpoint::Endpoint endpoint_;
  std::shared_ptr<iroh::net::PkarrPublisher> pkarr_publisher_;
  std::optional<ValidatedRelayInfo> pinned_relay_;
  std::string ticket_;

  bool closed_ = false;
  bool online_ready_ = false;
  uint64_t match_id_ = 1;
  uint64_t state_epoch_ = 0;
  bool match_started_ = false;
  bool match_ended_ = false;
  nlohmann::json end_info_ = nullptr;

  std::string guest_session_token_;
  std::string guest_endpoint_id_;
  std::optional<GuestProfile> guest_profile_;
  std::shared_ptr<PeerSession> guest_peer_;
  bool guest_left_permanently_ = false;
  uint64_t next_conn_seq_ = 1;

  std::unordered_map<uint64_t, std::shared_ptr<PeerSession>> spectators_;
  uint64_t next_spec_id_ = 1;

  iroh::io::TimerId flag_timer_ = iroh::io::kInvalidTimerId;
  iroh::io::TimerId ply0_abort_timer_ = iroh::io::kInvalidTimerId;
  iroh::io::TimerId auto_pass_timer_ = iroh::io::kInvalidTimerId;

  bool host_think_in_flight_ = false;
  bool host_engine_halted_ = false;
  uint64_t next_host_req_id_ = 1;
};

}  // namespace bp::bridge
