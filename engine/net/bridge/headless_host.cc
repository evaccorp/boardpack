#include "engine/net/bridge/headless_host.h"

#include <algorithm>
#include <cstdio>
#include <span>
#include <utility>

#include "engine/net/bridge/json_util.h"

namespace bp::bridge {

namespace {

constexpr size_t kMaxSpectatorQueueFrames = 64;
constexpr size_t kMaxSpectatorQueueBytes = 131072;
constexpr size_t kMaxPlayerQueueFrames = 128;
constexpr size_t kMaxPlayerQueueBytes = 512 * 1024;
constexpr int64_t kRateWindowMs = 5000;
constexpr int kRateMaxFramesPerWindow = 45;

std::string BadgeForSeatType(std::string_view st) {
  if (st == "builtin_ai") return "BoardPack AI";
  if (st == "worker_bot") return "Worker Bot";
  if (st == "native_bot") return "Native Bot";
  return "";
}

int NormalizeWinner(int w) { return (w == 1 || w == 2) ? w : 0; }

bool IsValidWireSeatType(std::string_view s) {
  return s == "human" || s == "builtin_ai" || s == "worker_bot" ||
         s == "native_bot";
}

}  // namespace

struct HeadlessHostRunner::PeerSession {
  uint64_t conn_seq = 0;
  uint64_t spec_id = 0;
  std::string role;  // "", "player", "spectator"
  std::string name;
  iroh::endpoint::Connection conn;
  iroh::endpoint::SendStream send;
  iroh::endpoint::RecvStream recv;
  iroh::io::TimerId hello_timer = iroh::io::kInvalidTimerId;

  bool closed = false;
  bool authenticated = false;
  size_t max_queue_frames = kMaxPlayerQueueFrames;
  size_t max_queue_bytes = kMaxPlayerQueueBytes;
  size_t pending_write_ops = 0;
  size_t pending_write_bytes = 0;
  size_t pending_snapshots = 0;
  int64_t last_snap_req_ms = 0;

