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
#include <limits>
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
constexpr size_t kMaxMoveHistoryPlies = 2048;
constexpr size_t kMaxRelayUrlChars = 256;
constexpr size_t kMaxPendingBotWriteOps = 32;
constexpr size_t kMaxPendingBotWriteBytes = 256 * 1024;

// Strict non-throwing JSON field accessors (never call nlohmann::json::value()
// on untrusted network frames or tickets, which throws type_error on mismatch).
std::string JsonGetString(const nlohmann::json& obj, const char* key,
                          std::string fallback = {}) {
  const auto it = obj.find(key);
  if (it != obj.end() && it->is_string()) {
    return it->get<std::string>();
  }
  return fallback;
}

bool JsonGetBool(const nlohmann::json& obj, const char* key, bool fallback) {
  const auto it = obj.find(key);
  if (it != obj.end() && it->is_boolean()) {
    return it->get<bool>();
  }
  return fallback;
}

bool JsonExtractInt64(const nlohmann::json& val, int64_t& out) {
  if (val.is_number_unsigned()) {
    const uint64_t u = val.get<uint64_t>();
    if (u > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      return false;
    }
    out = static_cast<int64_t>(u);
    return true;
  }
  if (val.is_number_integer()) {
    out = val.get<int64_t>();
    return true;
  }
  return false;
}

bool JsonExtractInt32(const nlohmann::json& val, int32_t& out) {
  int64_t tmp = 0;
  if (!JsonExtractInt64(val, tmp) ||
      tmp < std::numeric_limits<int32_t>::min() ||
      tmp > std::numeric_limits<int32_t>::max()) {
    return false;
  }
  out = static_cast<int32_t>(tmp);
  return true;
}

int JsonGetInt(const nlohmann::json& obj, const char* key, int fallback) {
  const auto it = obj.find(key);
  if (it == obj.end()) return fallback;
  int64_t tmp = 0;
  if (!JsonExtractInt64(*it, tmp) ||
      tmp < std::numeric_limits<int>::min() ||
      tmp > std::numeric_limits<int>::max()) {
    return fallback;
  }
  return static_cast<int>(tmp);
}

uint64_t JsonGetUint64(const nlohmann::json& obj, const char* key,
                       uint64_t fallback) {
  const auto it = obj.find(key);
  if (it == obj.end()) return fallback;
  if (it->is_number_unsigned()) {
    return it->get<uint64_t>();
  }
  if (it->is_number_integer()) {
    const int64_t s = it->get<int64_t>();
    if (s >= 0) {
      return static_cast<uint64_t>(s);
    }
  }
  return fallback;
}

bool JsonHasUint64(const nlohmann::json& obj, const char* key, uint64_t& out) {
  const auto it = obj.find(key);
  if (it == obj.end()) return false;
  if (it->is_number_unsigned()) {
    out = it->get<uint64_t>();
    return true;
  }
  if (it->is_number_integer()) {
    const int64_t s = it->get<int64_t>();
    if (s >= 0) {
      out = static_cast<uint64_t>(s);
      return true;
    }
  }
  return false;
}

bool ContainsPercent2E(std::string_view s) {
  for (size_t i = 0; i + 2 < s.size(); ++i) {
    if (s[i] == '%' && s[i + 1] == '2' &&
        (s[i + 2] == 'e' || s[i + 2] == 'E')) {
      return true;
    }
  }
  return false;
}

