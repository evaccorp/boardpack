// Minimal native C++20 headless bot peer for BoardPack (`/boardpack/match/1`)
// built directly against `@iroh_cpp//:iroh` (QUIC v1 + TLS 1.3 RFC 7250 RPK).
//
// Usage:
//   bp_native_bot_example <bp1_ticket | #join=bp1_ticket> [--name BotName]
//   bp_native_bot_example --peer <64hex> --relay <https://...> --game <gameId>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "iroh/iroh.hpp"

namespace {

constexpr std::string_view kMatchAlpn = "/boardpack/match/1";
constexpr uint32_t kMinFrameBytes = 2;
constexpr uint32_t kMaxFrameBytes = 65536;

struct GameShape {
  int rows = 8;
  int cols = 8;
};

std::optional<GameShape> LookupGameShape(std::string_view game_id) {
  if (game_id == "othello" || game_id == "chess") return GameShape{8, 8};
  if (game_id == "go9" || game_id == "hex9") return GameShape{9, 9};
  if (game_id == "hex11") return GameShape{11, 11};
  if (game_id == "connect4") return GameShape{6, 7};
  if (game_id == "tak" || game_id == "santorini") return GameShape{5, 5};
  return std::nullopt;
}

struct DialConfig {
  std::string peer_id_hex;
  std::string relay_url;
  std::string game_id = "connect4";
  std::string bot_name = "BoardPack C++ Native Bot";
  bool auto_rematch = false;
};

std::optional<DialConfig> DecodeTicket(std::string_view raw_arg,
                                       std::string& err_out) {
  std::string_view tok = raw_arg;
  if (const size_t join_pos = tok.find("#join=");
      join_pos != std::string_view::npos) {
    tok = tok.substr(join_pos + 6);
  }
  if (const size_t amp = tok.find('&'); amp != std::string_view::npos) {
    tok = tok.substr(0, amp);
  }
  constexpr std::string_view kPrefix = "bp1_";
  if (tok.size() <= kPrefix.size() || tok.substr(0, kPrefix.size()) != kPrefix) {
    err_out = "Expected ticket starting with 'bp1_' (or URL containing '#join=bp1_...')";
    return std::nullopt;
  }
  tok.remove_prefix(kPrefix.size());
  while (!tok.empty() && tok.back() == '=') {
    tok.remove_suffix(1);
  }
  if (tok.empty() || tok.size() > 512) {
    err_out = "Ticket payload length out of bounds";
    return std::nullopt;
  }

  auto decoded = iroh::base::base64url_decode_nopad(tok);
  if (decoded.is_err()) {
    err_out = "Base64url decode failed: " + decoded.error().message;
    return std::nullopt;
  }

  const auto& bytes = decoded.value();
  const std::string json_str(reinterpret_cast<const char*>(bytes.data()),
                             bytes.size());
  const nlohmann::json j =
      nlohmann::json::parse(json_str, nullptr, /*allow_exceptions=*/false);
  if (j.is_discarded() || !j.is_object()) {
    err_out = "Ticket JSON payload is malformed";
    return std::nullopt;
  }

  if (j.value("v", 0) != 1 || !j.contains("id") || !j["id"].is_string() ||
      !j.contains("r") || !j["r"].is_string() || !j.contains("g") ||
      !j["g"].is_string()) {
    err_out = "Ticket missing required v=1 / id / r / g fields";
    return std::nullopt;
  }

  DialConfig cfg;
  cfg.peer_id_hex = j["id"].get<std::string>();
  cfg.relay_url = j["r"].get<std::string>();
  cfg.game_id = j["g"].get<std::string>();
  return cfg;
}

// Reference legal-move selector for grid games (Connect4, Hex9, Hex11, Go9, Tak,
// Santorini opening). Plug in your own search / UCI engine here!
std::optional<int32_t> SelectLegalMove(std::string_view game_id,
                                       const GameShape& shape,
                                       const std::vector<int32_t>& history) {
  if (game_id == "connect4") {
    std::vector<int> heights(static_cast<size_t>(shape.cols), 0);
    for (int32_t mv : history) {
      if (mv >= 0 && mv < shape.cols) {
        heights[static_cast<size_t>(mv)]++;
      }
    }
    // Prefer center columns first.
    const int center = shape.cols / 2;
    for (int delta = 0; delta < shape.cols; ++delta) {
      for (int sign : {1, -1}) {
        const int c = center + sign * ((delta + 1) / 2);
        if (c >= 0 && c < shape.cols &&
            heights[static_cast<size_t>(c)] < shape.rows) {
          return static_cast<int32_t>(c);
        }
      }
    }
    return std::nullopt;
  }

  if (game_id == "hex9" || game_id == "hex11") {
    const int cells = shape.rows * shape.cols;
    std::unordered_set<int32_t> occupied;
    for (size_t i = 0; i < history.size(); ++i) {
      const int32_t mv = history[i];
      if (mv == -2 && i == 1 && !occupied.empty()) {
        // Pie rule swap transposes (r, c) -> (c, r) of the opening stone.
        const int32_t first = history[0];
        occupied.clear();
        const int r = first / shape.cols;
        const int c = first % shape.cols;
        occupied.insert(static_cast<int32_t>(c * shape.cols + r));
      } else if (mv >= 0 && mv < cells) {
        occupied.insert(mv);
      }
    }
    const int center = cells / 2;
    for (int offset = 0; offset < cells; ++offset) {
      const int32_t cand = static_cast<int32_t>((center + offset) % cells);
      if (occupied.find(cand) == occupied.end()) {
        return cand;
      }
    }
    return std::nullopt;
  }

  if (game_id == "go9") {
    // Pass move (81) is always legal in 9x9 Go; pick an unplayed intersection first.
    constexpr int32_t kGo9Pass = 81;
    std::unordered_set<int32_t> played(history.begin(), history.end());
    for (int32_t sq : {40, 20, 24, 56, 60, 22, 38, 42, 58}) {
      if (played.find(sq) == played.end()) return sq;
    }
    return kGo9Pass;
  }

  if (game_id == "tak") {
    // Tak flat placement encoding: bit 24 = 0, sq in bits 0..4, piece=0 (flat) in bits 5..6.
    std::unordered_set<int32_t> used;
    for (int32_t mv : history) {
      if ((mv & (1 << 24)) == 0) {
        used.insert(mv & 31);
      }
    }
    for (int32_t sq = 0; sq < 25; ++sq) {
      if (used.find(sq) == used.end()) return sq;
    }
    return std::nullopt;
  }

  if (game_id == "santorini" && history.size() < 4) {
    std::unordered_set<int32_t> used(history.begin(), history.end());
    for (int32_t sq : {12, 6, 8, 16, 18, 7, 11, 13, 17}) {
      if (used.find(sq) == used.end()) return sq;
    }
  }

  return std::nullopt;
}

class NativeBotSession : public std::enable_shared_from_this<NativeBotSession> {
 public:
  NativeBotSession(iroh::io::NativeEventLoop& loop,
                   iroh::endpoint::Endpoint endpoint,
                   iroh::endpoint::Connection conn,
                   iroh::endpoint::SendStream send,
                   iroh::endpoint::RecvStream recv,
                   DialConfig cfg,
                   GameShape shape)
      : loop_(loop),
        endpoint_(std::move(endpoint)),
        conn_(std::move(conn)),
        send_(std::move(send)),
        recv_(std::move(recv)),
        cfg_(std::move(cfg)),
        shape_(shape) {}