  int64_t rate_window_start_ms = 0;
  int rate_frame_count = 0;
};

HeadlessHostRunner::HeadlessHostRunner(iroh::io::NativeEventLoop& loop,
                                       iroh::io::HttpClient& http,
                                       iroh::io::WebSocketClient& ws,
                                       EngineWorker& worker, Options opts)
    : loop_(loop),
      http_(http),
      ws_(ws),
      worker_(worker),
      opts_(std::move(opts)),
      room_id_(GenerateRandomHex(8)),
      host_seat_((opts_.host_seat == 2) ? 2 : 1),
      guest_seat_(3 - host_seat_),
      max_spectators_(opts_.allow_spectators
                          ? std::clamp(opts_.max_spectators, 1,
                                       kMaxSpectatorsLimit)
                          : 0),
      go_rules_(opts_.go_rules),
      clocks_(
          opts_.clock_cfg,
          ClockSource{
              [&loop]() { return loop.now_monotonic_us() / 1000; },
              [&loop]() { return loop.now_unix_us() / 1000; },
          }),
      chat_(opts_.policy,
            [&loop]() { return loop.now_unix_us() / 1000; }) {
  opts_.host_name = SanitizeDisplayName(opts_.host_name, "BoardPack Host Bot");
  opts_.host_seat_type =
      IsValidWireSeatType(opts_.host_seat_type) ? opts_.host_seat_type
                                                : "native_bot";
  opts_.policy = (opts_.policy == "open") ? "open" : "fair";
}

HeadlessHostRunner::~HeadlessHostRunner() { Stop(false); }

bool HeadlessHostRunner::BothSeatsAreBots(
    const GuestProfile* override_guest) const noexcept {
  if (opts_.host_seat_type == "human") return false;
  const GuestProfile* gp =
      override_guest ? override_guest
                     : (guest_profile_.has_value() ? &(*guest_profile_)
                                                   : nullptr);
  return gp != nullptr && gp->seat_type != "human";
}

std::string HeadlessHostRunner::endpoint_id_hex() const {
  if (!endpoint_.valid()) return {};
  return endpoint_.id().to_string();
}

std::vector<int32_t> HeadlessHostRunner::CurrentHistoryIds() const {
  std::vector<int32_t> ids;
  if (!rules_) return ids;
  const auto& hist = rules_->History();
  ids.reserve(hist.size());
  for (const auto& rec : hist) ids.push_back(rec.move_id);
  return ids;
}

EngineConfig HeadlessHostRunner::MakeHostEngineConfig() const {
  EngineConfig cfg = worker_.base_config();
  cfg.game_id = opts_.game_id;
  if (rules_) {
    cfg.rows = rules_->meta().rows;
    cfg.cols = rules_->meta().cols;
  }
  cfg.side = host_seat_;
  cfg.go_rules = go_rules_.empty() ? "chinese" : go_rules_;
  return cfg;
}

bool HeadlessHostRunner::Start(std::string& err_out) {
  opts_.game_id = AsciiToLower(opts_.game_id);
  auto shape = LookupKnownGameShape(opts_.game_id);
  if (!shape.has_value()) {
    err_out = "Unknown gameId: " + opts_.game_id;
    return false;
  }
  auto gr_opt = ValidateAndNormalizeGoRules(opts_.go_rules, opts_.game_id,
                                            err_out);
  if (!gr_opt.has_value()) {
    return false;
  }
  go_rules_ = *gr_opt;
  if (!ValidateClockConfig(opts_.clock_cfg, err_out)) {
    return false;
  }

  rules_ = CreateGameRules(opts_.game_id, go_rules_);
  if (!rules_) {
    err_out = "Failed to initialize GameRulesEngine for " + opts_.game_id;
    return false;
  }

  iroh::quic::QuicTransportConfig qcfg;
  qcfg.max_concurrent_bidi_streams = 2;
  qcfg.max_concurrent_uni_streams = 0;
  qcfg.max_datagram_frame_size = 0;
  qcfg.initial_max_stream_data = 128ULL * 1024ULL;
  qcfg.initial_max_data = 256ULL * 1024ULL;
  qcfg.enable_0rtt = false;

  const auto sk = iroh::base::SecretKey::generate();
  std::vector<std::vector<uint8_t>> alpns = {
      std::vector<uint8_t>(kMatchAlpn.begin(), kMatchAlpn.end()),
  };
  auto builder =
      iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
          .secret_key(sk)
          .alpns(std::move(alpns))
          .transport_config(qcfg);

  if (opts_.test_network) {
    builder.relay_mode(iroh::endpoint::RelayMode::disabled());
    builder.net_report_config(iroh::net::net_report::NetReportConfig::minimal());
    auto tr = opts_.test_network->create_transport(sk.public_key());
    if (tr.is_err()) {
      err_out = "TestNetwork::create_transport failed: " + tr.error().message;
      return false;
    }
    builder.add_custom_transport(tr.value());
    builder.address_lookup(opts_.test_network->address_lookup());
  } else {
    const std::string expanded_relay = ExpandRelayFlagPreset(opts_.relay_spec);
    if (expanded_relay.empty()) {
      builder.relay_mode(iroh::endpoint::RelayMode::default_mode());
      builder.min_relay_protocol_version(iroh::relay::ProtocolVersion::V3);
      if (opts_.enable_pkarr) {
        pkarr_publisher_ = std::make_shared<iroh::net::PkarrPublisher>(
            sk, &http_, &loop_, iroh::net::PkarrPublisherOptions::n0_prod());
        builder.address_lookup(pkarr_publisher_);
      }
    } else {
      ValidatedRelayInfo rinfo;
      if (!ValidateRelayUrl(expanded_relay, rinfo, err_out)) {
        return false;
      }
      pinned_relay_ = rinfo;
      builder.relay_mode(
          iroh::endpoint::RelayMode::custom_urls({rinfo.url}));
      if (rinfo.is_official_n0) {
        builder.min_relay_protocol_version(iroh::relay::ProtocolVersion::V3);
        if (opts_.enable_pkarr) {
          auto pub_opts = rinfo.is_staging_n0
                              ? iroh::net::PkarrPublisherOptions::n0_staging()
                              : iroh::net::PkarrPublisherOptions::n0_prod();
          pkarr_publisher_ = std::make_shared<iroh::net::PkarrPublisher>(
              sk, &http_, &loop_, std::move(pub_opts));
          builder.address_lookup(pkarr_publisher_);
        }
      } else {
        // Custom non-n0 relay: minimal net report and zero Pkarr publishing.
        builder.net_report_config(
            iroh::net::net_report::NetReportConfig::minimal());
      }
    }
  }

  auto ep_res = builder.bind(loop_, http_, ws_);
  if (ep_res.is_err()) {
    if (pkarr_publisher_) pkarr_publisher_->stop();
    err_out = "Endpoint::bind failed: " + ep_res.error().message;
    return false;
  }
  endpoint_ = std::move(ep_res.value());
  closed_ = false;
  online_ready_ = false;

  RunAcceptLoop();

  if (opts_.test_network) {
    OnEndpointOnline();
  } else {
    auto self = shared_from_this();
    endpoint_.online([self]() {
      if (self->closed_ || self->online_ready_) return;
      self->OnEndpointOnline();
    });
  }
  return true;
}

void HeadlessHostRunner::OnEndpointOnline() {
  if (closed_ || online_ready_) return;
  online_ready_ = true;

  std::string relay_url = "https://use1-1.relay.n0.iroh.link/";
  bool is_official_n0 = true;
  if (auto st = endpoint_.home_relay_status(); st.has_value()) {
    ValidatedRelayInfo rinfo;
    std::string dummy_err;
    if (ValidateRelayUrl(st->url.as_str(), rinfo, dummy_err)) {
      relay_url = rinfo.canonical_https_url;
      is_official_n0 = rinfo.is_official_n0;
    }
  } else if (pinned_relay_.has_value()) {
    relay_url = pinned_relay_->canonical_https_url;
    is_official_n0 = pinned_relay_->is_official_n0;
  }

  MatchInviteTicket spec;
  spec.game_id = opts_.game_id;
  spec.rows = rules_->meta().rows;
  spec.cols = rules_->meta().cols;
  spec.endpoint_id_hex = endpoint_.id().to_string();
  spec.relay_url = relay_url;
  spec.is_official_n0 = is_official_n0;
  spec.enable_pkarr = is_official_n0 && opts_.enable_pkarr && !opts_.test_network;
  spec.host_name = opts_.host_name;
  spec.policy = opts_.policy;
  spec.allow_spectators = opts_.allow_spectators;
  spec.max_spectators = max_spectators_;
  spec.allow_ai_seats = opts_.allow_ai_seats;
  spec.clock_cfg = opts_.clock_cfg;
  spec.go_rules = go_rules_;

  std::string err;
  auto tok_opt = EncodeMatchTicket(spec, err);
  if (!tok_opt.has_value()) {
    std::fprintf(stderr, "[bridge-host] failed to encode ticket: %s\n",
                 err.c_str());
    Stop(false);
    return;
  }
  ticket_ = std::move(*tok_opt);

  if (opts_.print_ticket) {
    std::printf("[bridge-host] Hosting %s (seat=%d, engine=%s, relay=%s)\n",
                opts_.game_id.c_str(), host_seat_,
                worker_.engine_name().c_str(), relay_url.c_str());
    std::printf("%s\n", ticket_.c_str());
    std::printf("#join=%s\n", ticket_.c_str());
    std::fflush(stdout);
  }
  if (opts_.on_ready) {
    opts_.on_ready(ticket_);
  }
}

void HeadlessHostRunner::Stop(bool notify_closed) {
  if (closed_) return;
  closed_ = true;
  ClearTurnTimers();
  CancelHostThink();

  if (notify_closed) {
    const nlohmann::json close_frame = {
        {"type", "ROOM_CLOSED"},
        {"matchId", match_id_},
        {"bySeat", host_seat_},
        {"hostName", opts_.host_name},
        {"reason", "host_left"},
    };
    if (guest_peer_ && !guest_peer_->closed) {
      EnqueueToPeer(guest_peer_, close_frame);
    }
    for (const auto& [_, sp] : spectators_) {
      if (sp && !sp->closed) EnqueueToPeer(sp, close_frame);
    }
  }

  const std::string close_reason =
      notify_closed ? "ERR_HOST_LEFT_ROOM" : "Host closed room";
  if (guest_peer_) {
    guest_peer_->closed = true;
    if (guest_peer_->hello_timer != iroh::io::kInvalidTimerId) {
      loop_.cancel_timer(guest_peer_->hello_timer);
      guest_peer_->hello_timer = iroh::io::kInvalidTimerId;
    }
    if (guest_peer_->conn.valid() && !guest_peer_->conn.is_closed()) {
      guest_peer_->conn.close(err_codes::kRoomClosed, close_reason);
    }
    guest_peer_.reset();
  }

  std::vector<uint64_t> spec_ids;
  spec_ids.reserve(spectators_.size());
  for (const auto& [id, _] : spectators_) spec_ids.push_back(id);
  for (uint64_t id : spec_ids) {
    RemoveSpectator(id, err_codes::kRoomClosed, close_reason);
  }
  spectators_.clear();

  if (pkarr_publisher_) {
    pkarr_publisher_->stop();
    pkarr_publisher_.reset();
  }
  if (endpoint_.valid() && !endpoint_.is_closed()) {
    endpoint_.close();
  }
  if (opts_.on_stopped) {
    opts_.on_stopped();
  }
}

void HeadlessHostRunner::CancelHostThink() {
  host_think_in_flight_ = false;
  worker_.CancelActiveThink();
}

bool HeadlessHostRunner::StartMatch() {
  if (closed_ || match_ended_ || !guest_profile_.has_value() ||
      guest_left_permanently_ || match_started_) {
    return false;
  }
  match_started_ = true;
  const nlohmann::json start_frame = {
      {"type", "MATCH_START"},
      {"matchId", match_id_},
      {"stateEpoch", state_epoch_},
      {"seats", BuildSeatsDescriptor()},
      {"clocks", clocks_.Snapshot()},
  };
  if (guest_peer_) EnqueueToPeer(guest_peer_, start_frame);
  for (const auto& [_, sp] : spectators_) {
    EnqueueToPeer(sp, start_frame);
  }
  RescheduleTimers();
  MaybePlayHostBotTurn();
  return true;
}

bool HeadlessHostRunner::ApplyAuthoritativeTakeback(int target_ply) {
  if (closed_ || match_ended_ || !rules_) return false;
  std::vector<int32_t> ids = CurrentHistoryIds();
  const int cur_ply = static_cast<int>(ids.size());
  if (target_ply < 0 || target_ply >= cur_ply) return false;

  if (auto_pass_timer_ != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(auto_pass_timer_);
    auto_pass_timer_ = iroh::io::kInvalidTimerId;
  }
  CancelHostThink();
  host_engine_halted_ = false;

  ids.resize(static_cast<size_t>(target_ply));
  rules_->Reset(go_rules_);
  if (!rules_->ReplayHistory(ids)) return false;
  worker_.SubmitSyncHistory(rules_->History());

  const GameStatus st = rules_->Status();
  const nlohmann::json clocks_snap =
      clocks_.RestoreOnTakeback(cur_ply, target_ply, st.turn);
  ++state_epoch_;

  const nlohmann::json applied_frame = {
      {"type", "TAKEBACK_APPLIED"},
      {"matchId", match_id_},
      {"stateEpoch", state_epoch_},
      {"bySeat", guest_seat_},
      {"targetPly", target_ply},
      {"turn", st.turn},
      {"stateHash", st.state_hash_hex},
      {"clocks", clocks_snap},
  };
  if (guest_peer_) EnqueueToPeer(guest_peer_, applied_frame);
  for (const auto& [_, sp] : spectators_) {
    EnqueueToPeer(sp, applied_frame);
  }
  RescheduleTimers();
  MaybePlayHostBotTurn();
  return true;
}

void HeadlessHostRunner::RunAcceptLoop() {
  if (closed_ || !endpoint_.valid()) return;
  auto self = shared_from_this();
  endpoint_.accept(
      [self](std::optional<iroh::endpoint::Incoming> incoming_opt) {
        if (self->closed_ || !incoming_opt.has_value()) return;
        // Re-arm accept loop immediately so concurrent peers never HoL-block!
        self->RunAcceptLoop();

        iroh::endpoint::Incoming inc = std::move(*incoming_opt);
        inc.accept(
            [self](iroh::Result<iroh::endpoint::Connection,
                                iroh::endpoint::ConnectError>
                       res) {
              if (res.is_err()) return;
              if (self->closed_) {
                res.value().close(err_codes::kRoomClosed, "Room closed");
                return;
              }
              self->HandleAcceptedConn(std::move(res.value()));
            });
      });
}

void HeadlessHostRunner::HandleAcceptedConn(iroh::endpoint::Connection conn) {
  auto peer = std::make_shared<PeerSession>();
  peer->conn_seq = next_conn_seq_++;
  peer->conn = std::move(conn);

  auto self = shared_from_this();
  peer->hello_timer = loop_.schedule_after(kHelloTimeoutMs, [self, peer]() {
    peer->hello_timer = iroh::io::kInvalidTimerId;
    if (self->closed_ || peer->closed || peer->authenticated) return;
    peer->closed = true;
    peer->conn.close(err_codes::kHelloTimeout, "HELLO timeout");
  });

  peer->conn.accept_bi(
      [self, peer](iroh::Result<std::pair<iroh::endpoint::SendStream,
                                          iroh::endpoint::RecvStream>,
                                iroh::quic::StreamError>
                       res) {
        if (self->closed_ || peer->closed) return;
        if (res.is_err()) {
          if (peer->hello_timer != iroh::io::kInvalidTimerId) {
            self->loop_.cancel_timer(peer->hello_timer);
            peer->hello_timer = iroh::io::kInvalidTimerId;
          }
          peer->closed = true;
          peer->conn.close(err_codes::kSchemaInvalid, "accept_bi_failed");
          return;
        }
        auto [send, recv] = std::move(res.value());
        peer->send = std::move(send);
        peer->recv = std::move(recv);

        peer->recv.read_exact(
            4,
            [self, peer](
                iroh::Result<std::vector<uint8_t>, iroh::quic::StreamError>
                    hres) {
              if (self->closed_ || peer->closed) return;
              if (hres.is_err()) {
                if (peer->hello_timer != iroh::io::kInvalidTimerId) {
                  self->loop_.cancel_timer(peer->hello_timer);
                  peer->hello_timer = iroh::io::kInvalidTimerId;
                }
                peer->closed = true;
                peer->conn.close(err_codes::kSchemaInvalid, "handshake_eof");
                return;
              }
              auto len_opt = ValidateQuicFrameLength(hres.value());
              if (!len_opt.has_value()) {
                if (peer->hello_timer != iroh::io::kInvalidTimerId) {
                  self->loop_.cancel_timer(peer->hello_timer);
                  peer->hello_timer = iroh::io::kInvalidTimerId;
                }
                peer->closed = true;
                peer->conn.close(err_codes::kFrameSize, "ERR_FRAME_SIZE");
                return;
              }
              peer->recv.read_exact(
                  *len_opt,
                  [self, peer](iroh::Result<std::vector<uint8_t>,
                                            iroh::quic::StreamError>
                                   bres) {
                    if (peer->hello_timer != iroh::io::kInvalidTimerId) {
                      self->loop_.cancel_timer(peer->hello_timer);
                      peer->hello_timer = iroh::io::kInvalidTimerId;
                    }
                    if (self->closed_ || peer->closed) return;
                    if (bres.is_err()) {
                      peer->closed = true;
                      peer->conn.close(err_codes::kSchemaInvalid,
                                       "handshake_body_eof");
                      return;
                    }
                    const auto& b = bres.value();
                    const std::string text(
                        reinterpret_cast<const char*>(b.data()), b.size());
                    const nlohmann::json msg = nlohmann::json::parse(
                        text, nullptr, /*allow_exceptions=*/false);
                    if (msg.is_discarded() || !msg.is_object()) {
                      peer->closed = true;
                      peer->conn.close(err_codes::kSchemaInvalid,
                                       "ERR_SCHEMA_INVALID");
                      return;
                    }
                    self->HandleInitialFrame(peer, msg);
                  });
            });
      });
}

void HeadlessHostRunner::HandleInitialFrame(
    const std::shared_ptr<PeerSession>& peer, const nlohmann::json& first_msg) {
  if (closed_ || peer->closed) return;
  const std::string type = JsonGetString(first_msg, "type", "");
  const int proto = JsonGetInt(first_msg, "proto", 0);

  if (type == "PROBE" && proto == 1) {
    if (JsonGetString(first_msg, "gameId", "") != opts_.game_id ||
        JsonGetInt(first_msg, "R", 0) != rules_->meta().rows ||
        JsonGetInt(first_msg, "C", 0) != rules_->meta().cols) {
      SendFatalAndClose(peer, "GAME_MISMATCH",
                        "Room is running " + opts_.game_id + ".",
                        err_codes::kSchemaInvalid);
      return;
    }
    HandleProbe(peer);
    return;
  }

  if (type != "HELLO" || proto != 1) {
    SendFatalAndClose(peer, "BAD_HELLO", "Expected HELLO v1 frame.",
                      err_codes::kSchemaInvalid);
    return;
  }
  if (JsonGetString(first_msg, "gameId", "") != opts_.game_id ||
      JsonGetInt(first_msg, "R", 0) != rules_->meta().rows ||
      JsonGetInt(first_msg, "C", 0) != rules_->meta().cols) {
    SendFatalAndClose(peer, "GAME_MISMATCH",
                      "Room is running " + opts_.game_id + ".",
                      err_codes::kSchemaInvalid);
    return;
  }

  const std::string role = JsonGetString(first_msg, "role", "");
  if (role == "spectator") {
    AttachSpectator(peer, first_msg);
  } else if (role == "player") {
    AttachPlayer(peer, first_msg);
  } else {
    SendFatalAndClose(peer, "INVALID_ROLE", "Invalid role in HELLO.",
                      err_codes::kSchemaInvalid);
  }
}

void HeadlessHostRunner::HandleProbe(const std::shared_ptr<PeerSession>& peer) {
  peer->closed = true;
  std::vector<uint8_t> frame;
  const nlohmann::json status = {
      {"type", "ROOM_STATUS"},
      {"proto", 1},
      {"roomId", room_id_},
      {"gameId", opts_.game_id},
      {"roomFull", !guest_session_token_.empty()},
      {"allowSpectators", opts_.allow_spectators},
      {"spectatorCount", static_cast<int>(spectators_.size())},
      {"maxSpectators", max_spectators_},
      {"matchStarted", match_started_},
      {"matchEnded", match_ended_},
      {"seats", BuildSeatsDescriptor()},
  };
  if (!EncodeQuicFrame(status, frame)) {
    peer->conn.close(0, "probe_done");
    return;
  }
  auto self = shared_from_this();
  const int64_t close_delay = opts_.test_network ? 10 : 150;
  peer->send.write_all(
      std::move(frame),
      [self, peer, close_delay](iroh::Result<void, iroh::quic::StreamError>) {
        (void)peer->send.finish();
        self->loop_.schedule_after(close_delay, [peer]() {
          if (peer->conn.valid() && !peer->conn.is_closed()) {
            peer->conn.close(0, "probe_done");
          }
        });
      });
}

void HeadlessHostRunner::SendFatalAndClose(
    const std::shared_ptr<PeerSession>& peer, std::string_view code,
    std::string_view message, uint64_t close_code) {
  peer->closed = true;
  std::vector<uint8_t> frame;
  const std::string code_str(code);
  const nlohmann::json err = {
      {"type", "ERROR"},
      {"code", code_str},
      {"message", std::string(message)},
      {"fatal", true},
  };
  if (!EncodeQuicFrame(err, frame)) {
    peer->conn.close(close_code, code_str);
    return;
  }
  auto self = shared_from_this();
  const int64_t close_delay = opts_.test_network ? 10 : 150;
  peer->send.write_all(
      std::move(frame),
      [self, peer, close_code, code_str,
       close_delay](iroh::Result<void, iroh::quic::StreamError>) {
        (void)peer->send.finish();
        self->loop_.schedule_after(close_delay, [peer, close_code, code_str]() {
          if (peer->conn.valid() && !peer->conn.is_closed()) {
            peer->conn.close(close_code, code_str);
          }
        });
      });
}

void HeadlessHostRunner::AttachSpectator(
    const std::shared_ptr<PeerSession>& peer, const nlohmann::json& hello) {
  if (!opts_.allow_spectators) {
    SendFatalAndClose(peer, "SPECTATORS_DISABLED",
                      "Host disabled spectators for this room.",
                      err_codes::kRoomClosed);
    return;
  }
  if (static_cast<int>(spectators_.size()) >= max_spectators_) {
    SendFatalAndClose(peer, "SPECTATOR_CAP", "Spectator lounge full.",
                      err_codes::kRoomClosed);
    return;
  }

  const uint64_t spec_id = next_spec_id_++;
  peer->authenticated = true;
  peer->spec_id = spec_id;
  peer->role = "spectator";
  peer->name = SanitizeDisplayName(JsonGetString(hello, "name", ""), "Anonymous");
  peer->max_queue_frames = kMaxSpectatorQueueFrames;
  peer->max_queue_bytes = kMaxSpectatorQueueBytes;

  const nlohmann::json snap = BuildRoomSnapshot(
      "spectator", 0, /*include_session_token=*/false, spectators_.size() + 1);
  std::vector<uint8_t> snap_frame;
  if (!EncodeQuicFrame(snap, snap_frame)) {
    SendFatalAndClose(peer, "INTERNAL_ERROR", "Snapshot encode failed.",
                      err_codes::kSchemaInvalid);
    return;
  }

  spectators_.emplace(spec_id, peer);
  EnqueueEncodedToPeer(peer, std::move(snap_frame), /*is_snapshot=*/true);
  BroadcastRoomMeta();

  auto self = shared_from_this();
  peer->conn.on_closed([self, spec_id](const iroh::quic::CloseReason&) {
    self->RemoveSpectator(spec_id, 0, "closed");
  });
  ReadPeerLoop(peer);
}

void HeadlessHostRunner::RemoveSpectator(uint64_t spec_id, uint64_t app_code,
                                         std::string_view reason) {
  auto it = spectators_.find(spec_id);
  if (it == spectators_.end()) return;
  auto sp = std::move(it->second);
  spectators_.erase(it);
  sp->closed = true;
  if (app_code != 0 && sp->conn.valid() && !sp->conn.is_closed()) {
    sp->conn.close(app_code, reason);
  }
  if (!closed_) {
    BroadcastRoomMeta();
  }
}

void HeadlessHostRunner::AttachPlayer(const std::shared_ptr<PeerSession>& peer,
                                      const nlohmann::json& hello) {
  const bool has_wire_seat_type =
      hello.contains("seatType") && hello["seatType"].is_string();
  const std::string raw_seat_type = JsonGetString(hello, "seatType", "human");
  const std::string req_seat_type =
      IsValidWireSeatType(raw_seat_type) ? raw_seat_type : "human";

  const std::string resume_tok = JsonGetString(hello, "resumeToken", "");
  const bool is_reconnecting =
      !guest_session_token_.empty() &&
      ConstantTimeEquals(resume_tok, guest_session_token_);

  if (!guest_session_token_.empty() && !is_reconnecting) {
    SendFatalAndClose(
        peer, "ROOM_FULL",
        "Opponent seat is already claimed. Join as Spectator instead.",
        err_codes::kRoomClosed);
    return;
  }

  const std::string next_token =
      is_reconnecting ? guest_session_token_ : GenerateRandomHex(16);
  const std::string next_ep_id = peer->conn.remote_id().to_string();

  GuestProfile next_profile;
  if (!is_reconnecting) {
    next_profile.name =
        SanitizeDisplayName(JsonGetString(hello, "name", ""), "Challenger");
    next_profile.seat_type = req_seat_type;
  } else {
    // Preserve Guest's bot seatType across reconnects (never reset to "human"
    // if HELLO omits seatType, and lock seatType once ply > 0).
    const int ply_now = rules_->Status().ply;
    const std::string cur_type =
        guest_profile_.has_value() ? guest_profile_->seat_type : "human";
    const std::string cur_name =
        guest_profile_.has_value() ? guest_profile_->name : "Challenger";
    const std::string raw_name = JsonGetString(hello, "name", "");
    next_profile.name =
        raw_name.empty() ? cur_name : SanitizeDisplayName(raw_name, cur_name);
    next_profile.seat_type =
        (!match_started_ && ply_now == 0 && !match_ended_ &&
         has_wire_seat_type && IsValidWireSeatType(raw_seat_type))
            ? raw_seat_type
            : cur_type;
  }

  if (!opts_.allow_ai_seats && next_profile.seat_type != "human") {
    SendFatalAndClose(peer, "AI_SEATS_DISABLED",
                      "Host disabled AI and Bot seats for this room.",
                      err_codes::kSchemaInvalid);
    return;
  }

  // If both seats are now filled by bots, reveal any lobby spectator chat
  // immediately so the joining/reconnecting bot Guest receives it in ROOM_SNAPSHOT.
  if (BothSeatsAreBots(&next_profile)) {
    (void)chat_.RevealPendingSpectatorChat(match_id_);
  }

  const int ply_now = rules_->Status().ply;
  const bool next_match_started =
      !is_reconnecting ? (!opts_.wait_start)
                       : ((ply_now > 0) ? true : match_started_);

  const nlohmann::json snap = BuildRoomSnapshot(
      "player", guest_seat_, /*include_session_token=*/true, std::nullopt,
      &next_profile, /*override_guest_connected=*/true, next_match_started,
      next_token);
  std::vector<uint8_t> snap_frame;
  if (!EncodeQuicFrame(snap, snap_frame)) {
    SendFatalAndClose(peer, "INTERNAL_ERROR", "Snapshot encode failed.",
                      err_codes::kSchemaInvalid);
    return;
  }

  if (is_reconnecting && guest_peer_) {
    // Evict older dangling/duplicated connection with 4005 ERR_SESSION_SUPERSEDED!
    auto old_peer = std::move(guest_peer_);
    guest_peer_.reset();
    old_peer->closed = true;
    if (old_peer->conn.valid() && !old_peer->conn.is_closed()) {
      old_peer->conn.close(err_codes::kSessionSuperseded,
                           "ERR_SESSION_SUPERSEDED");
    }
  }

  guest_session_token_ = next_token;
  guest_endpoint_id_ = next_ep_id;
  guest_profile_ = next_profile;
  guest_left_permanently_ = false;
  match_started_ = next_match_started;

  peer->authenticated = true;
  peer->role = "player";
  peer->name = next_profile.name;
  peer->max_queue_frames = kMaxPlayerQueueFrames;
  peer->max_queue_bytes = kMaxPlayerQueueBytes;
  guest_peer_ = peer;

  EnqueueEncodedToPeer(peer, std::move(snap_frame), /*is_snapshot=*/true);
  BroadcastRoomMeta();
  RescheduleTimers();

  const uint64_t seq = peer->conn_seq;
  auto self = shared_from_this();
  peer->conn.on_closed([self, seq](const iroh::quic::CloseReason& r) {
    if (r.reason.find("ERR_PEER_LEFT") != std::string::npos &&
        !self->guest_left_permanently_) {
      self->HandleGuestPeerLeft(seq);
    } else {
      self->DisconnectGuestPeer(seq, 0, "closed");
    }
  });

  ReadPeerLoop(peer);
  MaybePlayHostBotTurn();
}

void HeadlessHostRunner::DisconnectGuestPeer(uint64_t conn_seq,
                                             uint64_t app_code,
                                             std::string_view reason,
                                             bool silent) {
  if (!guest_peer_ || guest_peer_->conn_seq != conn_seq) return;
  if (app_code == 0 && !silent && !guest_left_permanently_ &&
      reason != "peer_leave" && guest_peer_->conn.valid() &&
      guest_peer_->conn.is_closed() &&
      guest_peer_->conn.close_reason().reason.find("ERR_PEER_LEFT") !=
          std::string::npos) {
    HandleGuestPeerLeft(conn_seq);
    return;
  }
  auto gp = std::move(guest_peer_);
  guest_peer_.reset();
  gp->closed = true;
  if (app_code != 0 && gp->conn.valid() && !gp->conn.is_closed()) {
    gp->conn.close(app_code, reason);
  }
  if (!closed_ && !silent) {
    BroadcastRoomMeta();
  }
}

void HeadlessHostRunner::HandleGuestPeerLeft(uint64_t conn_seq) {
  if (!guest_peer_ || guest_peer_->conn_seq != conn_seq) return;
  guest_left_permanently_ = true;
  const nlohmann::json left_frame = {
      {"type", "PEER_LEFT"},
      {"matchId", match_id_},
      {"seat", guest_seat_},
      {"name", guest_profile_.has_value() ? guest_profile_->name : "Opponent"},
      {"reason", "left"},
  };
  for (const auto& [_, sp] : spectators_) {
    EnqueueToPeer(sp, left_frame);
  }
  DisconnectGuestPeer(conn_seq, 0, "peer_leave", /*silent=*/false);
}

void HeadlessHostRunner::EnqueueToPeer(
    const std::shared_ptr<PeerSession>& peer, const nlohmann::json& msg,
    bool is_snapshot) {
  if (!peer || peer->closed) return;
  std::vector<uint8_t> frame;
  if (!EncodeQuicFrame(msg, frame)) return;
  EnqueueEncodedToPeer(peer, std::move(frame), is_snapshot);
}

void HeadlessHostRunner::EnqueueEncodedToPeer(
    const std::shared_ptr<PeerSession>& peer, std::vector<uint8_t> frame,
    bool is_snapshot) {
  if (!peer || peer->closed || !peer->send.valid()) return;
  const size_t frame_bytes = frame.size();
  if (peer->pending_write_ops >= peer->max_queue_frames ||
      frame_bytes > peer->max_queue_bytes - peer->pending_write_bytes) {
    if (peer->role == "spectator") {
      RemoveSpectator(peer->spec_id, err_codes::kSlowSpectator,
                      "ERR_SLOW_SPECTATOR");
    } else {
      DisconnectGuestPeer(peer->conn_seq, err_codes::kRateLimit,
                          "ERR_WRITE_QUEUE_OVERFLOW");
    }
    return;
  }

  ++peer->pending_write_ops;
  peer->pending_write_bytes += frame_bytes;
  if (is_snapshot) ++peer->pending_snapshots;

  auto self = shared_from_this();
  peer->send.write_all(
      std::move(frame),
      [self, peer, frame_bytes,
       is_snapshot](iroh::Result<void, iroh::quic::StreamError> res) {
        if (peer->pending_write_ops > 0) --peer->pending_write_ops;
        if (peer->pending_write_bytes >= frame_bytes) {
          peer->pending_write_bytes -= frame_bytes;
        } else {
          peer->pending_write_bytes = 0;
        }
        if (is_snapshot && peer->pending_snapshots > 0) {
          --peer->pending_snapshots;
        }
        if (res.is_err() && !peer->closed && !self->closed_) {
          if (peer->role == "spectator") {
            self->RemoveSpectator(peer->spec_id, 0, "write_err");
          } else {
            self->DisconnectGuestPeer(peer->conn_seq, 0, "write_err");
          }
        }
      });
}

void HeadlessHostRunner::EnqueueSnapshotWithCooldown(
    const std::shared_ptr<PeerSession>& peer) {
  if (!peer || peer->closed) return;
  const int64_t now_ms = loop_.now_monotonic_us() / 1000;
  if (peer->pending_snapshots > 0 ||
      (peer->last_snap_req_ms > 0 &&
       (now_ms - peer->last_snap_req_ms) < kReqSnapshotCooldownMs)) {
    return;
  }
  peer->last_snap_req_ms = now_ms;
  const nlohmann::json snap = BuildRoomSnapshot(
      peer->role, peer->role == "player" ? guest_seat_ : 0, false);
  EnqueueToPeer(peer, snap, /*is_snapshot=*/true);
}

void HeadlessHostRunner::ReadPeerLoop(
    const std::shared_ptr<PeerSession>& peer) {
  if (closed_ || !peer || peer->closed) return;
  auto self = shared_from_this();
  peer->recv.read_exact(
      4,
      [self, peer](
          iroh::Result<std::vector<uint8_t>, iroh::quic::StreamError> hres) {
        if (self->closed_ || peer->closed) return;
        if (hres.is_err()) {
          if (peer->role == "spectator") {
            self->RemoveSpectator(peer->spec_id, 0, "stream_closed");
          } else {
            self->DisconnectGuestPeer(peer->conn_seq, 0, "stream_closed");
          }
          return;
        }
        auto len_opt = ValidateQuicFrameLength(hres.value());
        if (!len_opt.has_value()) {
          if (peer->role == "spectator") {
            self->RemoveSpectator(peer->spec_id, err_codes::kFrameSize,
                                  "FRAME_SIZE");
          } else {
            self->DisconnectGuestPeer(peer->conn_seq, err_codes::kFrameSize,
                                      "FRAME_SIZE");
          }
          return;
        }
        peer->recv.read_exact(
            *len_opt,
            [self, peer](
                iroh::Result<std::vector<uint8_t>, iroh::quic::StreamError>
                    bres) {
              if (self->closed_ || peer->closed) return;
              if (bres.is_err()) {
                if (peer->role == "spectator") {
                  self->RemoveSpectator(peer->spec_id, 0, "stream_closed");
                } else {
                  self->DisconnectGuestPeer(peer->conn_seq, 0, "stream_closed");
                }
                return;
              }
              const auto& b = bres.value();
              const std::string text(reinterpret_cast<const char*>(b.data()),
                                     b.size());
              const nlohmann::json msg = nlohmann::json::parse(
                  text, nullptr, /*allow_exceptions=*/false);
              if (msg.is_discarded() || !msg.is_object()) {
                if (peer->role == "spectator") {
                  self->RemoveSpectator(peer->spec_id,
                                        err_codes::kSchemaInvalid,
                                        "SCHEMA_INVALID");
                } else {
                  self->DisconnectGuestPeer(peer->conn_seq,
                                            err_codes::kSchemaInvalid,
                                            "SCHEMA_INVALID");
                }
                return;
              }
              self->HandlePeerMessage(peer, msg);
              if (!self->closed_ && !peer->closed) {
                self->ReadPeerLoop(peer);
              }
            });
      });
}

void HeadlessHostRunner::HandlePeerMessage(
    const std::shared_ptr<PeerSession>& peer, const nlohmann::json& msg) {
  if (closed_ || peer->closed) return;
  if (peer->role == "player" &&
      (!guest_peer_ || guest_peer_->conn_seq != peer->conn_seq)) {
    return;
  }
  if (peer->role == "spectator" &&
      spectators_.find(peer->spec_id) == spectators_.end()) {
    return;
  }

  const int64_t now_ms = loop_.now_monotonic_us() / 1000;
  if (now_ms - peer->rate_window_start_ms > kRateWindowMs) {
    peer->rate_window_start_ms = now_ms;
    peer->rate_frame_count = 0;
  }
  if (++peer->rate_frame_count > kRateMaxFramesPerWindow) {
    if (peer->role == "spectator") {
      RemoveSpectator(peer->spec_id, err_codes::kRateLimit, "RATE_LIMIT");
    } else {
      DisconnectGuestPeer(peer->conn_seq, err_codes::kRateLimit, "RATE_LIMIT");
    }
    return;
  }

  if (JsonGetString(msg, "type", "") == "HELLO") {
    if (peer->role == "spectator") {
      RemoveSpectator(peer->spec_id, err_codes::kDuplicateHello,
                      "DUPLICATE_HELLO");
    } else {
      DisconnectGuestPeer(peer->conn_seq, err_codes::kDuplicateHello,
                          "DUPLICATE_HELLO");
    }
    return;
  }

  if (peer->role == "spectator") {
    HandleSpectatorFrame(peer, msg);
  } else {
    HandleGuestFrame(peer, msg);
  }
}

void HeadlessHostRunner::HandleSpectatorFrame(
    const std::shared_ptr<PeerSession>& spec, const nlohmann::json& msg) {
  const std::string type = JsonGetString(msg, "type", "");
  if (type == "CHAT") {
    auto res = chat_.AcceptIncomingChat(
        FairPlayChatStore::PeerMeta{
            "spec:" + std::to_string(spec->spec_id),
            "spectator",
            0,
            spec->name,
        },
        JsonGetString(msg, "channel", ""), JsonGetString(msg, "text", ""),
        match_id_, match_ended_, BothSeatsAreBots());
    if (!res.ok) {
      EnqueueToPeer(spec, {
                              {"type", "ERROR"},
                              {"code", res.error_code},
                              {"message", res.error_message},
                              {"fatal", false},
                          });
      return;
    }
    const nlohmann::json ev = {{"type", "CHAT_EVENT"}, {"entry", res.entry}};
    if (res.forward_to_players && guest_peer_) {
      EnqueueToPeer(guest_peer_, ev);
    }
    if (res.forward_to_spectators) {
      for (const auto& [_, sp] : spectators_) EnqueueToPeer(sp, ev);
    }
  } else if (type == "REQ_SNAPSHOT") {
    EnqueueSnapshotWithCooldown(spec);
  } else {
    EnqueueToPeer(
        spec,
        {
            {"type", "ERROR"},
            {"code", "SPECTATOR_READONLY"},
            {"message", "Spectators cannot send match control frames."},
            {"fatal", false},
        });
  }
}

void HeadlessHostRunner::HandleGuestFrame(
    const std::shared_ptr<PeerSession>& guest, const nlohmann::json& msg) {
  if (!guest_peer_ || guest_peer_->conn_seq != guest->conn_seq) return;
  const std::string type = JsonGetString(msg, "type", "");

  if (type == "MOVE") {
    (void)ProcessMoveFromSeat(guest_seat_, msg, /*is_remote=*/true, guest);
  } else if (type == "RESIGN") {
    ProcessResign(guest_seat_, JsonGetUint64(msg, "matchId", 0));
  } else if (type == "DRAW_OFFER") {
    if (!match_ended_ && JsonGetUint64(msg, "matchId", 0) == match_id_) {
      EnqueueToPeer(guest, {
                               {"type", "DRAW_RESPONSE"},
                               {"matchId", match_id_},
                               {"offerId", GenerateRandomHex(6)},
                               {"bySeat", host_seat_},
                               {"accept", false},
                           });
    }
  } else if (type == "DRAW_RESPONSE" || type == "TAKEBACK_RESPONSE") {
    // Headless Host bot never initiates draw or takeback requests.
  } else if (type == "TAKEBACK_REQUEST") {
    if (!match_ended_ && JsonGetUint64(msg, "matchId", 0) == match_id_) {
      EnqueueToPeer(guest, {
                               {"type", "TAKEBACK_RESPONSE"},
                               {"matchId", match_id_},
                               {"reqId", GenerateRandomHex(6)},
                               {"bySeat", host_seat_},
                               {"accept", false},
                           });
    }
  } else if (type == "REMATCH_OFFER") {
    if (match_ended_ && JsonGetUint64(msg, "matchId", 0) == match_id_ &&
        msg.contains("swapSides") && msg["swapSides"].is_boolean()) {
      if (opts_.auto_rematch) {
        StartRematch(msg["swapSides"].get<bool>());
      } else {
        EnqueueToPeer(guest, {
                                 {"type", "REMATCH_RESPONSE"},
                                 {"matchId", match_id_},
                                 {"bySeat", host_seat_},
                                 {"accept", false},
                             });
      }
    }
  } else if (type == "REMATCH_RESPONSE" || type == "REMATCH_CANCEL") {
    // No-op when headless Host didn't initiate an unaccepted rematch offer.
  } else if (type == "PEER_LEAVE") {
    HandleGuestPeerLeft(guest->conn_seq);
  } else if (type == "CHAT") {
    auto res = chat_.AcceptIncomingChat(
        FairPlayChatStore::PeerMeta{
            "guest",
            "player",
            guest_seat_,
            guest_profile_.has_value() ? guest_profile_->name : "Guest",
        },
        JsonGetString(msg, "channel", ""), JsonGetString(msg, "text", ""),
        match_id_, match_ended_, BothSeatsAreBots());
    if (!res.ok) {
      EnqueueToPeer(guest, {
                               {"type", "ERROR"},
                               {"code", res.error_code},
                               {"message", res.error_message},
                               {"fatal", false},
                           });
      return;
    }
    const nlohmann::json ev = {{"type", "CHAT_EVENT"}, {"entry", res.entry}};
    if (res.forward_to_players && guest_peer_) {
      EnqueueToPeer(guest_peer_, ev);
    }
    if (res.forward_to_spectators) {
      for (const auto& [_, sp] : spectators_) EnqueueToPeer(sp, ev);
    }
  } else if (type == "REQ_SNAPSHOT") {
    EnqueueSnapshotWithCooldown(guest);
  } else {
    EnqueueToPeer(guest, {
                             {"type", "ERROR"},
                             {"code", "UNKNOWN_FRAME"},
                             {"message", "Unrecognized frame type."},
                             {"fatal", false},
                         });
  }
}

nlohmann::json HeadlessHostRunner::BuildSeatsDescriptor(
    const GuestProfile* override_guest,
    std::optional<bool> override_guest_connected) const {
  const nlohmann::json host_desc = {
      {"seat", host_seat_},
      {"name", opts_.host_name},
      {"seatType", opts_.host_seat_type},
      {"badge", BadgeForSeatType(opts_.host_seat_type)},
      {"connected", true},
  };

  const GuestProfile* gp =
      override_guest ? override_guest
                     : (guest_profile_.has_value() ? &(*guest_profile_)
                                                   : nullptr);
  const bool guest_conn = override_guest_connected.has_value()
                              ? *override_guest_connected
                              : (guest_peer_ != nullptr);
  nlohmann::json guest_desc;
  if (gp != nullptr) {
    guest_desc = {
        {"seat", guest_seat_},
        {"name", gp->name},
        {"seatType", gp->seat_type},
        {"badge", BadgeForSeatType(gp->seat_type)},
        {"connected", guest_conn},
        {"left", guest_left_permanently_ && !guest_conn},
    };
  } else {
    guest_desc = {
        {"seat", guest_seat_},
        {"name", "Waiting for opponent..."},
        {"seatType", "human"},
        {"badge", ""},
        {"connected", false},
        {"left", false},
    };
  }

  return (host_seat_ == 1)
             ? nlohmann::json{{"1", host_desc}, {"2", guest_desc}}
             : nlohmann::json{{"1", guest_desc}, {"2", host_desc}};
}

nlohmann::json HeadlessHostRunner::BuildRoomSnapshot(
    std::string_view for_role, int assigned_seat, bool include_session_token,
    std::optional<size_t> override_spec_count,
    const GuestProfile* override_guest,
    std::optional<bool> override_guest_connected,
    std::optional<bool> override_match_started,
    std::string_view override_session_token) const {
  const GameStatus st = rules_->Status();
  const auto& hist = rules_->History();
  auto chat_snap = chat_.BuildSnapshotForRole(for_role, match_ended_,
                                              BothSeatsAreBots(override_guest));

  nlohmann::json hist_json = nlohmann::json::array();
  for (const auto& h : hist) {
    hist_json.push_back({
        {"moveId", h.move_id},
        {"side", h.side},
        {"notation", h.notation},
    });
  }

  const size_t spec_count = override_spec_count.has_value()
                                ? *override_spec_count
                                : spectators_.size();
  const bool eff_started = override_match_started.has_value()
                               ? *override_match_started
                               : match_started_;
  const std::string_view sess_tok = override_session_token.empty()
                                        ? std::string_view(guest_session_token_)
                                        : override_session_token;

  nlohmann::json snap = {
      {"type", "ROOM_SNAPSHOT"},
      {"proto", 1},
      {"roomId", room_id_},
      {"gameId", opts_.game_id},
      {"R", rules_->meta().rows},
      {"C", rules_->meta().cols},
      {"matchId", match_id_},
      {"stateEpoch", state_epoch_},
      {"assignedSeat", assigned_seat},
      {"policy", opts_.policy},
      {"allowSpectators", opts_.allow_spectators},
      {"maxSpectators", max_spectators_},
      {"allowAiSeats", opts_.allow_ai_seats},
      {"spectatorCount", static_cast<int>(spec_count)},
      {"clockCfg",
       {{"baseMs", opts_.clock_cfg.base_ms},
        {"incMs", opts_.clock_cfg.inc_ms}}},
      {"seats", BuildSeatsDescriptor(override_guest, override_guest_connected)},
      {"ply", static_cast<int>(hist.size())},
      {"turn", st.turn},
      {"moveHistory", std::move(hist_json)},
      {"stateHash", st.state_hash_hex},
      {"clocks", clocks_.Snapshot()},
      {"matchStarted", eff_started},
      {"matchEnded", match_ended_},
      {"endInfo", end_info_},
      {"matchChat", std::move(chat_snap.match_chat)},
      {"spectatorChat", std::move(chat_snap.spectator_chat)},
  };
  if (!go_rules_.empty()) {
    snap["goRules"] = go_rules_;
  }
  if (include_session_token && for_role == "player" && !sess_tok.empty()) {
    snap["sessionToken"] = std::string(sess_tok);
  }
  while (snap.dump().size() > kSafeQuicFrameBudget &&
         (!snap["spectatorChat"].empty() || !snap["matchChat"].empty())) {
    if (!snap["spectatorChat"].empty()) {
      snap["spectatorChat"].erase(snap["spectatorChat"].begin());
    } else {
      snap["matchChat"].erase(snap["matchChat"].begin());
    }
  }
  return snap;
}

void HeadlessHostRunner::BroadcastRoomMeta() {
  const nlohmann::json meta = {
      {"type", "ROOM_META"},
      {"matchId", match_id_},
      {"spectatorCount", static_cast<int>(spectators_.size())},
      {"maxSpectators", max_spectators_},
      {"matchStarted", match_started_},
      {"seats", BuildSeatsDescriptor()},
  };
  if (guest_peer_) EnqueueToPeer(guest_peer_, meta);
  for (const auto& [_, sp] : spectators_) EnqueueToPeer(sp, meta);
}

bool HeadlessHostRunner::ProcessMoveFromSeat(
    int seat, const nlohmann::json& msg, bool is_remote,
    const std::shared_ptr<PeerSession>& remote_peer) {
  if (match_ended_) {
    if (remote_peer) {
      EnqueueToPeer(remote_peer, {
                                     {"type", "MOVE_NACK"},
                                     {"reason", "MATCH_ENDED"},
                                     {"matchId", match_id_},
                                     {"stateEpoch", state_epoch_},
                                     {"expectedPly", rules_->Status().ply},
                                     {"stateHash", rules_->Status().state_hash_hex},
                                     {"clocks", clocks_.Snapshot()},
                                 });
    }
    return false;
  }

  if (!guest_profile_.has_value()) {
    return false;
  }

  const GameStatus st_before = rules_->Status();
  const int cur_ply = st_before.ply;
  if (!match_started_ && cur_ply == 0) {
    if (remote_peer) {
      EnqueueToPeer(remote_peer, {
                                     {"type", "MOVE_NACK"},
                                     {"reason", "MATCH_NOT_STARTED"},
                                     {"matchId", match_id_},
                                     {"stateEpoch", state_epoch_},
                                     {"expectedPly", cur_ply},
                                     {"stateHash", st_before.state_hash_hex},
                                     {"clocks", clocks_.Snapshot()},
                                 });
    }
    return false;
  }

  int32_t move_id = 0;
  if (!msg.contains("moveId") || !JsonExtractInt32(msg["moveId"], move_id)) {
    if (remote_peer) {
      EnqueueToPeer(remote_peer, {
                                     {"type", "ERROR"},
                                     {"code", "INVALID_MOVE_TYPE"},
                                     {"message", "moveId must be an integer."},
                                     {"fatal", false},
                                 });
    }
    return false;
  }

  const int next_ply = cur_ply + 1;
  uint64_t wire_mid = 0;
  uint64_t wire_epoch = 0;
  int32_t wire_ply = 0;
  if (!JsonHasUint64(msg, "matchId", wire_mid) || wire_mid != match_id_ ||
      !JsonHasUint64(msg, "stateEpoch", wire_epoch) ||
      wire_epoch != state_epoch_ || !msg.contains("ply") ||
      !JsonExtractInt32(msg["ply"], wire_ply) || wire_ply != next_ply ||
      st_before.turn != seat) {
    if (remote_peer) {
      EnqueueToPeer(remote_peer, {
                                     {"type", "MOVE_NACK"},
                                     {"reason", "STALE_EPOCH_OR_TURN"},
                                     {"matchId", match_id_},
                                     {"stateEpoch", state_epoch_},
                                     {"expectedPly", cur_ply},
                                     {"expectedNextPly", next_ply},
                                     {"turn", st_before.turn},
                                     {"stateHash", st_before.state_hash_hex},
                                     {"clocks", clocks_.Snapshot()},
                                 });
    }
    return false;
  }

  const bool is_othello_auto_pass = (st_before.auto_pass && move_id == -1);
  if (!rules_->IsLegalMove(move_id)) {
    if (remote_peer) {
      EnqueueToPeer(remote_peer, {
                                     {"type", "MOVE_NACK"},
                                     {"reason", "ILLEGAL_MOVE"},
                                     {"matchId", match_id_},
                                     {"stateEpoch", state_epoch_},
                                     {"expectedPly", cur_ply},
                                     {"turn", st_before.turn},
                                     {"stateHash", st_before.state_hash_hex},
                                     {"clocks", clocks_.Snapshot()},
                                 });
    }
    return false;
  }

  const uint64_t rtt_us =
      (is_remote && remote_peer && remote_peer->conn.valid())
          ? remote_peer->conn.rtt_us()
          : 0;
  const int64_t host_elapsed_now = clocks_.GetCurrentTurnElapsedMs();
  const std::vector<int32_t> pre_history_ids = CurrentHistoryIds();

  std::string notation;
  if (!rules_->ApplyMove(move_id, &notation)) {
    if (remote_peer) {
      EnqueueToPeer(remote_peer, {
                                     {"type", "MOVE_NACK"},
                                     {"reason", "APPLY_FAILED"},
                                     {"matchId", match_id_},
                                     {"stateEpoch", state_epoch_},
                                     {"expectedPly", cur_ply},
                                     {"expectedNextPly", next_ply},
                                     {"stateHash", st_before.state_hash_hex},
                                     {"clocks", clocks_.Snapshot()},
                                 });
    }
    return false;
  }

  if (is_othello_auto_pass && auto_pass_timer_ != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(auto_pass_timer_);
    auto_pass_timer_ = iroh::io::kInvalidTimerId;
  }

  const GameStatus st_after = rules_->Status();
  TurnClockAuthority::MoveClockOpts copts;
  copts.is_auto_pass = is_othello_auto_pass;
  copts.is_remote = is_remote;
  copts.rtt_us = rtt_us;
  copts.host_elapsed_ms = host_elapsed_now;
  int64_t reported_elapsed = 0;
  if (JsonHasInt64(msg, "turnElapsedMs", reported_elapsed) &&
      reported_elapsed >= 0) {
    copts.reported_elapsed_ms = reported_elapsed;
  }
  copts.hold_next_turn_start = (!st_after.terminal && st_after.auto_pass);

  const auto clk_res = clocks_.ApplyMove(cur_ply, seat, st_after.turn, copts);
  if (clk_res.flagged) {
    // Roll back board so flagged move never mutates authoritative history!
    rules_->Reset(go_rules_);
    (void)rules_->ReplayHistory(pre_history_ids);
    CommitMatchEnd("clock_flag", 3 - seat,
                   seat == 1 ? "Player 2 Wins on Time"
                             : "Player 1 Wins on Time",
                   "Time Forfeit", "Clock expired before move arrived.");
    return false;
  }

  // Validate 64-bit stateHash lockstep (optional only for seatType == "native_bot").
  if (is_remote && remote_peer) {
    const std::string g_type =
        guest_profile_.has_value() ? guest_profile_->seat_type : "human";
    const bool hash_omitted_allowed =
        (g_type == "native_bot") &&
        (!msg.contains("stateHash") || msg["stateHash"].is_null());
    if (!hash_omitted_allowed) {
      const std::string client_hash =
          AsciiToLower(JsonGetString(msg, "stateHash", ""));
      if (!IsValidStateHashHex(client_hash) ||
          client_hash != st_after.state_hash_hex) {
        ++state_epoch_;
        nlohmann::json resync_snap =
            BuildRoomSnapshot("player", guest_seat_, false);
        nlohmann::json resync = resync_snap;
        resync["type"] = "DESYNC_RESYNC";
        resync["reason"] = "STATE_HASH_MISMATCH";
        resync["snapshot"] = std::move(resync_snap);
        EnqueueToPeer(remote_peer, resync, /*is_snapshot=*/true);
      }
    }
  }

  ++state_epoch_;
  if (notation.empty()) {
    notation = rules_->FormatMove(move_id);
  }
  const nlohmann::json clocks_snap = clocks_.Snapshot();

  if (is_remote && remote_peer) {
    EnqueueToPeer(remote_peer, {
                                   {"type", "MOVE_ACK"},
                                   {"matchId", match_id_},
                                   {"stateEpoch", state_epoch_},
                                   {"ply", next_ply},
                                   {"side", seat},
                                   {"moveId", move_id},
                                   {"notation", notation},
                                   {"turn", st_after.turn},
                                   {"stateHash", st_after.state_hash_hex},
                                   {"clocks", clocks_snap},
                               });
  }

  const nlohmann::json ev_frame = {
      {"type", "MOVE_EVENT"},
      {"matchId", match_id_},
      {"stateEpoch", state_epoch_},
      {"ply", next_ply},
      {"side", seat},
      {"moveId", move_id},
      {"notation", notation},
      {"autoPass", is_othello_auto_pass},
      {"turn", st_after.turn},
      {"stateHash", st_after.state_hash_hex},
      {"clocks", clocks_snap},
  };
  if (!is_remote && guest_peer_) {
    EnqueueToPeer(guest_peer_, ev_frame);
  }
  for (const auto& [_, sp] : spectators_) {
    EnqueueToPeer(sp, ev_frame);
  }

  if (st_after.terminal) {
    CommitMatchEnd("terminal", NormalizeWinner(st_after.winner),
                   "Match Complete", st_after.score_text, "");
  } else if (st_after.auto_pass) {
    ScheduleAuthoritativeAutoPass(next_ply, st_after.turn);
  } else {
    RescheduleTimers();
    MaybePlayHostBotTurn();
  }
  return true;
}

void HeadlessHostRunner::ScheduleAuthoritativeAutoPass(int expected_pre_ply,
                                                       int pass_seat) {
  ClearTurnTimers();
  auto self = shared_from_this();
  auto_pass_timer_ = loop_.schedule_after(
      kOthelloAutoPassDelayMs, [self, expected_pre_ply, pass_seat]() {
        self->auto_pass_timer_ = iroh::io::kInvalidTimerId;
        if (self->closed_ || self->match_ended_ || !self->rules_) return;
        const GameStatus st = self->rules_->Status();
        if (st.ply != expected_pre_ply || !st.auto_pass ||
            st.turn != pass_seat) {
          return;
        }
        if (!self->rules_->ApplyMove(-1)) return;
        const GameStatus st_after = self->rules_->Status();
        TurnClockAuthority::MoveClockOpts copts;
        copts.is_auto_pass = true;
        copts.is_remote = false;
        (void)self->clocks_.ApplyMove(expected_pre_ply, pass_seat,
                                      st_after.turn, copts);
        ++self->state_epoch_;

        const nlohmann::json ev_frame = {
            {"type", "MOVE_EVENT"},
            {"matchId", self->match_id_},
            {"stateEpoch", self->state_epoch_},
            {"ply", expected_pre_ply + 1},
            {"side", pass_seat},
            {"moveId", -1},
            {"notation", "PASS"},
            {"autoPass", true},
            {"turn", st_after.turn},
            {"stateHash", st_after.state_hash_hex},
            {"clocks", self->clocks_.Snapshot()},
        };
        if (self->guest_peer_) self->EnqueueToPeer(self->guest_peer_, ev_frame);
        for (const auto& [_, sp] : self->spectators_) {
          self->EnqueueToPeer(sp, ev_frame);
        }

        if (st_after.terminal) {
          self->CommitMatchEnd("terminal", NormalizeWinner(st_after.winner),
                               "Match Complete", st_after.score_text, "");
        } else {
          self->RescheduleTimers();
          self->MaybePlayHostBotTurn();
        }
      });
}

void HeadlessHostRunner::ProcessResign(int resigning_seat, uint64_t match_id) {
  if (match_ended_ || match_id != match_id_ || !guest_profile_.has_value()) {
    return;
  }
  const int winner = 3 - resigning_seat;
  const std::string resign_name =
      (resigning_seat == host_seat_) ? opts_.host_name : guest_profile_->name;
  CommitMatchEnd("resign", winner, resign_name + " Resigned",
                 winner == 1 ? "1 - 0" : "0 - 1",
                 "Victory awarded by resignation.");
}

void HeadlessHostRunner::CommitMatchEnd(std::string_view reason, int winner,
                                        std::string_view title,
                                        std::string_view score_text,
                                        std::string_view sub_text) {
  if (match_ended_) return;
  match_ended_ = true;
  ClearTurnTimers();
  CancelHostThink();
  clocks_.Stop();
  ++state_epoch_;

  const GameStatus st = rules_->Status();
  const std::string sub_str(sub_text);
  end_info_ = {
      {"type", "MATCH_END"},
      {"matchId", match_id_},
      {"stateEpoch", state_epoch_},
      {"reason", std::string(reason)},
      {"winner", NormalizeWinner(winner)},
      {"title", std::string(title)},
      {"scoreText", std::string(score_text)},
      {"subText", sub_str},
      {"sub", sub_str},
      {"finalPly", st.ply},
      {"stateHash", st.state_hash_hex},
      {"clocks", clocks_.Snapshot()},
  };

  if (guest_peer_) EnqueueToPeer(guest_peer_, end_info_);
  for (const auto& [_, sp] : spectators_) EnqueueToPeer(sp, end_info_);

  const nlohmann::json newly_unlocked =
      chat_.RevealPendingSpectatorChat(match_id_);
  if (opts_.policy == "fair" && guest_peer_) {
    const nlohmann::json unlock = {
        {"type", "SPECTATOR_CHAT_UNLOCK"},
        {"matchId", match_id_},
        {"spectatorChat", newly_unlocked},
    };
    EnqueueToPeer(guest_peer_, unlock);
  }

  std::printf("[bridge-host] MATCH_END reason=%s winner=%d finalPly=%d\n",
              std::string(reason).c_str(), NormalizeWinner(winner), st.ply);
  std::fflush(stdout);

  if (opts_.on_match_end) {
    opts_.on_match_end(end_info_);
  }
  if (opts_.exit_on_match_end && !opts_.auto_rematch) {
    const int64_t flush_ms = opts_.test_network ? 20 : 200;
    auto self = shared_from_this();
    loop_.schedule_after(flush_ms, [self]() { self->Stop(false); });
  }
}

void HeadlessHostRunner::StartRematch(bool swap_sides) {
  if (!match_ended_ || !guest_profile_.has_value() || !guest_peer_ ||
      guest_left_permanently_) {
    return;
  }
  CancelHostThink();
  host_engine_halted_ = false;
  if (swap_sides) {
    host_seat_ = 3 - host_seat_;
    guest_seat_ = 3 - host_seat_;
  }
  ++match_id_;
  state_epoch_ = 0;
  match_started_ = true;
  match_ended_ = false;
  end_info_ = nullptr;
  clocks_.Reset();
  chat_.ResetForRematch();
  rules_->Reset(go_rules_);
  worker_.SubmitNewGame(MakeHostEngineConfig());

  const GameStatus st = rules_->Status();
  nlohmann::json base_start = {
      {"type", "REMATCH_START"},
      {"matchId", match_id_},
      {"stateEpoch", 0},
      {"swapSides", swap_sides},
      {"seats", BuildSeatsDescriptor()},
      {"ply", 0},
      {"moveHistory", nlohmann::json::array()},
      {"turn", st.turn},
      {"stateHash", st.state_hash_hex},
      {"clocks", clocks_.Snapshot()},
  };
  if (!go_rules_.empty()) {
    base_start["goRules"] = go_rules_;
  }

  nlohmann::json guest_msg = base_start;
  guest_msg["assignedSeat"] = guest_seat_;
  EnqueueToPeer(guest_peer_, guest_msg);

  nlohmann::json spec_msg = base_start;
  spec_msg["assignedSeat"] = 0;
  for (const auto& [_, sp] : spectators_) EnqueueToPeer(sp, spec_msg);

  RescheduleTimers();
  MaybePlayHostBotTurn();
}

void HeadlessHostRunner::MaybePlayHostBotTurn() {
  if (closed_ || !match_started_ || match_ended_ ||
      opts_.host_seat_type == "human" ||
      !guest_profile_.has_value() || host_think_in_flight_ ||
      host_engine_halted_ || !rules_) {
    return;
  }
  const GameStatus st = rules_->Status();
  if (st.terminal || st.auto_pass || st.turn != host_seat_) return;

  std::vector<int32_t> legal = rules_->LegalMoves();
  if (legal.empty()) return;

  const uint64_t req_mid = match_id_;
  const uint64_t req_epoch = state_epoch_;
  const int req_ply = st.ply;
  const int req_seat = host_seat_;

  ThinkRequest req;
  req.req_id = next_host_req_id_++;
  req.match_id = req_mid;
  req.state_epoch = req_epoch;
  req.ply = req_ply;
  req.turn = st.turn;
  req.side = req_seat;
  req.game_id = opts_.game_id;
  req.rows = rules_->meta().rows;
  req.cols = rules_->meta().cols;
  req.go_rules = go_rules_;
  req.move_history = rules_->History();
  req.legal_moves = legal;
  req.state_hash = st.state_hash_hex;
  req.clock_ms = clocks_.GetLiveRemainingMs(req_seat);
  req.opp_clock_ms = clocks_.GetLiveRemainingMs(guest_seat_);
  req.inc_ms = clocks_.inc_ms();
  req.state = rules_->ExportWorkerState();

  host_think_in_flight_ = true;
  auto self = shared_from_this();
  const uint64_t tid = worker_.SubmitThink(
      std::move(req),
      [self, req_mid, req_epoch, req_ply, req_seat](ThinkResult res) {
        self->host_think_in_flight_ = false;
        if (self->closed_ || !self->match_started_ || self->match_ended_ ||
            self->match_id_ != req_mid || self->state_epoch_ != req_epoch ||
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
                       "[bridge-host] strict engine failure (%s): %s\n",
                       code.c_str(), res.error_message.c_str());
          self->host_engine_halted_ = true;
          if (self->opts_.on_engine_error) {
            self->opts_.on_engine_error(code, res.error_message);
          }
          return;
        }

        if (res.resign) {
          self->ProcessResign(req_seat, self->match_id_);
          return;
        }

        if (!self->rules_->IsLegalMove(res.move_id)) {
          const std::string msg =
              "Engine returned illegal moveId " + std::to_string(res.move_id);
          std::fprintf(stderr, "[bridge-host] strict illegal move: %s\n",
                       msg.c_str());
          self->host_engine_halted_ = true;
          if (self->opts_.on_engine_error) {
            self->opts_.on_engine_error("ILLEGAL_MOVE", msg);
          }
          return;
        }

        (void)self->ProcessMoveFromSeat(
            req_seat,
            {
                {"matchId", self->match_id_},
                {"stateEpoch", self->state_epoch_},
                {"ply", req_ply + 1},
                {"moveId", res.move_id},
            },
            /*is_remote=*/false, nullptr);
      });
  if (tid == 0) {
    host_think_in_flight_ = false;
  }
}