bool IsOfficialN0Relay(const iroh::base::RelayUrl& url) {
  const auto eff_port = url.port_or_known_default();
  if (!eff_port.has_value() || *eff_port != 443 || url.path() != "/") {
    return false;
  }
  auto dom_opt = url.domain();
  if (!dom_opt.has_value()) return false;
  std::string_view host = *dom_opt;
  if (!host.empty() && host.back() == '.') {
    host.remove_suffix(1);
  }
  constexpr std::string_view kProdSuffix = ".relay.n0.iroh.link";
  constexpr std::string_view kStagingSuffix = ".staging-relay.n0.iroh.link";
  std::string_view prefix;
  if (host.size() > kStagingSuffix.size() &&
      host.substr(host.size() - kStagingSuffix.size()) == kStagingSuffix) {
    prefix = host.substr(0, host.size() - kStagingSuffix.size());
  } else if (host.size() > kProdSuffix.size() &&
             host.substr(host.size() - kProdSuffix.size()) == kProdSuffix) {
    prefix = host.substr(0, host.size() - kProdSuffix.size());
  } else {
    return false;
  }
  const size_t dash = prefix.find('-');
  if (dash == std::string_view::npos || dash < 2 || dash > 16 ||
      dash + 1 >= prefix.size() || (prefix.size() - dash - 1) > 4) {
    return false;
  }
  for (size_t i = 0; i < dash; ++i) {
    const unsigned char c = static_cast<unsigned char>(prefix[i]);
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return false;
  }
  for (size_t i = dash + 1; i < prefix.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(prefix[i]);
    if (!(c >= '0' && c <= '9')) return false;
  }
  return true;
}

bool ValidateBotRelayUrl(std::string_view raw_url,
                         iroh::base::RelayUrl& out_url,
                         bool& out_is_official_n0,
                         std::string& err_out) {
  out_is_official_n0 = false;
  if (raw_url.empty() || raw_url.size() > kMaxRelayUrlChars) {
    err_out = "Relay URL is empty or exceeds 256 chars";
    return false;
  }
  for (char ch : raw_url) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c <= 0x20 || c >= 0x7F || ch == '\\') {
      err_out = "Relay URL contains forbidden control, non-ASCII, whitespace, or backslash characters";
      return false;
    }
  }
  if (ContainsPercent2E(raw_url) ||
      raw_url.find("/..") != std::string_view::npos ||
      raw_url.find("../") != std::string_view::npos) {
    err_out = "Dot-segment path traversal in relay URL is not permitted";
    return false;
  }

  auto parsed = iroh::base::RelayUrl::parse(raw_url);
  if (parsed.is_err()) {
    err_out = parsed.error().message;
    return false;
  }
  const auto& url = parsed.value();
  if (url.scheme() != "https" && url.scheme() != "wss") {
    err_out = "Relay URL must use encrypted https or wss scheme";
    return false;
  }
  const std::string_view serialized = url.as_str();
  const size_t auth_start = url.scheme().size() + 3;
  const size_t path_slash = serialized.find('/', auth_start);
  const std::string_view authority =
      (path_slash == std::string_view::npos)
          ? serialized.substr(auth_start)
          : serialized.substr(auth_start, path_slash - auth_start);
  if (authority.find('@') != std::string_view::npos) {
    err_out = "Relay URL must not include userinfo credentials";
    return false;
  }
  if (url.query().has_value() || url.fragment().has_value()) {
    err_out = "Relay URL must not include query or fragment parameters";
    return false;
  }
  if (ContainsPercent2E(url.path()) ||
      url.path().find("..") != std::string_view::npos) {
    err_out = "Dot-segment path traversal in relay URL is not permitted";
    return false;
  }

  // Reject all IPv4/IPv6 literals (loopback, RFC1918, cloud metadata, etc.).
  auto dom_opt = url.domain();
  if (!dom_opt.has_value()) {
    err_out = "IP literal relay URLs are not permitted";
    return false;
  }
  std::string_view host = *dom_opt;
  if (!host.empty() && host.back() == '.') {
    host.remove_suffix(1);
  }
  if (host.empty() || host.front() == '.' || host.back() == '.' ||
      host.find("..") != std::string_view::npos) {
    err_out = "Invalid domain dots in relay hostname";
    return false;
  }
  if (iroh::base::Ipv4Addr::parse(host).is_ok() ||
      iroh::base::host_ends_in_number(host)) {
    err_out = "Numeric/IPv4 relay hostnames are not permitted";
    return false;
  }
  if (host.find('.') == std::string_view::npos || host == "localhost" ||
      (host.size() > 10 && host.substr(host.size() - 10) == ".localhost")) {
    err_out = "Localhost or unqualified relay hostnames are not permitted";
    return false;
  }
  for (char ch : host) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
          ch == '.' || ch == '-')) {
      err_out = "Invalid characters in normalized relay domain";
      return false;
    }
  }
  if (const auto eff_port = url.port_or_known_default();
      !eff_port.has_value() || *eff_port == 0) {
    err_out = "Invalid port in relay URL";
    return false;
  }

  out_is_official_n0 = IsOfficialN0Relay(url);
  out_url = std::move(parsed.value());
  return true;
}