  void Start() {
    nlohmann::json hello = {
        {"type", "HELLO"},
        {"proto", 1},
        {"gameId", cfg_.game_id},
        {"R", shape_.rows},
        {"C", shape_.cols},
        {"role", "player"},
        {"seatType", "native_bot"},
        {"name", cfg_.bot_name},
    };
    SendFrame(hello);
    ReadNextHeader();
  }

 private:
  void SendFrame(const nlohmann::json& msg) {
    if (finished_) return;
    const std::string body = msg.dump();
    if (body.size() < kMinFrameBytes || body.size() > kMaxFrameBytes) {
      return;
    }
    const uint32_t len = static_cast<uint32_t>(body.size());
    std::vector<uint8_t> frame(4 + body.size());
    frame[0] = static_cast<uint8_t>((len >> 24) & 0xFFU);
    frame[1] = static_cast<uint8_t>((len >> 16) & 0xFFU);
    frame[2] = static_cast<uint8_t>((len >> 8) & 0xFFU);
    frame[3] = static_cast<uint8_t>(len & 0xFFU);
    std::copy(body.begin(), body.end(), frame.begin() + 4);

    auto self = shared_from_this();
    send_.write_all(std::move(frame),
                    [self](iroh::Result<void, iroh::quic::StreamError> res) {
                      if (res.is_err() && !self->finished_) {
                        std::fprintf(stderr, "[bot] write_all error: %s\n",
                                     res.error().message.c_str());
                        self->Shutdown();
                      }
                    });
  }

