#include "engine/net/bridge/paired_session.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <span>
#include <utility>

#include "engine/net/bridge/json_util.h"
#include "iroh/net/discovery/pkarr_lookup.hpp"

namespace bp::bridge {

namespace {

constexpr size_t kMaxPairedHistoryPlies = 2048;
constexpr size_t kMaxPendingPairedWriteOps = 64;
constexpr size_t kMaxPendingPairedWriteBytes = 512 * 1024;

std::string NormalizeGoRulesForSession(std::string_view raw,
                                       std::string_view game_id,
                                       std::string_view fallback) {
  std::string err;
  auto shape = LookupKnownGameShape(game_id);
  if (!shape.has_value() || !shape->is_go) return {};
  if (raw.empty()) {
    return fallback.empty() ? std::string("chinese") : std::string(fallback);
  }
  auto norm = ValidateAndNormalizeGoRules(raw, game_id, err);
  if (norm.has_value()) return *norm;
  return fallback.empty() ? std::string("chinese") : std::string(fallback);
}

}  // namespace

// ============================================================================
// BrowserBridgeSessionCore
// ============================================================================

BrowserBridgeSessionCore::BrowserBridgeSessionCore(
    std::string game_id, std::string default_go_rules, EngineWorker& worker,
    SendFn send_fn)
    : game_id_(AsciiToLower(game_id)),
      go_rules_(NormalizeGoRulesForSession(default_go_rules, game_id_,
                                           "chinese")),
      rules_(CreateGameRules(game_id_, go_rules_)),
      worker_(worker),
      send_fn_(std::move(send_fn)) {}

EngineConfig BrowserBridgeSessionCore::MakeCurrentEngineConfig() const {
  EngineConfig cfg = worker_.base_config();
  cfg.game_id = game_id_;
  if (rules_) {
    cfg.rows = rules_->meta().rows;
    cfg.cols = rules_->meta().cols;
  }
  cfg.side = side_;
  cfg.go_rules = go_rules_.empty() ? "chinese" : go_rules_;
  return cfg;
}

bool BrowserBridgeSessionCore::ExtractHistoryIds(
    const nlohmann::json& arr, std::vector<int32_t>& out_ids) const {
  out_ids.clear();
  if (!arr.is_array() || arr.size() > kMaxPairedHistoryPlies) return false;
  out_ids.reserve(arr.size());
  for (const auto& item : arr) {
    int32_t mv = 0;
    if (JsonExtractInt32(item, mv)) {
      out_ids.push_back(mv);
    } else if (item.is_object()) {
      const auto mit = item.find("moveId");
      if (mit == item.end() || !JsonExtractInt32(*mit, mv)) {
        return false;
      }
      out_ids.push_back(mv);
    } else {
      return false;
    }
  }
  return true;
}

bool BrowserBridgeSessionCore::OnSessionConnected(
    const nlohmann::json& handshake_msg, std::string& err_out) {
  OnSessionDisconnected();
  if (!rules_) {
    err_out = "GameRulesEngine unavailable for " + game_id_;
    return false;
  }
  const std::string wire_game =
      AsciiToLower(JsonGetString(handshake_msg, "gameId", game_id_));
  if (wire_game != game_id_) {
    err_out = "Paired gameId mismatch (expected " + game_id_ + ", got " +
              wire_game + ")";
    return false;
  }
  if (handshake_msg.contains("R") && handshake_msg["R"].is_number_integer()) {
    if (JsonGetInt(handshake_msg, "R", 0) != rules_->meta().rows) {
      err_out = "Board row dimension mismatch";
      return false;
    }
  }
  if (handshake_msg.contains("C") && handshake_msg["C"].is_number_integer()) {
    if (JsonGetInt(handshake_msg, "C", 0) != rules_->meta().cols) {
      err_out = "Board col dimension mismatch";
      return false;
    }
  }
  const std::string r = JsonGetString(handshake_msg, "role", role_);
  if (r == "host" || r == "guest" || r == "player") {
    role_ = r;
  }
  const int s = JsonGetInt(handshake_msg, "side", side_);
  if (s == 1 || s == 2) {
    side_ = s;
  }
  if (handshake_msg.contains("goRules") &&
      handshake_msg["goRules"].is_string()) {
    go_rules_ = NormalizeGoRulesForSession(
        handshake_msg["goRules"].get<std::string>(), game_id_, go_rules_);
  }
  rules_->Reset(go_rules_);
  return true;
}

void BrowserBridgeSessionCore::OnSessionDisconnected() {
  has_active_req_ = false;
  active_raw_req_id_ = nullptr;
  active_worker_think_id_ = 0;
  worker_.CancelActiveThink();
}

void BrowserBridgeSessionCore::HandleMessage(const nlohmann::json& msg) {
  const std::string type = JsonGetString(msg, "type", "");
  if (type.empty()) return;

  if (type == "BRIDGE_PING") {
    nlohmann::json pong = {{"type", "BRIDGE_PONG"}};
    if (msg.contains("ts")) pong["ts"] = msg["ts"];
    if (msg.contains("seq")) pong["seq"] = msg["seq"];
    if (send_fn_) send_fn_(pong);
    return;
  }

  if (type == "BRIDGE_CANCEL") {
    if (!has_active_req_) return;
    if (msg.contains("reqId") && !msg["reqId"].is_null() &&
        msg["reqId"] != active_raw_req_id_) {
      return;
    }
    OnSessionDisconnected();
    return;
  }

  if (type == "BRIDGE_GAME_OVER") {
    OnSessionDisconnected();
    return;
  }

  if (type == "BRIDGE_ERROR") {
    std::fprintf(stderr, "[bridge] browser reported BRIDGE_ERROR code=%s msg=%s\n",
                 JsonGetString(msg, "code", "").c_str(),
                 JsonGetString(msg, "message", "").c_str());
    return;
  }

  if (type == "BRIDGE_INIT") {
    OnSessionDisconnected();
    const int s = JsonGetInt(msg, "side", side_);
    if (s == 1 || s == 2) side_ = s;
    const std::string r = JsonGetString(msg, "role", role_);
    if (r == "host" || r == "guest" || r == "player") role_ = r;
    match_id_ = JsonGetUint64(msg, "matchId", match_id_);
    if (msg.contains("goRules") && msg["goRules"].is_string()) {
      go_rules_ = NormalizeGoRulesForSession(
          msg["goRules"].get<std::string>(), game_id_, go_rules_);
    }
    if (rules_) {
      rules_->Reset(go_rules_);
    }
    worker_.SubmitNewGame(MakeCurrentEngineConfig());

    if (rules_ && msg.contains("moveHistory") && msg["moveHistory"].is_array() &&
        !msg["moveHistory"].empty()) {
      std::vector<int32_t> ids;
      if (ExtractHistoryIds(msg["moveHistory"], ids) &&
          rules_->ReplayHistory(ids)) {
        worker_.SubmitSyncHistory(rules_->History());
      }
    }
    return;
  }

  if (type == "BRIDGE_SYNC") {
    OnSessionDisconnected();
    match_id_ = JsonGetUint64(msg, "matchId", match_id_);
    if (msg.contains("goRules") && msg["goRules"].is_string()) {
      go_rules_ = NormalizeGoRulesForSession(
          msg["goRules"].get<std::string>(), game_id_, go_rules_);
    }
    if (!rules_) return;
    rules_->Reset(go_rules_);
    if (msg.contains("moveHistory")) {
      std::vector<int32_t> ids;
      if (!ExtractHistoryIds(msg["moveHistory"], ids) ||
          !rules_->ReplayHistory(ids)) {
        if (send_fn_) {
          send_fn_({
              {"type", "BRIDGE_ERROR"},
              {"reqId", nullptr},
              {"code", "INVALID_HISTORY"},
              {"message", "BRIDGE_SYNC moveHistory failed validation"},
          });
        }
        return;
      }
    }
    worker_.SubmitSyncHistory(rules_->History());
    return;
  }

  if (type == "BRIDGE_THINK") {
    nlohmann::json raw_req_id =
        msg.contains("reqId") ? msg["reqId"] : nlohmann::json(nullptr);
    if (!rules_) {
      if (send_fn_) {
        send_fn_({
            {"type", "BRIDGE_ERROR"},
            {"reqId", raw_req_id},
            {"code", "RULES_UNAVAILABLE"},
            {"message", "GameRulesEngine is not initialized"},
        });
      }
      return;
    }

    OnSessionDisconnected();

    if (msg.contains("goRules") && msg["goRules"].is_string()) {
      go_rules_ = NormalizeGoRulesForSession(
          msg["goRules"].get<std::string>(), game_id_, go_rules_);
    }
    rules_->Reset(go_rules_);
    if (msg.contains("moveHistory")) {
      std::vector<int32_t> ids;
      if (!ExtractHistoryIds(msg["moveHistory"], ids) ||
          !rules_->ReplayHistory(ids)) {
        if (send_fn_) {
          send_fn_({
              {"type", "BRIDGE_ERROR"},
              {"reqId", raw_req_id},
              {"code", "INVALID_HISTORY"},
              {"message", "BRIDGE_THINK moveHistory failed validation"},
          });
        }
        return;
      }
    }

    const GameStatus status = rules_->Status();
    std::vector<int32_t> legal_moves;
    if (msg.contains("legalMoves") && msg["legalMoves"].is_array()) {
      for (const auto& item : msg["legalMoves"]) {
        int32_t mv = 0;
        if (JsonExtractInt32(item, mv) && rules_->IsLegalMove(mv)) {
          legal_moves.push_back(mv);
        }
      }
    } else {
      legal_moves = rules_->LegalMoves();
    }

    if (legal_moves.empty()) {
      if (send_fn_) {
        send_fn_({
            {"type", "BRIDGE_ERROR"},
            {"reqId", raw_req_id},
            {"code", "NO_LEGAL_MOVES"},
            {"message", "No legal moves available in position"},
        });
      }
      return;
    }

    uint64_t numeric_req_id = 0;
    if (!JsonHasUint64(msg, "reqId", numeric_req_id) || numeric_req_id == 0) {
      numeric_req_id = next_synth_req_id_++;
    } else if (numeric_req_id >= next_synth_req_id_) {
      next_synth_req_id_ = numeric_req_id + 1;
    }

    match_id_ = JsonGetUint64(msg, "matchId", match_id_);
    const int turn = JsonGetInt(msg, "turn", status.turn);
    const int side = JsonGetInt(msg, "side", side_ > 0 ? side_ : turn);

    ThinkRequest req;
    req.req_id = numeric_req_id;
    req.match_id = match_id_;
    req.state_epoch = JsonGetUint64(msg, "stateEpoch", 0);
    req.ply = JsonGetInt(msg, "ply", status.ply);
    req.turn = turn;
    req.side = side;
    req.game_id = game_id_;
    req.rows = rules_->meta().rows;
    req.cols = rules_->meta().cols;
    req.go_rules = go_rules_;
    req.move_history = rules_->History();
    req.legal_moves = legal_moves;
    req.state_hash = JsonGetString(msg, "stateHash", status.state_hash_hex);
    if (req.state_hash.empty()) {
      req.state_hash = status.state_hash_hex;
    }
    req.clock_ms = JsonGetInt64(msg, "clockMs", 0);
    req.opp_clock_ms = JsonGetInt64(msg, "opponentClockMs", 0);
    req.inc_ms = JsonGetInt64(msg, "incMs", 0);
    if (msg.contains("state") && msg["state"].is_object()) {
      req.state = msg["state"];
    } else {
      req.state = rules_->ExportWorkerState();
    }

    const uint64_t req_match_id = req.match_id;
    has_active_req_ = true;
    active_raw_req_id_ = raw_req_id;

    active_worker_think_id_ = worker_.SubmitThink(
        std::move(req),
        [this, raw_req_id, legal_moves = std::move(legal_moves),
         req_match_id](ThinkResult res) {
          has_active_req_ = false;
          active_raw_req_id_ = nullptr;
          active_worker_think_id_ = 0;

          if (!res.ok) {
            if (res.error_code == "THINK_CANCELLED") return;
            // STRICT FAILURE POLICY: NEVER auto-play legalMoves[0]!
            if (send_fn_) {
              send_fn_({
                  {"type", "BRIDGE_ERROR"},
                  {"reqId", raw_req_id},
                  {"code",
                   res.error_code.empty() ? "ENGINE_ERROR" : res.error_code},
                  {"message", res.error_message},
              });
            }
            return;
          }

          if (res.resign) {
            if (send_fn_) {
              send_fn_({
                  {"type", "BRIDGE_RESIGN"},
                  {"reqId", raw_req_id},
                  {"matchId", req_match_id},
                  {"reason", res.info.empty() ? "engine_resign" : res.info},
              });
            }
            return;
          }

          const bool in_legal =
              std::find(legal_moves.begin(), legal_moves.end(), res.move_id) !=
              legal_moves.end();
          if (!in_legal) {
            if (send_fn_) {
              send_fn_({
                  {"type", "BRIDGE_ERROR"},
                  {"reqId", raw_req_id},
                  {"code", "ILLEGAL_MOVE"},
                  {"message", "Engine returned illegal moveId " +
                                  std::to_string(res.move_id)},
              });
            }
            return;
          }

          if (send_fn_) {
            send_fn_({
                {"type", "BRIDGE_MOVE"},
                {"reqId", raw_req_id},
                {"moveId", res.move_id},
                {"info", res.info},
            });
          }
        });
    if (active_worker_think_id_ == 0) {
      has_active_req_ = false;
      active_raw_req_id_ = nullptr;
    }
    return;
  }
}

// ============================================================================
// LocalWsPairedRunner (Mode 1A)
// ============================================================================

LocalWsPairedRunner::LocalWsPairedRunner(iroh::io::NativeEventLoop& loop,
                                         EngineWorker& worker, Options opts)
    : worker_(worker),
      opts_(std::move(opts)),
      ws_(
          loop,
          LoopbackWsServer::Callbacks{
              [this](LoopbackWsServer::ConnId id) { OnWsOpen(id); },
              [this](LoopbackWsServer::ConnId id, std::string_view text) {
                OnWsText(id, text);
              },
              [this](LoopbackWsServer::ConnId id) { OnWsClose(id); },
          },
          opts_.auth_timeout_ms),
      session_(opts_.game_id, opts_.go_rules, worker_,
               [this](const nlohmann::json& m) { SendSessionFrame(m); }) {}

LocalWsPairedRunner::~LocalWsPairedRunner() { Stop(); }

bool LocalWsPairedRunner::Start(std::string& err_out) {
  Stop();

  opts_.game_id = AsciiToLower(opts_.game_id);
  if (!LookupKnownGameShape(opts_.game_id).has_value()) {
    err_out = "Unknown gameId: " + opts_.game_id;
    return false;
  }

  if (opts_.token_hex.empty()) {
    token_hex_ = GenerateRandomHex(16);
  } else {
    auto norm =
        NormalizeHexToken(opts_.token_hex, 1, 128, /*require_even=*/false);
    if (!norm.has_value()) {
      err_out = "Invalid --token (expected 1..128 hex characters)";
      return false;
    }
    token_hex_ = std::move(*norm);
  }

  if (!ws_.Start(opts_.port, err_out)) {
    return false;
  }

  ws_url_ = FormatLocalBridgeWsUrl(ws_.bound_port(), token_hex_);
  bplocal_token_.clear();
  if (token_hex_.size() == 32) {
    LocalBridgeToken ltok;
    ltok.game_id = opts_.game_id;
    ltok.port = ws_.bound_port();
    ltok.token_hex = token_hex_;
    std::string tok_err;
    auto encoded_opt = EncodeLocalBridgeToken(ltok, tok_err);
    if (encoded_opt.has_value()) {
      bplocal_token_ = std::move(*encoded_opt);
    }
  }

  if (opts_.print_pairing_info) {
    std::printf("[bridge] Local WebSocket listening on 127.0.0.1:%u (game=%s, engine=%s, protocol=%s)\n",
                static_cast<unsigned>(ws_.bound_port()), opts_.game_id.c_str(),
                worker_.engine_name().c_str(),
                ProtocolToString(worker_.protocol()).c_str());
    std::printf("%s\n", ws_url_.c_str());
    if (!bplocal_token_.empty()) {
      std::printf("%s\n", bplocal_token_.c_str());
    }
    std::fflush(stdout);
  }
  return true;
}

void LocalWsPairedRunner::Stop() {
  authed_conn_id_ = 0;
  session_.OnSessionDisconnected();
  ws_.Stop();
}

void LocalWsPairedRunner::OnWsOpen(LoopbackWsServer::ConnId /*conn_id*/) {
  // Wait for first text frame within 5s to be BRIDGE_AUTH.
}

void LocalWsPairedRunner::OnWsText(LoopbackWsServer::ConnId conn_id,
                                   std::string_view text) {
  const nlohmann::json msg =
      nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
  if (msg.is_discarded() || !msg.is_object()) {
    ws_.CloseConn(conn_id, 1008, "Malformed JSON");
    return;
  }

  const std::string type = JsonGetString(msg, "type", "");
  if (conn_id != authed_conn_id_) {
    // Require VERY FIRST text frame to be valid BRIDGE_AUTH with constant-time
    // matching token; otherwise close immediately!
    if (type != "BRIDGE_AUTH" || JsonGetInt(msg, "proto", 0) != 1) {
      ws_.CloseConn(conn_id, 4002, "Expected BRIDGE_AUTH");
      return;
    }
    const std::string provided_tok =
        AsciiToLower(JsonGetString(msg, "token", ""));
    if (!ConstantTimeEquals(provided_tok, token_hex_)) {
      ws_.CloseConn(conn_id, 4003, "Invalid token");
      return;
    }

    std::string sess_err;
    if (!session_.OnSessionConnected(msg, sess_err)) {
      nlohmann::json err_frame = {
          {"type", "BRIDGE_ERROR"},
          {"reqId", nullptr},
          {"code", "GAME_MISMATCH"},
          {"message", sess_err},
      };
      ws_.SendText(conn_id, err_frame.dump());
      ws_.CloseConn(conn_id, 4004, "Game mismatch");
      return;
    }

    ws_.MarkAuthenticated(conn_id);
    if (authed_conn_id_ != 0 && authed_conn_id_ != conn_id) {
      const auto old_id = authed_conn_id_;
      authed_conn_id_ = 0;
      ws_.CloseConn(old_id, 1000, "Superseded by reconnect");
    }
    authed_conn_id_ = conn_id;

    SendSessionFrame({
        {"type", "BRIDGE_READY"},
        {"proto", 1},
        {"engineName", worker_.engine_name()},
        {"protocol", ProtocolToString(worker_.protocol())},
        {"gameId", opts_.game_id},
    });
    return;
  }

  if (type == "BRIDGE_AUTH") {
    ws_.CloseConn(conn_id, 4003, "Duplicate BRIDGE_AUTH");
    return;
  }
  session_.HandleMessage(msg);
}

void LocalWsPairedRunner::OnWsClose(LoopbackWsServer::ConnId conn_id) {
  if (conn_id == authed_conn_id_) {
    authed_conn_id_ = 0;
    session_.OnSessionDisconnected();
  }
}

void LocalWsPairedRunner::SendSessionFrame(const nlohmann::json& msg) {
  if (authed_conn_id_ == 0) return;
  ws_.SendText(authed_conn_id_, msg.dump());
}

// ============================================================================
// IrohPairedRunner (Mode 1B)
// ============================================================================

IrohPairedRunner::IrohPairedRunner(iroh::io::NativeEventLoop& loop,
                                   iroh::io::HttpClient& http,
                                   iroh::io::WebSocketClient& ws,
                                   EngineWorker& worker, Options opts)
    : loop_(loop),
      http_(http),
      ws_(ws),
      worker_(worker),
      opts_(std::move(opts)),
      session_(opts_.token.game_id, opts_.default_go_rules, worker_,
               [this](const nlohmann::json& m) { SendQuicFrame(m); }) {}

IrohPairedRunner::~IrohPairedRunner() { Stop(); }

bool IrohPairedRunner::Start(std::string& err_out) {
  auto id_res =
      iroh::base::EndpointId::from_str(opts_.token.endpoint_id_hex);
  if (id_res.is_err()) {
    err_out = "Invalid target EndpointId: " + id_res.error().message;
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
    if (!ValidateRelayUrl(opts_.token.relay_url, rinfo, err_out)) {
      return false;
    }
    validated_relay_ = rinfo.url;
    builder.relay_mode(
        iroh::endpoint::RelayMode::custom_urls({*validated_relay_}));
    if (rinfo.is_official_n0) {
      builder.min_relay_protocol_version(iroh::relay::ProtocolVersion::V3);
      if (opts_.token.enable_pkarr) {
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
  DialBrowser(++conn_gen_);
  return true;
}

void IrohPairedRunner::Stop() {
  if (stopped_) return;
  stopped_ = true;
  ++conn_gen_;
  welcomed_ = false;
  session_.OnSessionDisconnected();

  if (welcome_timer_ != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(welcome_timer_);
    welcome_timer_ = iroh::io::kInvalidTimerId;
  }
  if (reconnect_timer_ != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(reconnect_timer_);
    reconnect_timer_ = iroh::io::kInvalidTimerId;
  }
  if (conn_.valid() && !conn_.is_closed()) {
    conn_.close(0, "bridge_stop");
  }
  if (endpoint_.valid() && !endpoint_.is_closed()) {
    endpoint_.close();
  }
}

void IrohPairedRunner::DialBrowser(uint64_t gen) {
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
          self->HandleStreamDrop(gen, res.error().message);
          return;
        }
        iroh::endpoint::Connection conn = std::move(res.value());
        if (conn.remote_id() != self->target_id_) {
          conn.close(err_codes::kSchemaInvalid, "Remote EndpointId mismatch");
          self->FailFatal("Remote EndpointId did not match bpbot1 token");
          return;
        }
        auto bi = conn.open_bi();
        if (bi.is_err()) {
          conn.close(0, "open_bi_failed");
          self->HandleStreamDrop(gen, bi.error().message);
          return;
        }
        auto [send, recv] = std::move(bi.value());
        self->StartStreamHandshake(gen, std::move(conn), std::move(send),
                                   std::move(recv));
      });
}

void IrohPairedRunner::StartStreamHandshake(uint64_t gen,
                                            iroh::endpoint::Connection conn,
                                            iroh::endpoint::SendStream send,
                                            iroh::endpoint::RecvStream recv) {
  conn_ = std::move(conn);
  send_ = std::move(send);
  recv_ = std::move(recv);
  welcomed_ = false;
  pending_write_ops_ = 0;
  pending_write_bytes_ = 0;

  if (welcome_timer_ != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(welcome_timer_);
  }
  auto self = shared_from_this();
  welcome_timer_ = loop_.schedule_after(
      opts_.welcome_timeout_ms, [self, gen]() {
        if (self->stopped_ || gen != self->conn_gen_ || self->welcomed_) return;
        self->welcome_timer_ = iroh::io::kInvalidTimerId;
        self->HandleStreamDrop(gen, "Timed out waiting for BRIDGE_WELCOME");
      });

  conn_.on_closed([self, gen](const iroh::quic::CloseReason& r) {
    if (self->stopped_ || gen != self->conn_gen_) return;
    self->HandleStreamDrop(gen, r.reason);
  });

  SendQuicFrame({
      {"type", "BRIDGE_HELLO"},
      {"proto", 1},
      {"token", opts_.token.token_hex},
      {"gameId", opts_.token.game_id},
      {"engineName", worker_.engine_name()},
      {"protocol", ProtocolToString(worker_.protocol())},
  });
  ReadNextHeader(gen);
}

void IrohPairedRunner::ReadNextHeader(uint64_t gen) {
  if (stopped_ || gen != conn_gen_) return;
  auto self = shared_from_this();
  recv_.read_exact(
      4,
      [self, gen](
          iroh::Result<std::vector<uint8_t>, iroh::quic::StreamError> res) {
        if (self->stopped_ || gen != self->conn_gen_) return;
        if (res.is_err()) {
          self->HandleStreamDrop(gen, res.error().message);
          return;
        }
        auto len_opt = ValidateQuicFrameLength(res.value());
        if (!len_opt.has_value()) {
          self->conn_.close(err_codes::kFrameSize, "Invalid frame length");
          self->HandleStreamDrop(gen, "Invalid QUIC frame length");
          return;
        }
        self->ReadBody(gen, *len_opt);
      });
}

void IrohPairedRunner::ReadBody(uint64_t gen, uint32_t len) {
  if (stopped_ || gen != conn_gen_) return;
  auto self = shared_from_this();
  recv_.read_exact(
      len,
      [self, gen](
          iroh::Result<std::vector<uint8_t>, iroh::quic::StreamError> res) {
        if (self->stopped_ || gen != self->conn_gen_) return;
        if (res.is_err()) {
          self->HandleStreamDrop(gen, res.error().message);
          return;
        }
        const auto& b = res.value();
        const std::string text(reinterpret_cast<const char*>(b.data()),
                               b.size());
        const nlohmann::json msg =
            nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
        if (msg.is_discarded() || !msg.is_object()) {
          self->conn_.close(err_codes::kSchemaInvalid, "Malformed JSON");
          self->HandleStreamDrop(gen, "Malformed JSON frame");
          return;
        }
        self->HandleInboundFrame(gen, msg);
        if (!self->stopped_ && gen == self->conn_gen_) {
          self->ReadNextHeader(gen);
        }
      });
}

void IrohPairedRunner::HandleInboundFrame(uint64_t gen,
                                          const nlohmann::json& msg) {
  if (stopped_ || gen != conn_gen_) return;
  const std::string type = JsonGetString(msg, "type", "");

  if (!welcomed_) {
    if (welcome_timer_ != iroh::io::kInvalidTimerId) {
      loop_.cancel_timer(welcome_timer_);
      welcome_timer_ = iroh::io::kInvalidTimerId;
    }
    if (type == "ERROR" || type == "BRIDGE_ERROR") {
      const std::string code = JsonGetString(msg, "code", "");
      const std::string err_msg = JsonGetString(msg, "message", "");
      // Transient rejection while browser tab is reloading / restoring Encrypted
      // iroh pairing mode: retry with backoff instead of exiting permanently.
      if (opts_.auto_reconnect &&
          (code == "BRIDGE_MODE_INACTIVE" || code == "BAD_HELLO")) {
        HandleStreamDrop(gen, code + ": " + err_msg);
        return;
      }
      FailFatal("Browser rejected pairing (" + code + "): " + err_msg);
      return;
    }
    if (type != "BRIDGE_WELCOME" || JsonGetInt(msg, "proto", 0) != 1) {
      conn_.close(err_codes::kSchemaInvalid, "Expected BRIDGE_WELCOME");
      FailFatal("Expected BRIDGE_WELCOME from browser");
      return;
    }
    std::string sess_err;
    if (!session_.OnSessionConnected(msg, sess_err)) {
      conn_.close(err_codes::kSchemaInvalid, "BRIDGE_WELCOME mismatch");
      FailFatal(sess_err);
      return;
    }
    welcomed_ = true;
    reconnect_attempts_ = 0;
    return;
  }

  session_.HandleMessage(msg);
}

void IrohPairedRunner::SendQuicFrame(const nlohmann::json& msg) {
  if (stopped_ || !send_.valid()) return;
  std::vector<uint8_t> frame;
  if (!EncodeQuicFrame(msg, frame)) return;

  const size_t frame_bytes = frame.size();
  if (pending_write_ops_ >= kMaxPendingPairedWriteOps ||
      frame_bytes > kMaxPendingPairedWriteBytes - pending_write_bytes_) {
    HandleStreamDrop(conn_gen_, "Outbound write backlog exceeded");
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
          self->HandleStreamDrop(gen, res.error().message);
        }
      });
}

void IrohPairedRunner::HandleStreamDrop(uint64_t gen, std::string_view reason) {
  if (stopped_ || gen != conn_gen_) return;
  ++conn_gen_;
  welcomed_ = false;
  session_.OnSessionDisconnected();

  if (welcome_timer_ != iroh::io::kInvalidTimerId) {
    loop_.cancel_timer(welcome_timer_);
    welcome_timer_ = iroh::io::kInvalidTimerId;
  }
  if (conn_.valid() && !conn_.is_closed()) {
    conn_.close(0, "stream_drop");
  }
  if (!opts_.auto_reconnect) {
    FailFatal(std::string(reason));
    return;
  }
  ScheduleReconnect();
}

void IrohPairedRunner::ScheduleReconnect() {
  if (stopped_ || reconnect_timer_ != iroh::io::kInvalidTimerId) return;
  if (reconnect_attempts_ >= 18) {
    FailFatal("Exhausted iroh pairing reconnect attempts");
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
    self->DialBrowser(++self->conn_gen_);
  });
}

void IrohPairedRunner::FailFatal(const std::string& reason) {
  if (stopped_) return;
  Stop();
  if (opts_.on_terminal) {
    opts_.on_terminal(false, reason);
  }
}

}  // namespace bp::bridge
