#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "engine/net/bridge/bridge_tokens.h"

namespace bp::bridge {

inline constexpr int64_t kMaxDriftBankMs = 2000;
inline constexpr int64_t kPly0AbortMs = 30000;
inline constexpr int64_t kOthelloAutoPassDelayMs = 380;
inline constexpr int64_t kOfferExpireMs = 30000;
inline constexpr int64_t kHelloTimeoutMs = 5000;
inline constexpr int64_t kClientHelloTimeoutMs = 10000;
inline constexpr int64_t kReqSnapshotCooldownMs = 250;
inline constexpr size_t kMaxChatLen = 280;
inline constexpr size_t kChatRingCap = 100;
inline constexpr size_t kSnapshotChatCap = 40;
inline constexpr size_t kChatRateMax = 5;
inline constexpr int64_t kChatRateWindowMs = 10000;

struct ClockSource {
  std::function<int64_t()> now_mono_ms;
  std::function<int64_t()> now_wall_ms;
};

// Exact C++20 port of TurnClockAuthority in boardpack_online.js:
// - Ply 0 opening move deducts 0 ms, adds 0 ms increment, starts running clock
// - Othello forced autoPass (-1) deducts 0 ms, adds 0 ms Fischer increment
// - Anti-exploit 2,000 ms per-seat drift bank with per-move RTT jitter cap
// - Flag checked strictly BEFORE adding Fischer increment
// - Anti-increment-farming takeback clock restoration
class TurnClockAuthority {
 public:
  explicit TurnClockAuthority(ClockConfig cfg = {}, ClockSource src = {});

  bool is_timed() const noexcept { return base_ms_ > 0; }
  int64_t base_ms() const noexcept { return base_ms_; }
  int64_t inc_ms() const noexcept { return inc_ms_; }
  int active_seat() const noexcept { return active_seat_; }
  bool running() const noexcept { return running_ && !ended_; }
  bool ended() const noexcept { return ended_; }
  bool auto_pass_suspended() const noexcept { return auto_pass_suspended_; }
  int64_t base_remaining_ms(int seat) const noexcept {
    return (seat == 2) ? remaining_ms_[2] : remaining_ms_[1];
  }

  void Reset();

  int64_t GetCurrentTurnElapsedMs() const;
  int64_t GetLiveRemainingMs(int seat) const;

  nlohmann::json Snapshot() const;
  void LoadFromWireSnapshot(const nlohmann::json& wire_snap);

  void PauseBetweenAutoPass();
  void StartTurnFor(int next_seat);
  void Stop();

  static int64_t GetRemoteFlagGraceMs(uint64_t rtt_us = 100000);
  std::optional<int64_t> GetAuthoritativeFlagDelayMs(
      int seat, bool is_remote_seat, uint64_t rtt_us = 100000) const;

  struct MoveClockOpts {
    bool is_auto_pass = false;
    bool is_remote = false;
    uint64_t rtt_us = 0;
    std::optional<int64_t> host_elapsed_ms;
    std::optional<int64_t> reported_elapsed_ms;
    bool hold_next_turn_start = false;
  };

  struct MoveClockResult {
    bool flagged = false;
    int64_t effective_elapsed_ms = 0;
    nlohmann::json snapshot;
  };

  MoveClockResult ApplyMove(int ply_index, int seat, int next_seat,
                            const MoveClockOpts& opts);

  nlohmann::json RestoreOnTakeback(int current_ply, int target_ply,
                                   int target_turn_seat);

 private:
  struct PlySnap {
    int64_t rem1 = 0;
    int64_t rem2 = 0;
    int inc_seat = 0;
    int64_t inc_ms = 0;
  };

  int64_t NowMonoMs() const;
  int64_t NowWallMs() const;

  int64_t base_ms_ = 0;
  int64_t inc_ms_ = 0;
  ClockSource src_;

  int64_t remaining_ms_[3] = {0, 0, 0};
  int64_t drift_bank_ms_[3] = {0, kMaxDriftBankMs, kMaxDriftBankMs};
  int active_seat_ = 1;
  bool running_ = false;
  bool ended_ = false;
  bool auto_pass_suspended_ = false;
  int64_t turn_start_mono_ms_ = 0;
  int64_t turn_start_wall_ms_ = 0;
  std::unordered_map<int, PlySnap> ply_snapshots_;
};

// Exact C++20 port of FairPlayChatStore in boardpack_online.js:
// Enforces 5 msgs / 10s rate limit, 280-char sanitization, and strict Fair Play
// live spectator chat isolation (unlocking spectator lounge at MATCH_END).
class FairPlayChatStore {
 public:
  explicit FairPlayChatStore(std::string_view policy = "fair",
                             std::function<int64_t()> now_wall_ms = nullptr);

  const std::string& policy() const noexcept { return policy_; }

  // Chat persists across rematches; previously revealed spectator entries stay
  // permanently visible to players in subsequent games.
  void ResetForRematch();

  // Restores persisted chat buffers and advances next_msg_id_ past the maximum
  // existing message ID so post-reload messages never collide with old IDs.
  void LoadPersisted(const nlohmann::json& match_chat,
                     const nlohmann::json& spectator_chat);

  struct PeerMeta {
    std::string rate_key;
    std::string role;  // "player" or "spectator"
    int seat = 0;
    std::string name;
  };

  struct AcceptResult {
    bool ok = false;
    std::string error_code;
    std::string error_message;
    nlohmann::json entry;
    bool forward_to_players = false;
    bool forward_to_spectators = false;
  };

  AcceptResult AcceptIncomingChat(const PeerMeta& peer,
                                  std::string_view raw_channel,
                                  std::string_view raw_text, uint64_t match_id,
                                  bool match_ended,
                                  bool both_seats_are_bots = false);

  struct RoleChatSnapshot {
    nlohmann::json match_chat;
    nlohmann::json spectator_chat;
  };

  RoleChatSnapshot BuildSnapshotForRole(
      std::string_view role, bool match_ended,
      bool both_seats_are_bots = false) const;

  // Marks all currently unrevealed spectator chat entries as `revealed = true`
  // and returns the newly-revealed entries (capped to fit SPECTATOR_CHAT_UNLOCK).
  nlohmann::json RevealPendingSpectatorChat(uint64_t match_id);

  // Const preview of currently unrevealed spectator entries for unlock payload.
  nlohmann::json BuildUnlockPayload(uint64_t match_id) const;

 private:
  bool CheckRateLimit(const std::string& peer_key);
  int64_t NowMs() const;

  std::string policy_ = "fair";
  std::function<int64_t()> now_fn_;
  std::deque<nlohmann::json> match_chat_;
  std::deque<nlohmann::json> spectator_chat_;
  std::unordered_map<std::string, std::deque<int64_t>> rate_buckets_;
  uint64_t next_msg_id_ = 1;
};

}  // namespace bp::bridge