  void ReadNextHeader() {
    if (finished_) return;
    auto self = shared_from_this();
    recv_.read_exact(
        4,
        [self](iroh::Result<std::vector<uint8_t>, iroh::quic::StreamError> res) {
          if (res.is_err()) {
            if (!self->finished_) {
              std::fprintf(stderr, "[bot] stream closed: %s\n",
                           res.error().message.c_str());
              self->Shutdown();
            }
            return;
          }
          const auto& hdr = res.value();
          const uint32_t len = (static_cast<uint32_t>(hdr[0]) << 24) |
                               (static_cast<uint32_t>(hdr[1]) << 16) |
                               (static_cast<uint32_t>(hdr[2]) << 8) |
                               static_cast<uint32_t>(hdr[3]);
          if (len < kMinFrameBytes || len > kMaxFrameBytes) {
            std::fprintf(stderr, "[bot] invalid frame length %u\n", len);
            self->Shutdown();
            return;
          }
          self->ReadBody(len);
        });
  }

  void ReadBody(uint32_t len) {
    auto self = shared_from_this();
    recv_.read_exact(
        len,
        [self](iroh::Result<std::vector<uint8_t>, iroh::quic::StreamError> res) {
          if (res.is_err()) {
            if (!self->finished_) {
              std::fprintf(stderr, "[bot] body read error: %s\n",
                           res.error().message.c_str());
              self->Shutdown();
            }
            return;
          }
          const auto& b = res.value();
          const std::string text(reinterpret_cast<const char*>(b.data()),
                                 b.size());
          const nlohmann::json msg =
              nlohmann::json::parse(text, nullptr, /*allow_exceptions=*/false);
          if (msg.is_discarded() || !msg.is_object()) {
            std::fprintf(stderr, "[bot] malformed JSON frame\n");
            self->Shutdown();
            return;
          }
          self->HandleMessage(msg);
          self->ReadNextHeader();
        });
  }

  void SyncMoveHistory(const nlohmann::json& arr) {
    if (!arr.is_array()) return;
    history_.clear();
    for (const auto& item : arr) {
      if (item.is_number_integer()) {
        history_.push_back(item.get<int32_t>());
      } else if (item.is_object() && item.contains("moveId") &&
                 item["moveId"].is_number_integer()) {
        history_.push_back(item["moveId"].get<int32_t>());
      }
    }
  }

  void SyncClocks(const nlohmann::json& msg) {
    if (!msg.contains("clocks") || !msg["clocks"].is_object()) return;
    const auto& clk = msg["clocks"];
    const std::string key = std::to_string(assigned_seat_);
    if (clk.contains(key) && clk[key].is_number()) {
      my_clock_ms_ = clk[key].get<int64_t>();
    } else if (assigned_seat_ == 1 && clk.contains("p1Ms") &&
               clk["p1Ms"].is_number()) {
      my_clock_ms_ = clk["p1Ms"].get<int64_t>();
    } else if (assigned_seat_ == 2 && clk.contains("p2Ms") &&
               clk["p2Ms"].is_number()) {
      my_clock_ms_ = clk["p2Ms"].get<int64_t>();
    }
  }