struct GameShape {
  int rows = 8;
  int cols = 8;
};

std::optional<GameShape> LookupGameShape(std::string_view game_id) {
  if (game_id == "othello" || game_id == "chess") return GameShape{8, 8};
  if (game_id == "go9" || game_id == "hex9") return GameShape{9, 9};
  if (game_id == "go13") return GameShape{13, 13};
  if (game_id == "go19") return GameShape{19, 19};
  if (game_id == "hex11" || game_id == "hexode") return GameShape{11, 11};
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

  if (JsonGetInt(j, "v", 0) != 1 || !j.contains("id") || !j["id"].is_string() ||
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

// Reference legal-move selector for grid games (Connect4, Hex9, Hex11, HexODE,
// Go9/13/19, Tak, Santorini opening). Plug in your own search / UCI engine here!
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

  if (game_id == "hex9" || game_id == "hex11" || game_id == "hexode") {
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

  if (game_id == "go9" || game_id == "go13" || game_id == "go19") {
    // Pass move (R*C) is always legal in Go; pick an unplayed opening star/center point first.
    const int n = shape.rows;
    const int32_t go_pass = static_cast<int32_t>(shape.rows * shape.cols);
    const int mid = n / 2;
    const int star = (n >= 13) ? 3 : 2;
    const int far = n - 1 - star;
    std::unordered_set<int32_t> played(history.begin(), history.end());
    for (int32_t sq : {
             mid * n + mid,
             star * n + star,
             star * n + far,
             far * n + star,
             far * n + far,
             star * n + mid,
             mid * n + star,
             mid * n + far,
             far * n + mid,
         }) {
      if (played.find(sq) == played.end()) return sq;
    }
    return go_pass;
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

    const size_t frame_bytes = frame.size();
    if (pending_write_ops_ >= kMaxPendingBotWriteOps ||
        frame_bytes > kMaxPendingBotWriteBytes - pending_write_bytes_) {
      std::fprintf(stderr,
                   "[bot] outbound write backlog exceeded; shutting down\n");
      Shutdown();
      return;
    }
    ++pending_write_ops_;
    pending_write_bytes_ += frame_bytes;
    auto self = shared_from_this();
    send_.write_all(std::move(frame),
                    [self, frame_bytes](
                        iroh::Result<void, iroh::quic::StreamError> res) {
                      if (self->pending_write_ops_ > 0) {
                        --self->pending_write_ops_;
                      }
                      if (self->pending_write_bytes_ >= frame_bytes) {
                        self->pending_write_bytes_ -= frame_bytes;
                      } else {
                        self->pending_write_bytes_ = 0;
                      }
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
    if (arr.size() > kMaxMoveHistoryPlies) {
      std::fprintf(stderr, "[bot] moveHistory exceeds max plies (%zu > %zu)\n",
                   arr.size(), kMaxMoveHistoryPlies);
      Shutdown();
      return;
    }
    history_.reserve(arr.size());
    for (const auto& item : arr) {
      int32_t mv = 0;
      if (JsonExtractInt32(item, mv)) {
        history_.push_back(mv);
      } else if (item.is_object()) {
        const auto mit = item.find("moveId");
        if (mit != item.end() && JsonExtractInt32(*mit, mv)) {
          history_.push_back(mv);
        }
      }
    }
  }

  void SyncClocks(const nlohmann::json& msg) {
    const auto cit = msg.find("clocks");
    if (cit == msg.end() || !cit->is_object()) return;
    const auto& clk = *cit;
    const std::string key = std::to_string(assigned_seat_);
    int64_t val = 0;
    if (const auto it = clk.find(key);
        it != clk.end() && JsonExtractInt64(*it, val)) {
      my_clock_ms_ = val;
    } else if (assigned_seat_ == 1) {
      if (const auto it1 = clk.find("p1Ms");
          it1 != clk.end() && JsonExtractInt64(*it1, val)) {
        my_clock_ms_ = val;
      }
    } else if (assigned_seat_ == 2) {
      if (const auto it2 = clk.find("p2Ms");
          it2 != clk.end() && JsonExtractInt64(*it2, val)) {
        my_clock_ms_ = val;
      }
    }
  }

  void RequestSnapshot() {
    if (finished_ || snapshot_req_in_flight_) return;
    snapshot_req_in_flight_ = true;
    SendFrame({
        {"type", "REQ_SNAPSHOT"},
        {"matchId", match_id_},
    });
  }

  void HandleMessage(const nlohmann::json& msg) {
    const std::string type = JsonGetString(msg, "type", "");
    if (type.empty()) {
      return;
    }
    if (type == "ROOM_SNAPSHOT" || type == "DESYNC_RESYNC" ||
        type == "REMATCH_START") {
      const nlohmann::json& snap =
          (type == "DESYNC_RESYNC" && msg.contains("snapshot") &&
           msg["snapshot"].is_object())
              ? msg["snapshot"]
              : msg;
      uint64_t msg_match_id = match_id_;
      const bool has_mid = JsonHasUint64(snap, "matchId", msg_match_id);
      uint64_t msg_epoch = state_epoch_;
      const bool has_epoch = JsonHasUint64(snap, "stateEpoch", msg_epoch);

      if (type == "REMATCH_START") {
        if (!has_snapshot_ || !has_mid || msg_match_id <= match_id_) {
          return;
        }
        match_id_ = msg_match_id;
        state_epoch_ = has_epoch ? msg_epoch : 0;
      } else if (has_snapshot_) {
        if (!has_mid || msg_match_id < match_id_) {
          return;
        }
        if (msg_match_id == match_id_ &&
            (!has_epoch || msg_epoch < state_epoch_)) {
          return;
        }
        if (msg_match_id > match_id_) {
          match_id_ = msg_match_id;
          state_epoch_ = has_epoch ? msg_epoch : 0;
        } else {
          state_epoch_ = msg_epoch;
        }
      } else {
        if (!has_mid || msg_match_id == 0 || !has_epoch) {
          return;
        }
        match_id_ = msg_match_id;
        state_epoch_ = msg_epoch;
      }

      has_snapshot_ = true;
      snapshot_req_in_flight_ = false;
      pending_move_.reset();
      const int seat = JsonGetInt(snap, "assignedSeat", assigned_seat_);
      if (seat >= 0 && seat <= 2) {
        assigned_seat_ = seat;
      }
      const int next_turn = JsonGetInt(snap, "turn", 1);
      if (next_turn == 1 || next_turn == 2) {
        turn_ = next_turn;
      }
      match_ended_ = JsonGetBool(snap, "matchEnded", false);
      if (const auto hit = snap.find("moveHistory"); hit != snap.end()) {
        SyncMoveHistory(*hit);
        if (finished_) return;
      } else if (type == "REMATCH_START") {
        history_.clear();
      }
      SyncClocks(snap);
      std::printf("[bot] %s seat=%d ply=%zu turn=%d epoch=%llu\n", type.c_str(),
                  assigned_seat_, history_.size(), turn_,
                  static_cast<unsigned long long>(state_epoch_));
      MaybePlayTurn();
      return;
    }

    if (type == "MOVE_ACK") {
      if (!has_snapshot_) return;
      uint64_t msg_match_id = 0;
      const bool has_mid = JsonHasUint64(msg, "matchId", msg_match_id);
      if (!has_mid || msg_match_id != match_id_) return;
      uint64_t msg_epoch = 0;
      const bool has_epoch = JsonHasUint64(msg, "stateEpoch", msg_epoch);
      if (!has_epoch || msg_epoch < state_epoch_) return;

      if (pending_move_.has_value()) {
        const PendingMove pm = *pending_move_;
        const bool has_ply = msg.contains("ply");
        int wire_ply_i = static_cast<int>(pm.ply);
        if (has_ply && !JsonExtractInt32(msg["ply"], wire_ply_i)) {
          pending_move_.reset();
          RequestSnapshot();
          return;
        }
        bool move_matches = true;
        if (const auto mit = msg.find("moveId"); mit != msg.end()) {
          int32_t wire_mv = 0;
          if (!JsonExtractInt32(*mit, wire_mv) || wire_mv != pm.move_id) {
            move_matches = false;
          }
        }
        if (pm.match_id == match_id_ && wire_ply_i >= 1 &&
            static_cast<size_t>(wire_ply_i) == pm.ply &&
            pm.ply == history_.size() + 1 && move_matches) {
          if (history_.size() >= kMaxMoveHistoryPlies) {
            std::fprintf(stderr,
                         "[bot] move history exceeded cap (%zu); closing\n",
                         kMaxMoveHistoryPlies);
            Shutdown();
            return;
          }
          state_epoch_ = msg_epoch;
          history_.push_back(pm.move_id);
          pending_move_.reset();
        } else {
          pending_move_.reset();
          RequestSnapshot();
          return;
        }
      } else if (msg.contains("ply")) {
        int32_t wire_ply_i = 0;
        if (!JsonExtractInt32(msg["ply"], wire_ply_i) || wire_ply_i < 0 ||
            static_cast<size_t>(wire_ply_i) != history_.size()) {
          RequestSnapshot();
          return;
        }
        state_epoch_ = msg_epoch;
      } else {
        state_epoch_ = msg_epoch;
      }

      const int next_turn = JsonGetInt(msg, "turn", turn_);
      if (next_turn == 1 || next_turn == 2) {
        turn_ = next_turn;
      }
      SyncClocks(msg);
      MaybePlayTurn();
      return;
    }

    if (type == "MOVE_NACK") {
      if (!has_snapshot_) return;
      uint64_t msg_match_id = 0;
      const bool has_mid = JsonHasUint64(msg, "matchId", msg_match_id);
      if (!has_mid || msg_match_id != match_id_) return;
      uint64_t msg_epoch = 0;
      const bool has_epoch = JsonHasUint64(msg, "stateEpoch", msg_epoch);
      if (!has_epoch || msg_epoch < state_epoch_) return;
      pending_move_.reset();
      if (const auto eit = msg.find("expectedPly"); eit != msg.end()) {
        int32_t expected_ply = -1;
        if (!JsonExtractInt32(*eit, expected_ply) || expected_ply < 0 ||
            static_cast<size_t>(expected_ply) != history_.size()) {
          RequestSnapshot();
          return;
        }
      }
      state_epoch_ = msg_epoch;
      const int next_turn = JsonGetInt(msg, "turn", turn_);
      if (next_turn == 1 || next_turn == 2) {
        turn_ = next_turn;
      }
      SyncClocks(msg);
      MaybePlayTurn();
      return;
    }

    if (type == "MOVE_EVENT") {
      if (!has_snapshot_) return;
      uint64_t msg_match_id = 0;
      const bool has_mid = JsonHasUint64(msg, "matchId", msg_match_id);
      if (!has_mid || msg_match_id != match_id_) return;
      uint64_t msg_epoch = 0;
      const bool has_epoch = JsonHasUint64(msg, "stateEpoch", msg_epoch);
      if (!has_epoch || msg_epoch <= state_epoch_) return;

      const auto mit = msg.find("moveId");
      int32_t mv = 0;
      if (mit == msg.end() || !JsonExtractInt32(*mit, mv)) {
        return;
      }
      int32_t wire_ply_i = static_cast<int32_t>(history_.size() + 1);
      if (const auto pit = msg.find("ply"); pit != msg.end()) {
        if (!JsonExtractInt32(*pit, wire_ply_i) || wire_ply_i < 1) {
          RequestSnapshot();
          return;
        }
      }
      const size_t wire_ply = static_cast<size_t>(wire_ply_i);
      if (wire_ply <= history_.size()) {
        // Ignore duplicate/stale move events without mutating stateEpoch or turn.
        return;
      }
      if (wire_ply > history_.size() + 1) {
        RequestSnapshot();
        return;
      }
      if (history_.size() >= kMaxMoveHistoryPlies) {
        std::fprintf(stderr,
                     "[bot] move history exceeded cap (%zu); closing\n",
                     kMaxMoveHistoryPlies);
        Shutdown();
        return;
      }
      state_epoch_ = msg_epoch;
      pending_move_.reset();
      history_.push_back(mv);
      const int next_turn = JsonGetInt(msg, "turn", turn_);
      if (next_turn == 1 || next_turn == 2) {
        turn_ = next_turn;
      }
      SyncClocks(msg);
      MaybePlayTurn();
      return;
    }

    if (type == "TAKEBACK_APPLIED") {
      if (!has_snapshot_) return;
      uint64_t msg_match_id = 0;
      const bool has_mid = JsonHasUint64(msg, "matchId", msg_match_id);
      if (!has_mid || msg_match_id != match_id_) return;
      uint64_t msg_epoch = 0;
      const bool has_epoch = JsonHasUint64(msg, "stateEpoch", msg_epoch);
      if (!has_epoch || msg_epoch <= state_epoch_) return;
      pending_move_.reset();
      const auto tit = msg.find("targetPly");
      int32_t target_ply = -1;
      if (tit == msg.end() || !JsonExtractInt32(*tit, target_ply) ||
          target_ply < 0 || static_cast<size_t>(target_ply) > history_.size()) {
        RequestSnapshot();
        return;
      }
      state_epoch_ = msg_epoch;
      const int next_turn = JsonGetInt(msg, "turn", turn_);
      if (next_turn == 1 || next_turn == 2) {
        turn_ = next_turn;
      }
      history_.resize(static_cast<size_t>(target_ply));
      SyncClocks(msg);
      MaybePlayTurn();
      return;
    }

    if (type == "DRAW_OFFER") {
      if (!has_snapshot_) return;
      uint64_t msg_match_id = 0;
      if (!JsonHasUint64(msg, "matchId", msg_match_id) ||
          msg_match_id != match_id_) {
        return;
      }
      SendFrame({
          {"type", "DRAW_RESPONSE"},
          {"matchId", match_id_},
          {"offerId", JsonGetString(msg, "offerId", "")},
          {"accept", false},
      });
      return;
    }

    if (type == "TAKEBACK_REQUEST") {
      if (!has_snapshot_) return;
      uint64_t msg_match_id = 0;
      if (!JsonHasUint64(msg, "matchId", msg_match_id) ||
          msg_match_id != match_id_) {
        return;
      }
      SendFrame({
          {"type", "TAKEBACK_RESPONSE"},
          {"matchId", match_id_},
          {"reqId", JsonGetString(msg, "reqId", "")},
          {"accept", false},
      });
      return;
    }

    if (type == "REMATCH_OFFER" && cfg_.auto_rematch) {
      if (!has_snapshot_) return;
      uint64_t msg_match_id = 0;
      if (!JsonHasUint64(msg, "matchId", msg_match_id) ||
          msg_match_id != match_id_) {
        return;
      }
      SendFrame({
          {"type", "REMATCH_RESPONSE"},
          {"matchId", match_id_},
          {"accept", true},
      });
      return;
    }

    if (type == "MATCH_END") {
      if (!has_snapshot_ || match_ended_) return;
      uint64_t msg_match_id = 0;
      if (!JsonHasUint64(msg, "matchId", msg_match_id) ||
          msg_match_id != match_id_) {
        return;
      }
      uint64_t msg_epoch = 0;
      const bool has_epoch = JsonHasUint64(msg, "stateEpoch", msg_epoch);
      if (!has_epoch || msg_epoch < state_epoch_) return;
      state_epoch_ = msg_epoch;
      pending_move_.reset();
      match_ended_ = true;
      std::printf("[bot] MATCH_END reason=%s winner=%d finalPly=%d\n",
                  JsonGetString(msg, "reason", "").c_str(),
                  JsonGetInt(msg, "winner", 0),
                  JsonGetInt(msg, "finalPly", static_cast<int>(history_.size())));
      if (!cfg_.auto_rematch) {
        Shutdown();
      }
      return;
    }

    if (type == "ERROR") {
      std::fprintf(stderr, "[bot] server ERROR code=%s msg=%s\n",
                   JsonGetString(msg, "code", "").c_str(),
                   JsonGetString(msg, "message", "").c_str());
      if (JsonGetBool(msg, "fatal", true)) {
        Shutdown();
      }
    }
  }

  void MaybePlayTurn() {
    if (finished_ || match_ended_ || !has_snapshot_ ||
        pending_move_.has_value() ||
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

    if (history_.size() >= kMaxMoveHistoryPlies) {
      std::fprintf(stderr, "[bot] move history reached cap (%zu); closing\n",
                   kMaxMoveHistoryPlies);
      Shutdown();
      return;
    }
    const size_t next_ply = history_.size() + 1;
    pending_move_ = PendingMove{match_id_, state_epoch_, next_ply, *mv};

    nlohmann::json move_msg = {
        {"type", "MOVE"},
        {"matchId", match_id_},
        {"stateEpoch", state_epoch_},
        {"ply", next_ply},
        {"moveId", *mv},
        {"stateHash", nullptr},
        {"clockRemainingMs", remaining_ms},
        {"turnElapsedMs", elapsed_ms},
    };
    std::printf("[bot] playing moveId=%d at ply=%zu\n", *mv, next_ply);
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

  struct PendingMove {
    uint64_t match_id = 0;
    uint64_t state_epoch = 0;
    size_t ply = 0;
    int32_t move_id = 0;
  };

  uint64_t match_id_ = 1;
  uint64_t state_epoch_ = 0;
  int assigned_seat_ = 0;
  int turn_ = 1;
  int64_t my_clock_ms_ = 0;
  bool has_snapshot_ = false;
  bool snapshot_req_in_flight_ = false;
  bool match_ended_ = false;
  bool finished_ = false;
  size_t pending_write_ops_ = 0;
  size_t pending_write_bytes_ = 0;
  std::optional<PendingMove> pending_move_;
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
  iroh::base::RelayUrl validated_relay;
  bool is_official_n0 = false;
  std::string relay_err;
  if (!ValidateBotRelayUrl(cfg.relay_url, validated_relay, is_official_n0,
                           relay_err)) {
    std::fprintf(stderr, "Invalid relay URL: %s\n", relay_err.c_str());
    return 1;
  }

  iroh::io::NativeEventLoop loop;
  iroh::io::NativeHttpClient http(&loop);
  iroh::io::NativeWebSocketClient ws(&loop);
  http.set_block_private_ips(true);
  ws.set_block_private_ips(true);

  iroh::quic::QuicTransportConfig qcfg;
  qcfg.max_concurrent_bidi_streams = 2;
  qcfg.max_concurrent_uni_streams = 0;
  qcfg.max_datagram_frame_size = 0;
  qcfg.initial_max_stream_data = 128ULL * 1024ULL;
  qcfg.initial_max_data = 256ULL * 1024ULL;
  qcfg.enable_0rtt = false;

  auto ep_builder =
      iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
          .relay_mode(iroh::endpoint::RelayMode::custom_urls({validated_relay}))
          .net_report_config(iroh::net::net_report::NetReportConfig::minimal())
          .transport_config(qcfg);
  if (is_official_n0) {
    ep_builder.min_relay_protocol_version(iroh::relay::ProtocolVersion::V3);
  }
  auto ep_res = ep_builder.bind(loop, http, ws);
  if (ep_res.is_err()) {
    std::fprintf(stderr, "Endpoint::bind failed: %s\n",
                 ep_res.error().message.c_str());
    return 1;
  }

  iroh::endpoint::Endpoint endpoint = std::move(ep_res.value());
  iroh::base::EndpointAddr target(peer_id_res.value());
  target.with_relay_url(validated_relay);

  std::printf("[bot] local_id=%s dialing host=%s via %s (game=%s)\n",
              endpoint.id().to_string().c_str(), cfg.peer_id_hex.c_str(),
              validated_relay.as_str().c_str(), cfg.game_id.c_str());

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
