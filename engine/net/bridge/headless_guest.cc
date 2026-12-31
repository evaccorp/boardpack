#include "engine/net/bridge/headless_guest.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <span>
#include <utility>

#include "engine/net/bridge/json_util.h"
#include "iroh/net/discovery/pkarr_lookup.hpp"

namespace bp::bridge {

namespace {

constexpr size_t kMaxGuestHistoryPlies = 2048;
constexpr size_t kMaxPendingGuestWriteOps = 64;
constexpr size_t kMaxPendingGuestWriteBytes = 512 * 1024;

bool ExtractSnapshotHistoryIds(const nlohmann::json& arr,
                               std::vector<int32_t>& out_ids) {
  out_ids.clear();
  if (!arr.is_array() || arr.size() > kMaxGuestHistoryPlies) return false;
  out_ids.reserve(arr.size());
  for (const auto& item : arr) {
    int32_t mv = 0;
    if (JsonExtractInt32(item, mv)) {
      out_ids.push_back(mv);
    } else if (item.is_object()) {
      const auto mit = item.find("moveId");
      if (mit == item.end() || !JsonExtractInt32(*mit, mv)) return false;
      out_ids.push_back(mv);
    } else {
      return false;
    }
  }
  return true;
}

}  // namespace

HeadlessGuestRunner::HeadlessGuestRunner(iroh::io::NativeEventLoop& loop,
                                         iroh::io::HttpClient& http,
                                         iroh::io::WebSocketClient& ws,
                                         EngineWorker& worker, Options opts)
    : loop_(loop),
      http_(http),
      ws_(ws),
      worker_(worker),
      opts_(std::move(opts)),
      clocks_(
          opts_.ticket.clock_cfg,
          ClockSource{
              [&loop]() { return loop.now_monotonic_us() / 1000; },
              [&loop]() { return loop.now_unix_us() / 1000; },
          }),
      go_rules_(opts_.ticket.go_rules) {
  opts_.bot_name = SanitizeDisplayName(opts_.bot_name, "BoardPack Bridge Bot");
}

HeadlessGuestRunner::~HeadlessGuestRunner() { Stop(true, "destroyed"); }

std::vector<int32_t> HeadlessGuestRunner::CurrentHistoryIds() const {
  std::vector<int32_t> ids;
  if (!rules_) return ids;
  const auto& hist = rules_->History();
  ids.reserve(hist.size());
  for (const auto& rec : hist) {
    ids.push_back(rec.move_id);
  }
  return ids;
}

EngineConfig HeadlessGuestRunner::MakeCurrentEngineConfig() const {
  EngineConfig cfg = worker_.base_config();
  cfg.game_id = opts_.ticket.game_id;
  if (rules_) {
    cfg.rows = rules_->meta().rows;
    cfg.cols = rules_->meta().cols;
  }
  cfg.side = (assigned_seat_ == 1 || assigned_seat_ == 2) ? assigned_seat_ : 1;
  cfg.go_rules = go_rules_.empty() ? "chinese" : go_rules_;
  return cfg;
}

bool HeadlessGuestRunner::Start(std::string& err_out) {
  opts_.ticket.game_id = AsciiToLower(opts_.ticket.game_id);
  auto shape = LookupKnownGameShape(opts_.ticket.game_id);
  if (!shape.has_value()) {
    err_out = "Unknown gameId: " + opts_.ticket.game_id;
    return false;
  }
  if (shape->is_go && go_rules_.empty()) {
    go_rules_ = "chinese";
  }
  rules_ = CreateGameRules(opts_.ticket.game_id, go_rules_);
  if (!rules_) {
    err_out = "Failed to initialize GameRulesEngine for " + opts_.ticket.game_id;
    return false;
  }

  auto id_res =
      iroh::base::EndpointId::from_str(opts_.ticket.endpoint_id_hex);
  if (id_res.is_err()) {
    err_out = "Invalid peer EndpointId: " + id_res.error().message;
    return false;
  }
  target_id_ = id_res.value();

  iroh::quic::QuicTransportConfig qcfg;
  qcfg.max_concurrent_bidi_streams = 2;
  qcfg.max_concurrent_uni_streams = 0;
  qcfg.max_datagram_frame_size = 0;
  qcfg.initial_max_stream_data = 128ULL * 1024ULL;
  qcfg.initial_max_data = 256ULL * 1024ULL;
  qcfg.enable_0rtt = false;

  const auto sk = iroh::base::SecretKey::generate();
  auto builder =
      iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
          .secret_key(sk)
          .net_report_config(iroh::net::net_report::NetReportConfig::minimal())
          .transport_config(qcfg);

  if (opts_.test_network) {
    builder.relay_mode(iroh::endpoint::RelayMode::disabled());
    auto tr = opts_.test_network->create_transport(sk.public_key());
    if (tr.is_err()) {
      err_out = "TestNetwork::create_transport failed: " + tr.error().message;
      return false;
    }
    builder.add_custom_transport(tr.value());
    builder.address_lookup(opts_.test_network->address_lookup());
  } else {
    ValidatedRelayInfo rinfo;
    if (!ValidateRelayUrl(opts_.ticket.relay_url, rinfo, err_out)) {
      return false;
    }
    validated_relay_ = rinfo.url;
    builder.relay_mode(
        iroh::endpoint::RelayMode::custom_urls({*validated_relay_}));
    if (rinfo.is_official_n0) {
      builder.min_relay_protocol_version(iroh::relay::ProtocolVersion::V3);
      if (opts_.ticket.enable_pkarr) {
        auto res_opts = rinfo.is_staging_n0
                            ? iroh::net::PkarrResolverOptions::n0_staging()
                            : iroh::net::PkarrResolverOptions::n0_prod();
        builder.address_lookup(
            std::make_shared<iroh::net::PkarrResolver>(&http_,
                                                       std::move(res_opts)));
      }
    }
  }

  auto ep_res = builder.bind(loop_, http_, ws_);
  if (ep_res.is_err()) {
    err_out = "Endpoint::bind failed: " + ep_res.error().message;
    return false;
  }
  endpoint_ = std::move(ep_res.value());
  stopped_ = false;
  reconnect_attempts_ = 0;

  std::printf("[bridge-guest] local_id=%s dialing host=%s (game=%s, engine=%s)\n",
              endpoint_.id().to_string().c_str(),
              opts_.ticket.endpoint_id_hex.c_str(),
              opts_.ticket.game_id.c_str(), worker_.engine_name().c_str());
  std::fflush(stdout);

  DialHost(++conn_gen_);
  return true;
}

void HeadlessGuestRunner::Stop(bool ok, std::string reason) {
  if (stopped_) return;
  stopped_ = true;
  ++conn_gen_;
  welcomed_ = false;
  CancelInFlightThink();

  if (hello_timer_ != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(hello_timer_);
    hello_timer_ = iroh::io::kInvalidTimerId;
  }
  if (reconnect_timer_ != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(reconnect_timer_);
    reconnect_timer_ = iroh::io::kInvalidTimerId;
  }
  if (conn_.valid() && !conn_.is_closed()) {
    conn_.close(0, "guest_stop");
  }
  if (endpoint_.valid() && !endpoint_.is_closed()) {
    endpoint_.close();
  }
  if (opts_.on_stopped && reason != "destroyed") {
    auto cb = opts_.on_stopped;
    cb(ok, reason);
  }
}

void HeadlessGuestRunner::CancelInFlightThink() {
  active_think_in_flight_ = false;
  worker_.CancelActiveThink();
}

void HeadlessGuestRunner::MergeChatEntries(std::vector<nlohmann::json>& dst,
                                           const nlohmann::json& arr,
                                           bool force_revealed) {
  if (!arr.is_array()) return;
  for (const auto& item : arr) {
    if (!item.is_object()) continue;
    nlohmann::json entry = item;
    if (force_revealed) {
      entry["revealed"] = true;
    }
    uint64_t id = 0;
    const bool has_id = JsonHasUint64(entry, "id", id);
    bool updated = false;
    if (has_id) {
      for (auto& existing : dst) {
        uint64_t ex_id = 0;
        if (JsonHasUint64(existing, "id", ex_id) && ex_id == id) {
          if (JsonGetBool(entry, "revealed", false)) {
            existing["revealed"] = true;
          }
          updated = true;
          break;
        }
      }
    }
    if (!updated) {
      dst.push_back(std::move(entry));
    }
  }
  if (dst.size() > kChatRingCap) {
    dst.erase(dst.begin(),
              dst.begin() +
                  static_cast<std::ptrdiff_t>(dst.size() - kChatRingCap));
  }
}

bool HeadlessGuestRunner::SendChat(std::string_view channel,
                                   std::string_view text) {
  if (stopped_ || !welcomed_) return false;
  const std::string cleaned = SanitizeChatText(text);
  if (cleaned.empty()) return false;
  SendFrame({
      {"type", "CHAT"},
      {"channel", std::string(channel)},
      {"text", cleaned},
  });
  return true;
}

bool HeadlessGuestRunner::SendRematchOffer(bool swap_sides) {
  if (stopped_ || !welcomed_ || !match_ended_) return false;
  SendFrame({
      {"type", "REMATCH_OFFER"},
      {"matchId", match_id_},
      {"swapSides", swap_sides},
  });
  return true;
}

void HeadlessGuestRunner::DialHost(uint64_t gen) {
  if (stopped_ || gen != conn_gen_ || !endpoint_.valid()) return;

  iroh::base::EndpointAddr target(target_id_);
  if (validated_relay_.has_value()) {
    target.with_relay_url(*validated_relay_);
  } else if (opts_.test_network) {
    target.with_custom_addr(iroh::net::to_test_custom_addr(target_id_));
  }

  iroh::endpoint::ConnectOptions copts;
  copts.allow_0rtt = false;
  const std::span<const uint8_t> alpn_bytes(
      reinterpret_cast<const uint8_t*>(kMatchAlpn.data()), kMatchAlpn.size());

  auto self = shared_from_this();
  endpoint_.connect_with_opts(
      target, alpn_bytes, std::move(copts),
      [self, gen](iroh::Result<iroh::endpoint::Connection,
                               iroh::endpoint::ConnectError>
                      res) {
        if (self->stopped_ || gen != self->conn_gen_) {
          if (res.is_ok()) res.value().close(0, "stale");
          return;
        }
        if (res.is_err()) {
          self->HandleDisconnect(gen, res.error().message);
          return;
        }
        iroh::endpoint::Connection conn = std::move(res.value());
        if (conn.remote_id() != self->target_id_) {
          conn.close(err_codes::kSchemaInvalid, "Remote EndpointId mismatch");
          self->Stop(false, "Remote EndpointId did not match ticket");
          return;
        }
        auto bi = conn.open_bi();
        if (bi.is_err()) {
          conn.close(0, "open_bi_failed");
          self->HandleDisconnect(gen, bi.error().message);
          return;
        }
        auto [send, recv] = std::move(bi.value());
        self->StartStreamHandshake(gen, std::move(conn), std::move(send),
                                   std::move(recv));
      });
}

void HeadlessGuestRunner::StartStreamHandshake(
    uint64_t gen, iroh::endpoint::Connection conn,
    iroh::endpoint::SendStream send, iroh::endpoint::RecvStream recv) {
  conn_ = std::move(conn);
  send_ = std::move(send);
  recv_ = std::move(recv);
  welcomed_ = false;
  snapshot_req_in_flight_ = false;
  pending_write_ops_ = 0;
  pending_write_bytes_ = 0;

  if (hello_timer_ != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(hello_timer_);
  }
  auto self = shared_from_this();
  hello_timer_ = loop_.schedule_after(opts_.hello_timeout_ms, [self, gen]() {
    if (self->stopped_ || gen != self->conn_gen_ || self->welcomed_) return;
    self->hello_timer_ = iroh::io::kInvalidTimerId;
    self->HandleDisconnect(gen, "Timed out waiting for ROOM_SNAPSHOT");
  });

  conn_.on_closed([self, gen](const iroh::quic::CloseReason& r) {
    if (self->stopped_ || gen != self->conn_gen_) return;
    std::string why = r.reason;
    if (r.kind == iroh::quic::CloseKind::Application && r.error_code != 0) {
      why = std::to_string(r.error_code) + ":" + why;
    }
    self->HandleDisconnect(gen, why);
  });

  nlohmann::json hello = {
      {"type", "HELLO"},
      {"proto", 1},
      {"gameId", opts_.ticket.game_id},
      {"R", rules_->meta().rows},
      {"C", rules_->meta().cols},
      {"role", "player"},
      {"seatType", "native_bot"},
      {"name", opts_.bot_name},
  };
  if (!session_token_.empty()) {
    hello["resumeToken"] = session_token_;
  }
  SendFrame(hello);
  ReadNextHeader(gen);
}

void HeadlessGuestRunner::SendFrame(const nlohmann::json& msg) {
  if (stopped_ || !send_.valid()) return;
  std::vector<uint8_t> frame;
  if (!EncodeQuicFrame(msg, frame)) return;

  const size_t frame_bytes = frame.size();
  if (pending_write_ops_ >= kMaxPendingGuestWriteOps ||
      frame_bytes > kMaxPendingGuestWriteBytes - pending_write_bytes_) {
    HandleDisconnect(conn_gen_, "ERR_WRITE_QUEUE_OVERFLOW");
    return;
  }
  ++pending_write_ops_;
  pending_write_bytes_ += frame_bytes;
  const uint64_t gen = conn_gen_;
  auto self = shared_from_this();
  send_.write_all(
      std::move(frame),
      [self, gen, frame_bytes](iroh::Result<void, iroh::quic::StreamError> res) {
        if (gen != self->conn_gen_) return;
        if (self->pending_write_ops_ > 0) --self->pending_write_ops_;
        if (self->pending_write_bytes_ >= frame_bytes) {
          self->pending_write_bytes_ -= frame_bytes;
        } else {
          self->pending_write_bytes_ = 0;
        }
        if (res.is_err() && !self->stopped_) {
          self->HandleDisconnect(gen, res.error().message);
        }
      });
}

void HeadlessGuestRunner::ReadNextHeader(uint64_t gen) {
  if (stopped_ || gen != conn_gen_) return;
  auto self = shared_from_this();
  recv_.read_exact(
      4,
      [self, gen](
          iroh::Result<std::vector<uint8_t>, iroh::quic::StreamError> res) {
        if (self->stopped_ || gen != self->conn_gen_) return;
        if (res.is_err()) {
          self->HandleDisconnect(gen, res.error().message);
          return;
        }
        auto len_opt = ValidateQuicFrameLength(res.value());
        if (!len_opt.has_value()) {
          self->conn_.close(err_codes::kFrameSize, "Invalid frame length");
          self->HandleDisconnect(gen, "Invalid QUIC frame length");
          return;
        }
        self->ReadBody(gen, *len_opt);
      });
}

void HeadlessGuestRunner::ReadBody(uint64_t gen, uint32_t len) {
  if (stopped_ || gen != conn_gen_) return;
  auto self = shared_from_this();
  recv_.read_exact(
      len,
      [self, gen](
          iroh::Result<std::vector<uint8_t>, iroh::quic::StreamError> res) {
        if (self->stopped_ || gen != self->conn_gen_) return;
        if (res.is_err()) {
          self->HandleDisconnect(gen, res.error().message);
          return;
        }
        const auto& b = res.value();
        const std::string text(reinterpret_cast<const char*>(b.data()),
                               b.size());
        const nlohmann::json msg =
            nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
        if (msg.is_discarded() || !msg.is_object()) {
          self->conn_.close(err_codes::kSchemaInvalid, "Malformed JSON");
          self->HandleDisconnect(gen, "Malformed JSON frame");
          return;
        }
        self->HandleFrame(gen, msg);
        if (!self->stopped_ && gen == self->conn_gen_) {
          self->ReadNextHeader(gen);
        }
      });
}

void HeadlessGuestRunner::RequestSnapshot() {
  if (stopped_ || !welcomed_ || snapshot_req_in_flight_) return;
  snapshot_req_in_flight_ = true;
  SendFrame({{"type", "REQ_SNAPSHOT"}});
}

bool HeadlessGuestRunner::ApplySnapshot(const nlohmann::json& snap,
                                        bool is_initial_or_reconnect,
                                        std::string& err_out) {
  uint64_t msg_match_id = 0;
  uint64_t msg_epoch = 0;
  const bool has_mid = JsonHasUint64(snap, "matchId", msg_match_id);
  const bool has_epoch = JsonHasUint64(snap, "stateEpoch", msg_epoch);
  if (!has_mid || msg_match_id == 0 || !has_epoch) {
    err_out = "ROOM_SNAPSHOT missing matchId or stateEpoch";
    return false;
  }

  if (has_snapshot_ && !is_initial_or_reconnect) {
    if (msg_match_id < match_id_) return true;
    if (msg_match_id == match_id_ && msg_epoch < state_epoch_) return true;
  }

  if (rules_->meta().has_go_rules && snap.contains("goRules") &&
      !snap["goRules"].is_null()) {
    if (!snap["goRules"].is_string()) {
      err_out = "Invalid goRules in ROOM_SNAPSHOT";
      return false;
    }
    auto norm = ValidateAndNormalizeGoRules(
        snap["goRules"].get<std::string>(), opts_.ticket.game_id, err_out);
    if (!norm.has_value() ||
        (!go_rules_.empty() && *norm != go_rules_)) {
      err_out = "Host Go scoring rules do not match ticket";
      return false;
    }
    go_rules_ = *norm;
  }

  const bool new_match = (!has_snapshot_ || msg_match_id > match_id_);
  match_id_ = msg_match_id;
  state_epoch_ = msg_epoch;
  has_snapshot_ = true;
  snapshot_req_in_flight_ = false;
  engine_halted_on_error_ = false;
  CancelInFlightThink();
  pending_move_.reset();

  const int seat = JsonGetInt(snap, "assignedSeat", assigned_seat_);
  if (seat >= 0 && seat <= 2) {
    assigned_seat_ = seat;
  }
  match_started_ = JsonGetBool(snap, "matchStarted", true);
  match_ended_ = JsonGetBool(snap, "matchEnded", false);
  if (snap.contains("sessionToken") && snap["sessionToken"].is_string()) {
    session_token_ = snap["sessionToken"].get<std::string>();
  }
  if (snap.contains("matchChat")) {
    MergeChatEntries(match_chat_, snap["matchChat"], /*force_revealed=*/true);
  }
  if (snap.contains("spectatorChat")) {
    MergeChatEntries(spectator_chat_, snap["spectatorChat"],
                     /*force_revealed=*/false);
  }

  std::vector<int32_t> history_ids;
  if (snap.contains("moveHistory")) {
    if (!ExtractSnapshotHistoryIds(snap["moveHistory"], history_ids)) {
      err_out = "Malformed moveHistory in ROOM_SNAPSHOT";
      return false;
    }
  }
  rules_->Reset(go_rules_);
  if (!rules_->ReplayHistory(history_ids)) {
    err_out = "Authoritative moveHistory failed local GameRulesEngine replay";
    return false;
  }

  const std::string wire_hash =
      AsciiToLower(JsonGetString(snap, "stateHash", ""));
  const std::string local_hash = rules_->Status().state_hash_hex;
  if (IsValidStateHashHex(wire_hash) && IsValidStateHashHex(local_hash) &&
      wire_hash != local_hash) {
    std::fprintf(stderr,
                 "[bridge-guest] stateHash mismatch on snapshot (host=%s local=%s)\n",
                 wire_hash.c_str(), local_hash.c_str());
  }

  if (snap.contains("clocks")) {
    clocks_.LoadFromWireSnapshot(snap["clocks"]);
  }
  if (match_ended_) {
    clocks_.Stop();
  }

  if (new_match) {
    worker_.SubmitNewGame(MakeCurrentEngineConfig());
  }
  worker_.SubmitSyncHistory(rules_->History());

  std::printf("[bridge-guest] snapshot match=%llu seat=%d ply=%d turn=%d started=%d ended=%d\n",
              static_cast<unsigned long long>(match_id_), assigned_seat_,
              rules_->Status().ply, rules_->Status().turn,
              match_started_ ? 1 : 0, match_ended_ ? 1 : 0);
  std::fflush(stdout);

  if (match_ended_ && !opts_.auto_rematch) {
    if (opts_.on_match_end && snap.contains("endInfo") &&
        snap["endInfo"].is_object()) {
      opts_.on_match_end(snap["endInfo"]);
    }
    Stop(true, "match_already_ended");
    return true;
  }

  MaybePlayTurn();
  return true;
}

void HeadlessGuestRunner::HandleFrame(uint64_t gen,
                                      const nlohmann::json& msg) {
  if (stopped_ || gen != conn_gen_) return;
  const std::string type = JsonGetString(msg, "type", "");
  if (type.empty()) return;

  if (!welcomed_) {
    if (hello_timer_ != iroh::io::kInvalidTimerId) {
      loop_.cancel_timer(hello_timer_);
      hello_timer_ = iroh::io::kInvalidTimerId;
    }
    if (type == "ERROR") {
      const std::string code = JsonGetString(msg, "code", "");
      const std::string m = JsonGetString(msg, "message", "");
      std::fprintf(stderr, "[bridge-guest] join rejected (%s): %s\n",
                   code.c_str(), m.c_str());
      Stop(false, code + ": " + m);
      return;
    }
    if (type != "ROOM_SNAPSHOT") {
      conn_.close(err_codes::kSchemaInvalid, "Expected ROOM_SNAPSHOT");
      Stop(false, "Expected ROOM_SNAPSHOT from Host");
      return;
    }
    welcomed_ = true;
    reconnect_attempts_ = 0;
    std::string snap_err;
    if (!ApplySnapshot(msg, /*is_initial_or_reconnect=*/true, snap_err)) {
      conn_.close(err_codes::kSchemaInvalid, "Invalid ROOM_SNAPSHOT");
      Stop(false, snap_err);
    }
    return;
  }

  if (type == "ROOM_SNAPSHOT" || type == "DESYNC_RESYNC") {
    const nlohmann::json& snap =
        (type == "DESYNC_RESYNC" && msg.contains("snapshot") &&
         msg["snapshot"].is_object())
            ? msg["snapshot"]
            : msg;
    std::string err;
    if (!ApplySnapshot(snap, /*is_initial_or_reconnect=*/false, err)) {
      std::fprintf(stderr, "[bridge-guest] snapshot error: %s\n", err.c_str());
    }
    return;
  }

  if (type == "ROOM_META") {
    if (JsonGetUint64(msg, "matchId", 0) != match_id_) return;
    if (msg.contains("matchStarted") && msg["matchStarted"].is_boolean()) {
      const bool was_started = match_started_;
      match_started_ = msg["matchStarted"].get<bool>();
      if (!was_started && match_started_) {
        MaybePlayTurn();
      }
    }
    return;
  }

  if (type == "MATCH_START") {
    if (JsonGetUint64(msg, "matchId", 0) != match_id_) return;
    match_started_ = true;
    if (msg.contains("clocks")) {
      clocks_.LoadFromWireSnapshot(msg["clocks"]);
    }
    std::printf("[bridge-guest] MATCH_START received (match=%llu, seat=%d, turn=%d)\n",
                static_cast<unsigned long long>(match_id_), assigned_seat_,
                rules_->Status().turn);
    std::fflush(stdout);
    MaybePlayTurn();
    return;
  }

  if (type == "MOVE_ACK") {
    if (!has_snapshot_) return;
    uint64_t msg_mid = 0;
    uint64_t msg_epoch = 0;
    if (!JsonHasUint64(msg, "matchId", msg_mid) || msg_mid != match_id_ ||
        !JsonHasUint64(msg, "stateEpoch", msg_epoch) ||
        msg_epoch < state_epoch_) {
      return;
    }
    state_epoch_ = msg_epoch;
    pending_move_.reset();
    if (msg.contains("clocks")) {
      clocks_.LoadFromWireSnapshot(msg["clocks"]);
    }
    const std::string wire_hash =
        AsciiToLower(JsonGetString(msg, "stateHash", ""));
    const std::string local_hash = rules_->Status().state_hash_hex;
    if (IsValidStateHashHex(wire_hash) && IsValidStateHashHex(local_hash) &&
        wire_hash != local_hash) {
      RequestSnapshot();
      return;
    }
    MaybePlayTurn();
    return;
  }

  if (type == "MOVE_NACK") {
    if (!has_snapshot_) return;
    uint64_t msg_mid = 0;
    uint64_t msg_epoch = 0;
    if (!JsonHasUint64(msg, "matchId", msg_mid) || msg_mid != match_id_ ||
        !JsonHasUint64(msg, "stateEpoch", msg_epoch) ||
        msg_epoch < state_epoch_) {
      return;
    }
    state_epoch_ = msg_epoch;
    if (pending_move_.has_value()) {
      const auto rollback_ids = pending_move_->pre_history_ids;
      pending_move_.reset();
      rules_->Reset(go_rules_);
      (void)rules_->ReplayHistory(rollback_ids);
      worker_.SubmitSyncHistory(rules_->History());
    }
    if (msg.contains("clocks")) {
      clocks_.LoadFromWireSnapshot(msg["clocks"]);
    }
    if (msg.contains("expectedPly")) {
      int32_t expected_ply = -1;
      if (!JsonExtractInt32(msg["expectedPly"], expected_ply) ||
          expected_ply != rules_->Status().ply) {
        RequestSnapshot();
        return;
      }
    }
    MaybePlayTurn();
    return;
  }

  if (type == "MOVE_EVENT") {
    if (!has_snapshot_) return;
    uint64_t msg_mid = 0;
    uint64_t msg_epoch = 0;
    if (!JsonHasUint64(msg, "matchId", msg_mid) || msg_mid != match_id_ ||
        !JsonHasUint64(msg, "stateEpoch", msg_epoch) ||
        msg_epoch <= state_epoch_) {
      return;
    }
    int32_t mv = 0;
    int32_t wire_ply = 0;
    if (!msg.contains("moveId") || !JsonExtractInt32(msg["moveId"], mv) ||
        !msg.contains("ply") || !JsonExtractInt32(msg["ply"], wire_ply)) {
      return;
    }

    const int base_ply = pending_move_.has_value() ? pending_move_->pre_ply
                                                   : rules_->Status().ply;
    if (wire_ply <= base_ply) {
      return;  // Duplicate event at or before base_ply
    }
    if (wire_ply > base_ply + 1) {
      RequestSnapshot();
      return;
    }
    CancelInFlightThink();
    if (pending_move_.has_value()) {
      const auto rollback_ids = pending_move_->pre_history_ids;
      pending_move_.reset();
      rules_->Reset(go_rules_);
      (void)rules_->ReplayHistory(rollback_ids);
    }

    const bool ok = rules_->ApplyMove(mv);
    state_epoch_ = msg_epoch;
    match_started_ = true;
    engine_halted_on_error_ = false;
    if (msg.contains("clocks")) {
      clocks_.LoadFromWireSnapshot(msg["clocks"]);
    }
    const std::string wire_hash =
        AsciiToLower(JsonGetString(msg, "stateHash", ""));
    const std::string local_hash = rules_->Status().state_hash_hex;
    if (!ok || (IsValidStateHashHex(wire_hash) &&
                IsValidStateHashHex(local_hash) && wire_hash != local_hash)) {
      RequestSnapshot();
      return;
    }
    MaybePlayTurn();
    return;
  }

  if (type == "TAKEBACK_APPLIED") {
    if (!has_snapshot_) return;
    uint64_t msg_mid = 0;
    uint64_t msg_epoch = 0;
    int32_t target_ply = -1;
    if (!JsonHasUint64(msg, "matchId", msg_mid) || msg_mid != match_id_ ||
        !JsonHasUint64(msg, "stateEpoch", msg_epoch) ||
        msg_epoch <= state_epoch_ || !msg.contains("targetPly") ||
        !JsonExtractInt32(msg["targetPly"], target_ply) || target_ply < 0) {
      return;
    }
    CancelInFlightThink();
    std::vector<int32_t> base_ids = pending_move_.has_value()
                                        ? pending_move_->pre_history_ids
                                        : CurrentHistoryIds();
    pending_move_.reset();
    if (static_cast<size_t>(target_ply) > base_ids.size()) {
      RequestSnapshot();
      return;
    }
    base_ids.resize(static_cast<size_t>(target_ply));
    rules_->Reset(go_rules_);
    if (!rules_->ReplayHistory(base_ids)) {
      RequestSnapshot();
      return;
    }
    state_epoch_ = msg_epoch;
    engine_halted_on_error_ = false;
    if (msg.contains("clocks")) {
      clocks_.LoadFromWireSnapshot(msg["clocks"]);
    }
    worker_.SubmitSyncHistory(rules_->History());

    const std::string wire_hash =
        AsciiToLower(JsonGetString(msg, "stateHash", ""));
    const std::string local_hash = rules_->Status().state_hash_hex;
    if (IsValidStateHashHex(wire_hash) && IsValidStateHashHex(local_hash) &&
        wire_hash != local_hash) {
      RequestSnapshot();
      return;
    }
    MaybePlayTurn();
    return;
  }

  if (type == "DRAW_OFFER") {
    if (!has_snapshot_ || JsonGetUint64(msg, "matchId", 0) != match_id_) return;
    SendFrame({
        {"type", "DRAW_RESPONSE"},
        {"matchId", match_id_},
        {"offerId", JsonGetString(msg, "offerId", "")},
        {"accept", false},
    });
    return;
  }

  if (type == "TAKEBACK_REQUEST") {
    if (!has_snapshot_ || JsonGetUint64(msg, "matchId", 0) != match_id_) return;
    SendFrame({
        {"type", "TAKEBACK_RESPONSE"},
        {"matchId", match_id_},
        {"reqId", JsonGetString(msg, "reqId", "")},
        {"accept", false},
    });
    return;
  }

  if (type == "REMATCH_OFFER") {
    if (!has_snapshot_ || JsonGetUint64(msg, "matchId", 0) != match_id_) return;
    SendFrame({
        {"type", "REMATCH_RESPONSE"},
        {"matchId", match_id_},
        {"accept", opts_.auto_rematch},
    });
    return;
  }

  if (type == "REMATCH_START") {
    uint64_t next_mid = 0;
    if (!has_snapshot_ || !JsonHasUint64(msg, "matchId", next_mid) ||
        next_mid <= match_id_) {
      return;
    }
    CancelInFlightThink();
    pending_move_.reset();
    snapshot_req_in_flight_ = false;
    engine_halted_on_error_ = false;
    match_id_ = next_mid;
    state_epoch_ = 0;
    match_started_ = true;
    match_ended_ = false;
    const int seat = JsonGetInt(msg, "assignedSeat", assigned_seat_);
    if (seat == 1 || seat == 2) assigned_seat_ = seat;
    if (msg.contains("clocks")) {
      clocks_.LoadFromWireSnapshot(msg["clocks"]);
    } else {
      clocks_.Reset();
    }
    rules_->Reset(go_rules_);
    worker_.SubmitNewGame(MakeCurrentEngineConfig());
    MaybePlayTurn();
    return;
  }

  if (type == "MATCH_END") {
    uint64_t msg_mid = 0;
    uint64_t msg_epoch = 0;
    if (!has_snapshot_ || match_ended_ ||
        !JsonHasUint64(msg, "matchId", msg_mid) || msg_mid != match_id_ ||
        !JsonHasUint64(msg, "stateEpoch", msg_epoch) ||
        msg_epoch < state_epoch_) {
      return;
    }
    CancelInFlightThink();
    pending_move_.reset();
    state_epoch_ = msg_epoch;
    match_ended_ = true;
    match_started_ = true;
    if (msg.contains("clocks")) {
      clocks_.LoadFromWireSnapshot(msg["clocks"]);
    }
    clocks_.Stop();

    std::printf("[bridge-guest] MATCH_END reason=%s winner=%d finalPly=%d\n",
                JsonGetString(msg, "reason", "").c_str(),
                JsonGetInt(msg, "winner", 0),
                JsonGetInt(msg, "finalPly", rules_->Status().ply));
    std::fflush(stdout);

    if (opts_.on_match_end) {
      opts_.on_match_end(msg);
    }
    if (!opts_.auto_rematch) {
      Stop(true, "match_ended");
    }
    return;
  }

  if (type == "CHAT_EVENT") {
    if (msg.contains("entry") && msg["entry"].is_object()) {
      const auto& entry = msg["entry"];
      nlohmann::json arr = nlohmann::json::array({entry});
      if (JsonGetString(entry, "channel", "") == "spectator") {
        MergeChatEntries(spectator_chat_, arr, /*force_revealed=*/false);
      } else {
        MergeChatEntries(match_chat_, arr, /*force_revealed=*/true);
      }
    }
    return;
  }

  if (type == "SPECTATOR_CHAT_UNLOCK") {
    if (JsonGetUint64(msg, "matchId", 0) != match_id_) return;
    if (msg.contains("spectatorChat")) {
      MergeChatEntries(spectator_chat_, msg["spectatorChat"],
                       /*force_revealed=*/true);
    }
    return;
  }

  if (type == "ROOM_CLOSED") {
    room_closed_by_host_ = true;
    opts_.auto_reconnect = false;
    Stop(true, "room_closed_by_host");
    return;
  }

  if (type == "ERROR") {
    std::fprintf(stderr, "[bridge-guest] server ERROR code=%s msg=%s\n",
                 JsonGetString(msg, "code", "").c_str(),
                 JsonGetString(msg, "message", "").c_str());
    if (JsonGetBool(msg, "fatal", false)) {
      Stop(false, JsonGetString(msg, "code", "ERROR"));
    }
    return;
  }
}

void HeadlessGuestRunner::MaybePlayTurn() {
  if (stopped_ || !welcomed_ || !has_snapshot_ || !match_started_ ||
      match_ended_ || pending_move_.has_value() || active_think_in_flight_ ||
      engine_halted_on_error_ || !rules_) {
    return;
  }
  if (assigned_seat_ != 1 && assigned_seat_ != 2) return;

  const GameStatus st = rules_->Status();
  if (st.terminal || st.turn != assigned_seat_) return;

  std::vector<int32_t> legal = rules_->LegalMoves();
  if (legal.empty()) return;

  const int64_t t0_us = loop_.now_monotonic_us();
  const uint64_t req_mid = match_id_;
  const uint64_t req_epoch = state_epoch_;
  const int req_ply = st.ply;
  const int req_seat = assigned_seat_;

  ThinkRequest req;
  req.req_id = next_req_id_++;
  req.match_id = req_mid;
  req.state_epoch = req_epoch;
  req.ply = req_ply;
  req.turn = st.turn;
  req.side = req_seat;
  req.game_id = opts_.ticket.game_id;
  req.rows = rules_->meta().rows;
  req.cols = rules_->meta().cols;
  req.go_rules = go_rules_;
  req.move_history = rules_->History();
  req.legal_moves = legal;
  req.state_hash = st.state_hash_hex;
  req.clock_ms = clocks_.GetLiveRemainingMs(req_seat);
  req.opp_clock_ms = clocks_.GetLiveRemainingMs(3 - req_seat);
  req.inc_ms = clocks_.inc_ms();
  req.state = rules_->ExportWorkerState();

  active_think_in_flight_ = true;
  auto self = shared_from_this();
  const uint64_t tid = worker_.SubmitThink(
      std::move(req),
      [self, t0_us, req_mid, req_epoch, req_ply, req_seat](ThinkResult res) {
        self->active_think_in_flight_ = false;
        if (self->stopped_ || !self->welcomed_ || !self->match_started_ ||
            self->match_ended_ || self->pending_move_.has_value()) {
          return;
        }
        if (self->match_id_ != req_mid || self->state_epoch_ != req_epoch ||
            self->rules_->Status().ply != req_ply ||
            self->rules_->Status().turn != req_seat) {
          return;
        }

        if (!res.ok) {
          if (res.error_code == "THINK_CANCELLED") return;
          // STRICT FAILURE POLICY: NEVER auto-play legalMoves[0] fallback!
          const std::string code =
              res.error_code.empty() ? "ENGINE_ERROR" : res.error_code;
          std::fprintf(stderr,
                       "[bridge-guest] strict engine failure (%s): %s\n",
                       code.c_str(), res.error_message.c_str());
          self->engine_halted_on_error_ = true;
          if (self->opts_.on_engine_error) {
            self->opts_.on_engine_error(code, res.error_message);
          }
          return;
        }

        if (res.resign) {
          std::printf("[bridge-guest] engine resigned at ply %d\n", req_ply);
          std::fflush(stdout);
          self->SendFrame({{"type", "RESIGN"}, {"matchId", self->match_id_}});
          return;
        }

        if (!self->rules_->IsLegalMove(res.move_id)) {
          const std::string msg =
              "Engine returned illegal moveId " + std::to_string(res.move_id);
          std::fprintf(stderr, "[bridge-guest] strict illegal move: %s\n",
                       msg.c_str());
          self->engine_halted_on_error_ = true;
          if (self->opts_.on_engine_error) {
            self->opts_.on_engine_error("ILLEGAL_MOVE", msg);
          }
          return;
        }

        const int64_t elapsed_ms = std::max<int64_t>(
            0, (self->loop_.now_monotonic_us() - t0_us) / 1000);
        const int64_t pre_rem = self->clocks_.GetLiveRemainingMs(req_seat);
        const int64_t clock_rem =
            (self->clocks_.is_timed() && req_ply > 0)
                ? std::max<int64_t>(
                      0, std::max<int64_t>(0, pre_rem - elapsed_ms) +
                             self->clocks_.inc_ms())
                : self->clocks_.base_ms();

        PendingMove pm;
        pm.match_id = self->match_id_;
        pm.state_epoch = self->state_epoch_;
        pm.pre_ply = req_ply;
        pm.post_ply = req_ply + 1;
        pm.move_id = res.move_id;
        pm.pre_history_ids = self->CurrentHistoryIds();

        if (!self->rules_->ApplyMove(res.move_id)) {
          self->engine_halted_on_error_ = true;
          if (self->opts_.on_engine_error) {
            self->opts_.on_engine_error("APPLY_FAILED",
                                        "Local ApplyMove failed");
          }
          return;
        }
        const std::string post_hash = self->rules_->Status().state_hash_hex;
        self->pending_move_ = std::move(pm);
        ++self->moves_sent_count_;

        self->SendFrame({
            {"type", "MOVE"},
            {"matchId", self->match_id_},
            {"stateEpoch", self->state_epoch_},
            {"ply", req_ply + 1},
            {"moveId", res.move_id},
            {"stateHash", post_hash},
            {"clockRemainingMs", clock_rem},
            {"turnElapsedMs", elapsed_ms},
        });
      });
  if (tid == 0) {
    active_think_in_flight_ = false;
  }
}

void HeadlessGuestRunner::HandleDisconnect(uint64_t gen,
                                           std::string_view reason) {
  if (stopped_ || room_closed_by_host_ || gen != conn_gen_) return;
  ++conn_gen_;
  welcomed_ = false;
  snapshot_req_in_flight_ = false;
  CancelInFlightThink();

  if (hello_timer_ != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(hello_timer_);
    hello_timer_ = iroh::io::kInvalidTimerId;
  }

  bool is_superseded =
      (reason.find("4005") != std::string_view::npos ||
       reason.find("ERR_SESSION_SUPERSEDED") != std::string_view::npos);
  bool is_host_left =
      (reason.find("ERR_HOST_LEFT_ROOM") != std::string_view::npos);

  // recv_.read_exact fails with generic "Connection closed" BEFORE
  // conn_.on_closed fires, so inspect conn_.close_reason() directly first!
  if (conn_.valid()) {
    if (conn_.is_closed()) {
      const auto cr = conn_.close_reason();
      if (cr.error_code == err_codes::kSessionSuperseded ||
          cr.reason.find("4005") != std::string::npos ||
          cr.reason.find("ERR_SESSION_SUPERSEDED") != std::string::npos) {
        is_superseded = true;
      }
      if (cr.reason.find("ERR_HOST_LEFT_ROOM") != std::string::npos) {
        is_host_left = true;
      }
    } else {
      conn_.close(0, "disconnect");
    }
  }

  // Duplicate-tab storm halt: 4005 ERR_SESSION_SUPERSEDED MUST stop auto-reconnect!
  if (is_superseded) {
    superseded_ = true;
    Stop(false, "ERR_SESSION_SUPERSEDED");
    return;
  }
  if (is_host_left) {
    room_closed_by_host_ = true;
    Stop(true, "ERR_HOST_LEFT_ROOM");
    return;
  }
  if (!opts_.auto_reconnect || !has_snapshot_) {
    Stop(false, std::string(reason));
    return;
  }
  ScheduleReconnect();
}

void HeadlessGuestRunner::ScheduleReconnect() {
  if (stopped_ || superseded_ || reconnect_timer_ != iroh::io::kInvalidTimerId) {
    return;
  }
  if (reconnect_attempts_ >= 18) {
    Stop(false, "Exhausted reconnect attempts");
    return;
  }
  const double raw_delay = 600.0 * std::pow(1.45, reconnect_attempts_++);
  const int64_t delay_ms = opts_.test_network
                               ? 25
                               : std::min<int64_t>(10000,
                                                   static_cast<int64_t>(raw_delay));
  auto self = shared_from_this();
  reconnect_timer_ = loop_.schedule_after(delay_ms, [self]() {
    self->reconnect_timer_ = iroh::io::kInvalidTimerId;
    if (self->stopped_) return;
    self->DialHost(++self->conn_gen_);
  });
}

}  // namespace bp::bridge