  void HandleMessage(const nlohmann::json& msg) {
    const std::string type = msg.value("type", "");
    if (type == "ROOM_SNAPSHOT" || type == "DESYNC_RESYNC" ||
        type == "REMATCH_START") {
      match_id_ = msg.value("matchId", match_id_);
      state_epoch_ = msg.value("stateEpoch", state_epoch_);
      if (msg.contains("assignedSeat") && msg["assignedSeat"].is_number_integer()) {
        assigned_seat_ = msg["assignedSeat"].get<int>();
      }
      turn_ = msg.value("turn", 1);
      match_ended_ = msg.value("matchEnded", false);
      if (msg.contains("moveHistory")) {
        SyncMoveHistory(msg["moveHistory"]);
      } else if (type == "REMATCH_START") {
        history_.clear();
      }
      SyncClocks(msg);
      std::printf("[bot] %s seat=%d ply=%zu turn=%d epoch=%llu\n", type.c_str(),
                  assigned_seat_, history_.size(), turn_,
                  static_cast<unsigned long long>(state_epoch_));
      MaybePlayTurn();
      return;
    }

    if (type == "MOVE_EVENT" || type == "MOVE_ACK") {
      state_epoch_ = msg.value("stateEpoch", state_epoch_);
      turn_ = msg.value("turn", turn_);
      if (type == "MOVE_EVENT" && msg.contains("moveId") &&
          msg["moveId"].is_number_integer()) {
        const size_t wire_ply =
            static_cast<size_t>(msg.value("ply", static_cast<int>(history_.size() + 1)));
        if (wire_ply == history_.size() + 1) {
          history_.push_back(msg["moveId"].get<int32_t>());
        }
      }
      SyncClocks(msg);
      MaybePlayTurn();
      return;
    }

    if (type == "TAKEBACK_APPLIED") {
      state_epoch_ = msg.value("stateEpoch", state_epoch_);
      turn_ = msg.value("turn", turn_);
      const int target_ply = msg.value("targetPly", static_cast<int>(history_.size()));
      if (target_ply >= 0 && static_cast<size_t>(target_ply) <= history_.size()) {
        history_.resize(static_cast<size_t>(target_ply));
      }
      SyncClocks(msg);
      MaybePlayTurn();
      return;
    }

    if (type == "DRAW_OFFER") {
      SendFrame({
          {"type", "DRAW_RESPONSE"},
          {"matchId", match_id_},
          {"offerId", msg.value("offerId", "")},
          {"accept", false},
      });
      return;
    }

    if (type == "TAKEBACK_REQUEST") {
      SendFrame({
          {"type", "TAKEBACK_RESPONSE"},
          {"matchId", match_id_},
          {"reqId", msg.value("reqId", "")},
          {"accept", false},
      });
      return;
    }

    if (type == "REMATCH_OFFER" && cfg_.auto_rematch) {
      SendFrame({
          {"type", "REMATCH_RESPONSE"},
          {"matchId", match_id_},
          {"accept", true},
      });
      return;
    }

    if (type == "MATCH_END") {
      match_ended_ = true;
      std::printf("[bot] MATCH_END reason=%s winner=%d finalPly=%d\n",
                  msg.value("reason", "").c_str(), msg.value("winner", 0),
                  msg.value("finalPly", static_cast<int>(history_.size())));
      if (!cfg_.auto_rematch) {
        Shutdown();
      }
      return;
    }

    if (type == "ERROR") {
      std::fprintf(stderr, "[bot] server ERROR code=%s msg=%s\n",
                   msg.value("code", "").c_str(),
                   msg.value("message", "").c_str());
      if (msg.value("fatal", true)) {
        Shutdown();
      }
    }
  }