void HeadlessHostRunner::ClearTurnTimers() {
  if (flag_timer_ != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(flag_timer_);
    flag_timer_ = iroh::io::kInvalidTimerId;
  }
  if (ply0_abort_timer_ != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(ply0_abort_timer_);
    ply0_abort_timer_ = iroh::io::kInvalidTimerId;
  }
  if (auto_pass_timer_ != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(auto_pass_timer_);
    auto_pass_timer_ = iroh::io::kInvalidTimerId;
  }
}

void HeadlessHostRunner::CheckAuthoritativeClockNow() {
  if (closed_ || match_ended_ || !clocks_.is_timed() || !clocks_.running() ||
      clocks_.auto_pass_suspended()) {
    return;
  }
  const int active = clocks_.active_seat();
  const bool is_remote = (active == guest_seat_);
  const uint64_t rtt_us =
      (is_remote && guest_peer_ && guest_peer_->conn.valid())
          ? guest_peer_->conn.rtt_us()
          : 0;
  const int64_t rtt_grace =
      is_remote ? TurnClockAuthority::GetRemoteFlagGraceMs(rtt_us) : 0;
  const int64_t elapsed = clocks_.GetCurrentTurnElapsedMs();
  if (elapsed >= (clocks_.base_remaining_ms(active) + rtt_grace)) {
    CommitMatchEnd("clock_flag", 3 - active,
                   active == 1 ? "Player 2 Wins on Time"
                               : "Player 1 Wins on Time",
                   "Time Forfeit", "Clock expired.");
  } else if (flag_timer_ == iroh::io::kInvalidTimerId) {
    RescheduleTimers();
  }
}

