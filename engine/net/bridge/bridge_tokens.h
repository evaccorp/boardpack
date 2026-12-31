#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "iroh/base/relay_url.hpp"

namespace bp::bridge {

inline constexpr size_t kMaxTicketChars = 512;
inline constexpr size_t kMaxRelayUrlChars = 256;
inline constexpr int kDefaultMaxSpectators = 16;
inline constexpr int kMaxSpectatorsLimit = 100;

struct ClockConfig {
  int64_t base_ms = 0;
  int64_t inc_ms = 0;

  bool is_timed() const noexcept { return base_ms > 0; }
};

struct ValidatedRelayInfo {
  iroh::base::RelayUrl url;
  std::string canonical_https_url;
  std::string hostname;
  bool is_official_n0 = false;
  bool is_staging_n0 = false;
};

// Local WebSocket pairing token: bplocal1_<base64url({"v":1,"g":...,"p":...,"t":...})>
struct LocalBridgeToken {
  std::string game_id;
  uint16_t port = 0;
  std::string token_hex;
};

// Encrypted iroh QUIC pairing token:
// bpbot1_<base64url({"v":1,"g":...,"id":...,"r":...,"t":...,"pk":0|1})>
struct IrohBridgeToken {
  std::string game_id;
  std::string endpoint_id_hex;
  std::string relay_url;
  bool is_official_n0 = false;
  bool enable_pkarr = false;
  std::string token_hex;
};

// Standard BoardPack multiplayer invite ticket: bp1_<base64url(JSON)>
struct MatchInviteTicket {
  std::string token;
  std::string game_id;
  int rows = 0;
  int cols = 0;
  std::string endpoint_id_hex;
  std::string relay_url;
  bool is_official_n0 = false;
  bool is_staging_n0 = false;
  bool enable_pkarr = false;
  std::string host_name = "Host";
  std::string policy = "fair";  // "fair" or "open"
  bool allow_spectators = true;
  int max_spectators = kDefaultMaxSpectators;
  bool allow_ai_seats = true;
  ClockConfig clock_cfg;
  std::string go_rules;  // "chinese", "japanese", or "" for non-Go
};

// Known game shape lookup independent of C rule shims (mirrors bridge_rules).
struct KnownGameShape {
  std::string_view game_id;
  int rows = 0;
  int cols = 0;
  bool is_go = false;
};
std::optional<KnownGameShape> LookupKnownGameShape(std::string_view game_id);

// Validates a relay URL identically to bp_native_bot_example.cc and
// boardpack_online.js (https/wss only, no IP literals/localhost/userinfo/query/
// fragment/dot-segments, official n0 allowlist check).
bool ValidateRelayUrl(std::string_view raw_url, ValidatedRelayInfo& out_info,
                      std::string& err_out);

// Expands shorthand --relay presets ("use1-1", "usw1-1", "euc1-1", "aps1-1",
// "use1-1-staging", "euc1-1-staging") or returns `raw_spec` unchanged.
// Note: "auto" returns empty string to signal RelayMode::default_mode().
std::string ExpandRelayFlagPreset(std::string_view raw_spec);

// Parses CLI clock strings such as "untimed", "0", "3+2", "5+3", "10+5",
// "15+10", or "<minutes>+<inc_seconds>".
std::optional<ClockConfig> ParseClockSpecString(std::string_view raw_spec,
                                                std::string& err_out);
bool ValidateClockConfig(const ClockConfig& cfg, std::string& err_out);

// Normalizes Go scoring rules ("chinese"/"cn"/"" -> "chinese",
// "japanese"/"jp" -> "japanese"; non-Go games -> "" and reject non-empty spec).
std::optional<std::string> ValidateAndNormalizeGoRules(std::string_view raw_spec,
                                                       std::string_view game_id,
                                                       std::string& err_out);

// Local WebSocket pairing token & URL codecs.
std::optional<std::string> EncodeLocalBridgeToken(const LocalBridgeToken& tok,
                                                  std::string& err_out);
std::optional<LocalBridgeToken> DecodeLocalBridgeToken(std::string_view raw,
                                                       std::string& err_out);
// Formats ws://127.0.0.1:<port>#token=<hex>
std::string FormatLocalBridgeWsUrl(uint16_t port, std::string_view token_hex);
// Parses ws://127.0.0.1:<port>#token=<hex> (requires `fallback_game_id`).
std::optional<LocalBridgeToken> ParseLocalBridgeWsUrl(
    std::string_view raw_url, std::string_view fallback_game_id,
    std::string& err_out);

// Encrypted iroh QUIC pairing token codecs.
std::optional<std::string> EncodeIrohBridgeToken(const IrohBridgeToken& tok,
                                                 std::string& err_out);
std::optional<IrohBridgeToken> DecodeIrohBridgeToken(std::string_view raw,
                                                     std::string& err_out);

// BoardPack match ticket codecs (exact parity with boardpack_online.js
// encodeTicket / decodeTicket).
std::optional<std::string> EncodeMatchTicket(const MatchInviteTicket& spec,
                                             std::string& err_out);
std::optional<MatchInviteTicket> DecodeMatchTicket(std::string_view raw,
                                                   std::string& err_out);

}  // namespace bp::bridge