  void MaybePlayTurn() {
    if (finished_ || match_ended_ ||
        (assigned_seat_ != 1 && assigned_seat_ != 2) ||
        turn_ != assigned_seat_) {
      return;
    }
    const int64_t t0_us = loop_.now_monotonic_us();
    auto mv = SelectLegalMove(cfg_.game_id, shape_, history_);
    if (!mv.has_value()) {
      std::fprintf(stderr,
                   "[bot] no built-in move generator for %s at ply %zu; resigning\n",
                   cfg_.game_id.c_str(), history_.size());
      SendFrame({{"type", "RESIGN"}, {"matchId", match_id_}});
      return;
    }

    const int64_t elapsed_ms =
        std::max<int64_t>(0, (loop_.now_monotonic_us() - t0_us) / 1000);
    const int64_t remaining_ms =
        my_clock_ms_ > 0 ? std::max<int64_t>(1, my_clock_ms_ - elapsed_ms) : 0;

    history_.push_back(*mv);
    turn_ = (assigned_seat_ == 1) ? 2 : 1;

    nlohmann::json move_msg = {
        {"type", "MOVE"},
        {"matchId", match_id_},
        {"stateEpoch", state_epoch_},
        {"ply", history_.size()},
        {"moveId", *mv},
        {"stateHash", nullptr},
        {"clockRemainingMs", remaining_ms},
        {"turnElapsedMs", elapsed_ms},
    };
    std::printf("[bot] playing moveId=%d at ply=%zu\n", *mv, history_.size());
    SendFrame(move_msg);
  }

  void Shutdown() {
    if (finished_) return;
    finished_ = true;
    conn_.close(0, "bot_done");
    auto* loop_ptr = &loop_;
    endpoint_.close([loop_ptr]() { loop_ptr->stop(); });
  }

  iroh::io::NativeEventLoop& loop_;
  iroh::endpoint::Endpoint endpoint_;
  iroh::endpoint::Connection conn_;
  iroh::endpoint::SendStream send_;
  iroh::endpoint::RecvStream recv_;
  DialConfig cfg_;
  GameShape shape_;

  uint64_t match_id_ = 1;
  uint64_t state_epoch_ = 0;
  int assigned_seat_ = 0;
  int turn_ = 1;
  int64_t my_clock_ms_ = 0;
  bool match_ended_ = false;
  bool finished_ = false;
  std::vector<int32_t> history_;
};

void PrintUsage(const char* argv0) {
  std::printf(
      "Usage:\n"
      "  %s <bp1_ticket | https://...#join=bp1_...> [--name BotName] [--auto-rematch]\n"
      "  %s --peer <64hex> --relay <https://...> --game <gameId> [--name BotName]\n",
      argv0, argv0);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    PrintUsage(argv[0]);
    return 1;
  }

  DialConfig cfg;
  bool have_ticket = false;
  for (int i = 1; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    if (arg == "--help" || arg == "-h") {
      PrintUsage(argv[0]);
      return 0;
    } else if (arg == "--peer" && i + 1 < argc) {
      cfg.peer_id_hex = argv[++i];
    } else if (arg == "--relay" && i + 1 < argc) {
      cfg.relay_url = argv[++i];
    } else if (arg == "--game" && i + 1 < argc) {
      cfg.game_id = argv[++i];
    } else if (arg == "--name" && i + 1 < argc) {
      cfg.bot_name = argv[++i];
    } else if (arg == "--auto-rematch") {
      cfg.auto_rematch = true;
    } else if (!arg.empty() && arg[0] != '-') {
      std::string err;
      auto parsed = DecodeTicket(arg, err);
      if (!parsed.has_value()) {
        std::fprintf(stderr, "Ticket error: %s\n", err.c_str());
        return 1;
      }
      const std::string prev_name = cfg.bot_name;
      const bool prev_rematch = cfg.auto_rematch;
      cfg = std::move(*parsed);
      cfg.bot_name = prev_name;
      cfg.auto_rematch = prev_rematch;
      have_ticket = true;
    } else {
      std::fprintf(stderr, "Unknown argument: %s\n", argv[i]);
      PrintUsage(argv[0]);
      return 1;
    }
  }