void HeadlessHostRunner::RescheduleTimers() {
  if (flag_timer_ != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(flag_timer_);
    flag_timer_ = iroh::io::kInvalidTimerId;
  }
  if (ply0_abort_timer_ != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(ply0_abort_timer_);
    ply0_abort_timer_ = iroh::io::kInvalidTimerId;
  }
  if (closed_ || match_ended_ || !guest_profile_.has_value() ||
      !match_started_ || !clocks_.is_timed()) {
    return;
  }

  const int cur_ply = rules_->Status().ply;
  auto self = shared_from_this();
  if (cur_ply == 0 && !clocks_.running()) {
    ply0_abort_timer_ = loop_.schedule_after(kPly0AbortMs, [self]() {
      self->ply0_abort_timer_ = iroh::io::kInvalidTimerId;
      if (!self->closed_ && !self->match_ended_ &&
          self->rules_->Status().ply == 0) {
        self->CommitMatchEnd("abandoned", 0, "Match Aborted", "Aborted",
                             "No opening move played within 30 seconds.");
      }
    });
    return;
  }

  if (clocks_.running()) {
    const int active = clocks_.active_seat();
    const bool is_remote = (active == guest_seat_);
    const uint64_t rtt_us =
        (is_remote && guest_peer_ && guest_peer_->conn.valid())
            ? guest_peer_->conn.rtt_us()
            : 100000;
    auto delay_opt =
        clocks_.GetAuthoritativeFlagDelayMs(active, is_remote, rtt_us);
    if (delay_opt.has_value()) {
      flag_timer_ = loop_.schedule_after(*delay_opt + 5, [self]() {
        self->flag_timer_ = iroh::io::kInvalidTimerId;
        self->CheckAuthoritativeClockNow();
      });
    }
  }
}

}  // namespace bp::bridge
