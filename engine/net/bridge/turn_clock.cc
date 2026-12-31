#include "engine/net/bridge/turn_clock.h"

#include <algorithm>
#include <chrono>
#include <cmath>

#include "engine/net/bridge/json_util.h"

namespace bp::bridge {

namespace {

int64_t DefaultMonoMs() {
  const auto now = std::chrono::steady_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

int64_t DefaultWallMs() {
  const auto now = std::chrono::system_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
}

nlohmann::json SliceRecentDeque(const std::deque<nlohmann::json>& dq,
                                size_t cap) {
  nlohmann::json arr = nlohmann::json::array();
  const size_t start = dq.size() > cap ? (dq.size() - cap) : 0;
  for (size_t i = start; i < dq.size(); ++i) {
    arr.push_back(dq[i]);
  }
  return arr;
}

}  // namespace

TurnClockAuthority::TurnClockAuthority(ClockConfig cfg, ClockSource src)
    : base_ms_(cfg.base_ms > 0 ? cfg.base_ms : 0),
      inc_ms_((cfg.base_ms > 0 && cfg.inc_ms >= 0) ? cfg.inc_ms : 0),
      src_(std::move(src)) {
  Reset();
}

int64_t TurnClockAuthority::NowMonoMs() const {
  return src_.now_mono_ms ? src_.now_mono_ms() : DefaultMonoMs();
}

int64_t TurnClockAuthority::NowWallMs() const {
  return src_.now_wall_ms ? src_.now_wall_ms() : DefaultWallMs();
}

void TurnClockAuthority::Reset() {
  remaining_ms_[1] = base_ms_;
  remaining_ms_[2] = base_ms_;
  drift_bank_ms_[1] = kMaxDriftBankMs;
  drift_bank_ms_[2] = kMaxDriftBankMs;
  active_seat_ = 1;
  running_ = false;
  ended_ = false;
  auto_pass_suspended_ = false;
  turn_start_mono_ms_ = NowMonoMs();
  turn_start_wall_ms_ = NowWallMs();
  ply_snapshots_.clear();
  ply_snapshots_[0] = PlySnap{base_ms_, base_ms_, 0, 0};
}

int64_t TurnClockAuthority::GetCurrentTurnElapsedMs() const {
  if (!is_timed() || !running_ || ended_ || auto_pass_suspended_) return 0;
  const int64_t d_mono = NowMonoMs() - turn_start_mono_ms_;
  const int64_t d_wall = NowWallMs() - turn_start_wall_ms_;
  return std::max<int64_t>(0, std::max(d_mono, d_wall));
}

int64_t TurnClockAuthority::GetLiveRemainingMs(int seat) const {
  if (!is_timed()) return 0;
  const int s = (seat == 2) ? 2 : 1;
  const int64_t base = remaining_ms_[s];
  if (!running_ || ended_ || active_seat_ != s) return base;
  return std::max<int64_t>(0, base - GetCurrentTurnElapsedMs());
}

nlohmann::json TurnClockAuthority::Snapshot() const {
  return {
      {"timed", is_timed()},
      {"baseMs", base_ms_},
      {"incMs", inc_ms_},
      {"p1Ms", GetLiveRemainingMs(1)},
      {"p2Ms", GetLiveRemainingMs(2)},
      {"activeSeat", active_seat_},
      {"running", running_ && !ended_},
  };
}

void TurnClockAuthority::LoadFromWireSnapshot(const nlohmann::json& wire_snap) {
  ended_ = false;
  auto_pass_suspended_ = false;
  if (!wire_snap.is_object() || !JsonGetBool(wire_snap, "timed", false)) {
    base_ms_ = 0;
    inc_ms_ = 0;
    running_ = false;
    return;
  }
  base_ms_ = std::max<int64_t>(0, JsonGetInt64(wire_snap, "baseMs", 0));
  inc_ms_ = std::max<int64_t>(0, JsonGetInt64(wire_snap, "incMs", 0));
  remaining_ms_[1] =
      std::max<int64_t>(0, JsonGetInt64(wire_snap, "p1Ms", base_ms_));
  remaining_ms_[2] =
      std::max<int64_t>(0, JsonGetInt64(wire_snap, "p2Ms", base_ms_));
  active_seat_ = (JsonGetInt(wire_snap, "activeSeat", 1) == 2) ? 2 : 1;
  running_ = JsonGetBool(wire_snap, "running", false);
  turn_start_mono_ms_ = NowMonoMs();
  turn_start_wall_ms_ = NowWallMs();
}

void TurnClockAuthority::PauseBetweenAutoPass() {
  auto_pass_suspended_ = true;
  turn_start_mono_ms_ = NowMonoMs();
  turn_start_wall_ms_ = NowWallMs();
}

void TurnClockAuthority::StartTurnFor(int next_seat) {
  auto_pass_suspended_ = false;
  active_seat_ = (next_seat == 2) ? 2 : 1;
  turn_start_mono_ms_ = NowMonoMs();
  turn_start_wall_ms_ = NowWallMs();
}

void TurnClockAuthority::Stop() {
  if (is_timed() && running_ && !ended_) {
    remaining_ms_[active_seat_] = GetLiveRemainingMs(active_seat_);
  }
  running_ = false;
  ended_ = true;
  auto_pass_suspended_ = false;
}

int64_t TurnClockAuthority::GetRemoteFlagGraceMs(uint64_t rtt_us) {
  const int64_t rtt_comp = std::clamp<int64_t>(
      static_cast<int64_t>((rtt_us + 500ULL) / 1000ULL), 0, 1000);
  const int64_t scaled = (rtt_comp * 3 + 1) / 2;  // round(rtt_comp * 1.5)
  return std::clamp<int64_t>(scaled, 250, 1000);
}

std::optional<int64_t> TurnClockAuthority::GetAuthoritativeFlagDelayMs(
    int seat, bool is_remote_seat, uint64_t rtt_us) const {
  if (!is_timed() || !running_ || ended_) return std::nullopt;
  const int64_t rem = GetLiveRemainingMs(seat);
  if (!is_remote_seat) return std::max<int64_t>(1, rem);
  const int64_t grace_ms = GetRemoteFlagGraceMs(rtt_us);
  return std::max<int64_t>(1, rem + grace_ms);
}

TurnClockAuthority::MoveClockResult TurnClockAuthority::ApplyMove(
    int ply_index, int seat, int next_seat, const MoveClockOpts& opts) {
  const int s = (seat == 2) ? 2 : 1;
  const int ns = (next_seat == 2) ? 2 : 1;

  if (!is_timed()) {
    active_seat_ = ns;
    return MoveClockResult{false, 0, Snapshot()};
  }

  ply_snapshots_[ply_index] =
      PlySnap{remaining_ms_[1], remaining_ms_[2], 0, 0};

  // Ply 0 opening move: 0 deduction, 0 increment, starts the running clock.
  if (ply_index == 0 || !running_) {
    running_ = true;
    StartTurnFor(ns);
    ply_snapshots_[ply_index + 1] =
        PlySnap{remaining_ms_[1], remaining_ms_[2], 0, 0};
    return MoveClockResult{false, 0, Snapshot()};
  }

  // Othello forced autoPass (-1): 0 deduction, 0 Fischer increment.
  if (opts.is_auto_pass) {
    StartTurnFor(ns);
    ply_snapshots_[ply_index + 1] =
        PlySnap{remaining_ms_[1], remaining_ms_[2], 0, 0};
    return MoveClockResult{false, 0, Snapshot()};
  }

  const int64_t host_elapsed_ms =
      opts.host_elapsed_ms.has_value()
          ? std::max<int64_t>(0, *opts.host_elapsed_ms)
          : GetCurrentTurnElapsedMs();

  int64_t effective_elapsed_ms = host_elapsed_ms;
  if (opts.is_remote) {
    const int64_t rtt_ms = std::clamp<int64_t>(
        static_cast<int64_t>((opts.rtt_us + 500ULL) / 1000ULL), 0, 1000);
    const int64_t expected_ms = std::max<int64_t>(0, host_elapsed_ms - rtt_ms);
    const bool reported_valid =
        opts.reported_elapsed_ms.has_value() && *opts.reported_elapsed_ms >= 0;
    const int64_t reported =
        reported_valid ? *opts.reported_elapsed_ms : host_elapsed_ms;

    if (reported >= expected_ms) {
      effective_elapsed_ms = std::min<int64_t>(reported, host_elapsed_ms + 1000);
    } else {
      const int64_t shortfall = expected_ms - reported;
      const int64_t per_move_jitter_cap =
          std::clamp<int64_t>((rtt_ms + 1) / 2 + 120, 150, 600);
      const int64_t jitter_candidate = std::min(shortfall, per_move_jitter_cap);
      const int64_t covered = std::min(jitter_candidate, drift_bank_ms_[s]);
      drift_bank_ms_[s] -= covered;
      effective_elapsed_ms = expected_ms - covered;
    }
  }

  // Flag strictly BEFORE adding Fischer increment!
  const int64_t after_deduct = remaining_ms_[s] - effective_elapsed_ms;
  if (after_deduct <= 0) {
    remaining_ms_[s] = 0;
    running_ = false;
    ended_ = true;
    return MoveClockResult{true, effective_elapsed_ms, Snapshot()};
  }

  remaining_ms_[s] = after_deduct + inc_ms_;
  auto pre_it = ply_snapshots_.find(ply_index);
  if (pre_it != ply_snapshots_.end()) {
    pre_it->second.inc_seat = s;
    pre_it->second.inc_ms = inc_ms_;
  }

  if (opts.hold_next_turn_start) {
    active_seat_ = ns;
    PauseBetweenAutoPass();
  } else {
    StartTurnFor(ns);
  }

  ply_snapshots_[ply_index + 1] =
      PlySnap{remaining_ms_[1], remaining_ms_[2], 0, 0};

  return MoveClockResult{false, effective_elapsed_ms, Snapshot()};
}

nlohmann::json TurnClockAuthority::RestoreOnTakeback(int current_ply,
                                                     int target_ply,
                                                     int target_turn_seat) {
  const int ts = (target_turn_seat == 2) ? 2 : 1;
  if (!is_timed()) {
    active_seat_ = ts;
    return Snapshot();
  }
  const int64_t cur1 = GetLiveRemainingMs(1);
  const int64_t cur2 = GetLiveRemainingMs(2);
  int64_t undone_inc1 = 0;
  int64_t undone_inc2 = 0;
  for (int p = target_ply; p < current_ply; ++p) {
    auto it = ply_snapshots_.find(p);
    if (it != ply_snapshots_.end()) {
      if (it->second.inc_seat == 1) undone_inc1 += it->second.inc_ms;
      else if (it->second.inc_seat == 2) undone_inc2 += it->second.inc_ms;
    }
    if (p > target_ply) {
      ply_snapshots_.erase(p);
    }
  }
  PlySnap snap_target{base_ms_, base_ms_, 0, 0};
  if (auto it = ply_snapshots_.find(target_ply); it != ply_snapshots_.end()) {
    snap_target = it->second;
    it->second.inc_seat = 0;
    it->second.inc_ms = 0;
  }
  remaining_ms_[1] =
      std::min(std::max<int64_t>(0, cur1 - undone_inc1), snap_target.rem1);
  remaining_ms_[2] =
      std::min(std::max<int64_t>(0, cur2 - undone_inc2), snap_target.rem2);

  if (target_ply == 0) {
    running_ = false;
    active_seat_ = 1;
    turn_start_mono_ms_ = NowMonoMs();
    turn_start_wall_ms_ = NowWallMs();
  } else {
    running_ = true;
    StartTurnFor(ts);
  }
  return Snapshot();
}

// ============================================================================
// FairPlayChatStore
// ============================================================================

FairPlayChatStore::FairPlayChatStore(std::string_view policy,
                                     std::function<int64_t()> now_wall_ms)
    : policy_((policy == "open") ? "open" : "fair"),
      now_fn_(std::move(now_wall_ms)) {}

int64_t FairPlayChatStore::NowMs() const {
  return now_fn_ ? now_fn_() : DefaultWallMs();
}

void FairPlayChatStore::ResetForRematch() {
  // Intentionally preserve match_chat_ and spectator_chat_ across rematches!
  // Previously revealed spectator messages (revealed == true) remain visible
  // during subsequent games; only new unrevealed spectator messages stay hidden.
}

void FairPlayChatStore::LoadPersisted(const nlohmann::json& match_chat,
                                      const nlohmann::json& spectator_chat) {
  match_chat_.clear();
  spectator_chat_.clear();
  uint64_t max_id = 0;

  auto ingest = [&](const nlohmann::json& src, std::deque<nlohmann::json>& dst,
                    bool default_revealed) {
    if (!src.is_array()) return;
    const size_t start =
        src.size() > kChatRingCap ? (src.size() - kChatRingCap) : 0;
    for (size_t i = start; i < src.size(); ++i) {
      if (!src[i].is_object()) continue;
      nlohmann::json item = src[i];
      uint64_t id = 0;
      if (JsonHasUint64(item, "id", id) && id > max_id) {
        max_id = id;
      }
      item["revealed"] = JsonGetBool(item, "revealed", default_revealed);
      dst.push_back(std::move(item));
    }
  };

  ingest(match_chat, match_chat_, /*default_revealed=*/true);
  ingest(spectator_chat, spectator_chat_, /*default_revealed=*/false);
  if (max_id >= next_msg_id_) {
    next_msg_id_ = max_id + 1;
  }
}

bool FairPlayChatStore::CheckRateLimit(const std::string& peer_key) {
  const int64_t now = NowMs();
  auto& dq = rate_buckets_[peer_key];
  while (!dq.empty() && (now - dq.front()) > kChatRateWindowMs) {
    dq.pop_front();
  }
  if (dq.size() >= kChatRateMax) return false;
  dq.push_back(now);
  return true;
}

FairPlayChatStore::AcceptResult FairPlayChatStore::AcceptIncomingChat(
    const PeerMeta& peer, std::string_view /*raw_channel*/,
    std::string_view raw_text, uint64_t match_id, bool match_ended,
    bool both_seats_are_bots) {
  if (!CheckRateLimit(peer.rate_key)) {
    return AcceptResult{
        false,
        "CHAT_RATE_LIMIT",
        "Sending messages too quickly (max 5 per 10s).",
        {},
        false,
        false,
    };
  }
  const std::string text = SanitizeChatText(raw_text);
  if (text.empty()) {
    return AcceptResult{
        false, "CHAT_EMPTY", "Empty chat message.", {}, false, false,
    };
  }

  const bool is_spec = (peer.role == "spectator");
  const bool revealed =
      !is_spec || (policy_ == "open") || match_ended || both_seats_are_bots;
  std::string channel = "match";
  if (policy_ == "fair" && is_spec && !match_ended) {
    channel = "spectator";
  }

  nlohmann::json entry = {
      {"id", next_msg_id_++},
      {"matchId", match_id},
      {"channel", channel},
      {"from", SanitizeDisplayName(peer.name, is_spec ? "Anonymous" : "Player")},
      {"role", is_spec ? "spectator" : "player"},
      {"seat", peer.seat},
      {"text", text},
      {"ts", NowMs()},
      {"revealed", revealed},
  };

  auto& target_buf =
      (channel == "spectator") ? spectator_chat_ : match_chat_;
  target_buf.push_back(entry);
  while (target_buf.size() > kChatRingCap) {
    target_buf.pop_front();
  }

  const bool forward_to_players = revealed;
  return AcceptResult{true, {}, {}, std::move(entry), forward_to_players, true};
}

FairPlayChatStore::RoleChatSnapshot FairPlayChatStore::BuildSnapshotForRole(
    std::string_view role, bool match_ended, bool both_seats_are_bots) const {
  nlohmann::json m_chat = SliceRecentDeque(match_chat_, kSnapshotChatCap);
  const bool can_see_all_spec = (policy_ == "open") || match_ended ||
                                both_seats_are_bots || (role == "spectator");
  if (can_see_all_spec) {
    return RoleChatSnapshot{
        std::move(m_chat),
        SliceRecentDeque(spectator_chat_, kSnapshotChatCap),
    };
  }

  // Live Fair Play player with at least one human/unfilled seat: keep
  // previously revealed spectator messages (e.g. from Game 1) visible while
  // filtering out unrevealed live spectator messages from the current game!
  std::deque<nlohmann::json> revealed_only;
  for (const auto& e : spectator_chat_) {
    if (JsonGetBool(e, "revealed", false)) {
      revealed_only.push_back(e);
    }
  }
  return RoleChatSnapshot{
      std::move(m_chat),
      SliceRecentDeque(revealed_only, kSnapshotChatCap),
  };
}

namespace {

nlohmann::json FitUnlockEntriesToBudget(uint64_t match_id,
                                        std::deque<nlohmann::json> entries) {
  while (entries.size() > kSnapshotChatCap) {
    entries.pop_front();
  }
  while (!entries.empty()) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& e : entries) arr.push_back(e);
    nlohmann::json frame = {
        {"type", "SPECTATOR_CHAT_UNLOCK"},
        {"matchId", match_id},
        {"spectatorChat", arr},
    };
    if (frame.dump().size() <= kSafeQuicFrameBudget) {
      return arr;
    }
    entries.pop_front();
  }
  return nlohmann::json::array();
}

}  // namespace

nlohmann::json FairPlayChatStore::RevealPendingSpectatorChat(
    uint64_t match_id) {
  std::deque<nlohmann::json> newly_revealed;
  for (auto& e : spectator_chat_) {
    if (!JsonGetBool(e, "revealed", false)) {
      e["revealed"] = true;
      newly_revealed.push_back(e);
    }
  }
  return FitUnlockEntriesToBudget(match_id, std::move(newly_revealed));
}

nlohmann::json FairPlayChatStore::BuildUnlockPayload(uint64_t match_id) const {
  std::deque<nlohmann::json> unrevealed;
  for (const auto& e : spectator_chat_) {
    if (!JsonGetBool(e, "revealed", false)) {
      nlohmann::json copy = e;
      copy["revealed"] = true;
      unrevealed.push_back(std::move(copy));
    }
  }
  return FitUnlockEntriesToBudget(match_id, std::move(unrevealed));
}

}  // namespace bp::bridge