  if (!have_ticket && (cfg.peer_id_hex.empty() || cfg.relay_url.empty())) {
    std::fprintf(stderr, "Missing ticket or (--peer and --relay)\n");
    return 1;
  }

  auto shape_opt = LookupGameShape(cfg.game_id);
  if (!shape_opt.has_value()) {
    std::fprintf(stderr, "Unsupported gameId: %s\n", cfg.game_id.c_str());
    return 1;
  }

  auto peer_id_res = iroh::base::EndpointId::from_str(cfg.peer_id_hex);
  if (peer_id_res.is_err()) {
    std::fprintf(stderr, "Invalid peer EndpointId: %s\n",
                 peer_id_res.error().message.c_str());
    return 1;
  }
  auto relay_res = iroh::base::RelayUrl::parse(cfg.relay_url);
  if (relay_res.is_err()) {
    std::fprintf(stderr, "Invalid relay URL: %s\n",
                 relay_res.error().message.c_str());
    return 1;
  }

  iroh::io::NativeEventLoop loop;
  iroh::io::NativeHttpClient http(&loop);
  iroh::io::NativeWebSocketClient ws(&loop);

  iroh::quic::QuicTransportConfig qcfg;
  qcfg.max_concurrent_bidi_streams = 2;
  qcfg.max_concurrent_uni_streams = 0;
  qcfg.max_datagram_frame_size = 0;
  qcfg.enable_0rtt = false;

  auto ep_res =
      iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
          .relay_mode(iroh::endpoint::RelayMode::custom_urls({relay_res.value()}))
          .net_report_config(iroh::net::net_report::NetReportConfig::minimal())
          .transport_config(qcfg)
          .bind(loop, http, ws);
  if (ep_res.is_err()) {
    std::fprintf(stderr, "Endpoint::bind failed: %s\n",
                 ep_res.error().message.c_str());
    return 1;
  }

  iroh::endpoint::Endpoint endpoint = std::move(ep_res.value());
  iroh::base::EndpointAddr target(peer_id_res.value());
  target.with_relay_url(relay_res.value());

  std::printf("[bot] local_id=%s dialing host=%s via %s (game=%s)\n",
              endpoint.id().to_string().c_str(), cfg.peer_id_hex.c_str(),
              relay_res.value().as_str().c_str(), cfg.game_id.c_str());

  int exit_code = 0;
  std::shared_ptr<NativeBotSession> session;

  iroh::endpoint::ConnectOptions copts;
  copts.allow_0rtt = false;
  const std::span<const uint8_t> alpn_bytes(
      reinterpret_cast<const uint8_t*>(kMatchAlpn.data()), kMatchAlpn.size());

  endpoint.connect_with_opts(
      target, alpn_bytes, std::move(copts),
      [&](iroh::Result<iroh::endpoint::Connection, iroh::endpoint::ConnectError>
              res) {
        if (res.is_err()) {
          std::fprintf(stderr, "[bot] connect failed: %s\n",
                       res.error().message.c_str());
          exit_code = 2;
          endpoint.close([&]() { loop.stop(); });
          return;
        }
        iroh::endpoint::Connection conn = std::move(res.value());
        std::printf("[bot] connected! tls=%s group=%s\n",
                    conn.tls_version().c_str(),
                    conn.negotiated_group().c_str());
        auto bi = conn.open_bi();
        if (bi.is_err()) {
          std::fprintf(stderr, "[bot] open_bi failed: %s\n",
                       bi.error().message.c_str());
          exit_code = 3;
          conn.close(0, "open_bi_failed");
          endpoint.close([&]() { loop.stop(); });
          return;
        }
        auto [send, recv] = std::move(bi.value());
        session = std::make_shared<NativeBotSession>(
            loop, endpoint, std::move(conn), std::move(send), std::move(recv),
            cfg, *shape_opt);
        session->Start();
      });

  loop.run();
  return exit_code;
}
