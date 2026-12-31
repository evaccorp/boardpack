#include "engine/net/bridge/bridge_tokens.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <span>

#include <nlohmann/json.hpp>

#include "engine/net/bridge/json_util.h"
#include "iroh/base/encoding.hpp"
#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"

namespace bp::bridge {

namespace {

constexpr std::array<KnownGameShape, 10> kKnownGames = {{
    {"othello", 8, 8, false},
    {"chess", 8, 8, false},
    {"go9", 9, 9, true},
    {"go13", 13, 13, true},
    {"go19", 19, 19, true},
    {"hex9", 9, 9, false},
    {"hex11", 11, 11, false},
    {"connect4", 6, 7, false},
    {"tak", 5, 5, false},
    {"santorini", 5, 5, false},
}};

bool ContainsPercent2E(std::string_view s) {
  for (size_t i = 0; i + 2 < s.size(); ++i) {
    if (s[i] == '%' && s[i + 1] == '2' &&
        (s[i + 2] == 'e' || s[i + 2] == 'E')) {
      return true;
    }
  }
  return false;
}

bool ContainsQueryTicketParam(std::string_view s) {
  const std::string lower = AsciiToLower(s);
  for (std::string_view key : {"?room=", "&room=", "?join=", "&join=",
                               "?ticket=", "&ticket="}) {
    if (lower.find(key) != std::string_view::npos) return true;
  }
  return false;
}

bool IsBase64UrlChars(std::string_view s) {
  if (s.empty() || (s.size() % 4) == 1) return false;
  for (char ch : s) {
    const unsigned char c = static_cast<unsigned char>(ch);
    const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || ch == '-' || ch == '_';
    if (!ok) return false;
  }
  return true;
}

void ClassifyOfficialN0(const iroh::base::RelayUrl& url,
                        bool& out_is_official,
                        bool& out_is_staging) {
  out_is_official = false;
  out_is_staging = false;
  const auto eff_port = url.port_or_known_default();
  if (!eff_port.has_value() || *eff_port != 443 || url.path() != "/") {
    return;
  }
  auto dom_opt = url.domain();
  if (!dom_opt.has_value()) return;
  std::string_view host = *dom_opt;
  if (!host.empty() && host.back() == '.') {
    host.remove_suffix(1);
  }
  constexpr std::string_view kProdSuffix = ".relay.n0.iroh.link";
  constexpr std::string_view kStagingSuffix = ".staging-relay.n0.iroh.link";
  std::string_view prefix;
  bool staging = false;
  if (host.size() > kStagingSuffix.size() &&
      host.substr(host.size() - kStagingSuffix.size()) == kStagingSuffix) {
    prefix = host.substr(0, host.size() - kStagingSuffix.size());
    staging = true;
  } else if (host.size() > kProdSuffix.size() &&
             host.substr(host.size() - kProdSuffix.size()) == kProdSuffix) {
    prefix = host.substr(0, host.size() - kProdSuffix.size());
  } else {
    return;
  }
  const size_t dash = prefix.find('-');
  if (dash == std::string_view::npos || dash < 2 || dash > 16 ||
      dash + 1 >= prefix.size() || (prefix.size() - dash - 1) > 4) {
    return;
  }
  for (size_t i = 0; i < dash; ++i) {
    const unsigned char c = static_cast<unsigned char>(prefix[i]);
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return;
  }
  for (size_t i = dash + 1; i < prefix.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(prefix[i]);
    if (!(c >= '0' && c <= '9')) return;
  }
  out_is_official = true;
  out_is_staging = staging;
}

std::string EncodeJsonBase64Url(const nlohmann::ordered_json& payload) {
  const std::string s = payload.dump();
  return iroh::base::base64url_encode_nopad(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(s.data()), s.size()));
}

std::optional<nlohmann::json> DecodePrefixedJsonToken(std::string_view raw,
                                                      std::string_view prefix,
                                                      std::string& err_out) {
  std::string_view s = TrimAsciiWhitespace(raw);
  if (s.empty()) {
    err_out = "Empty token";
    return std::nullopt;
  }
  if (s.size() > kMaxTicketChars) {
    err_out = "Token exceeds maximum length (512 chars)";
    return std::nullopt;
  }
  if (s.size() <= prefix.size() || s.substr(0, prefix.size()) != prefix) {
    err_out = "Expected token starting with '" + std::string(prefix) + "'";
    return std::nullopt;
  }
  std::string_view b64 = s.substr(prefix.size());
  if (!IsBase64UrlChars(b64)) {
    err_out = "Invalid base64url characters or length in token";
    return std::nullopt;
  }
  auto decoded = iroh::base::base64url_decode_nopad(b64);
  if (decoded.is_err()) {
    err_out = "Base64url decode failed: " + decoded.error().message;
    return std::nullopt;
  }
  const auto& bytes = decoded.value();
  const std::string json_str(reinterpret_cast<const char*>(bytes.data()),
                             bytes.size());
  nlohmann::json j =
      nlohmann::json::parse(json_str, nullptr, /*allow_exceptions=*/false);
  if (j.is_discarded() || !j.is_object()) {
    err_out = "Malformed JSON object inside token";
    return std::nullopt;
  }
  if (JsonGetInt(j, "v", -1) != 1) {
    err_out = "Unsupported token protocol version (expected v=1)";
    return std::nullopt;
  }
  return j;
}

}  // namespace

std::optional<KnownGameShape> LookupKnownGameShape(std::string_view game_id) {
  const std::string lower = AsciiToLower(game_id);
  for (const auto& g : kKnownGames) {
    if (g.game_id == lower) return g;
  }
  return std::nullopt;
}

bool ValidateRelayUrl(std::string_view raw_url, ValidatedRelayInfo& out_info,
                      std::string& err_out) {
  const std::string_view trimmed = TrimAsciiWhitespace(raw_url);
  if (trimmed.empty() || trimmed.size() > kMaxRelayUrlChars) {
    err_out = "Relay URL is empty or exceeds 256 chars";
    return false;
  }
  for (char ch : trimmed) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c <= 0x20 || c >= 0x7F || ch == '\\') {
      err_out =
          "Relay URL contains forbidden control, non-ASCII, whitespace, or "
          "backslash characters";
      return false;
    }
  }
  if (ContainsPercent2E(trimmed) ||
      trimmed.find("/..") != std::string_view::npos ||
      trimmed.find("../") != std::string_view::npos) {
    err_out = "Dot-segment path traversal in relay URL is not permitted";
    return false;
  }

  auto parsed = iroh::base::RelayUrl::parse(trimmed);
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
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || ch == '.' ||
          ch == '-')) {
      err_out = "Invalid characters in normalized relay domain";
      return false;
    }
  }
  const auto eff_port = url.port_or_known_default();
  if (!eff_port.has_value() || *eff_port == 0) {
    err_out = "Invalid port in relay URL";
    return false;
  }

  bool is_official = false;
  bool is_staging = false;
  ClassifyOfficialN0(url, is_official, is_staging);

  std::string canon_path(url.path());
  if (canon_path.empty() || canon_path.back() != '/') {
    canon_path.push_back('/');
  }
  std::string canon_https = "https://";
  canon_https.append(host);
  if (url.port().has_value()) {
    canon_https.push_back(':');
    canon_https.append(std::to_string(*url.port()));
  }
  canon_https.append(canon_path);

  out_info.url = std::move(parsed.value());
  out_info.canonical_https_url = std::move(canon_https);
  out_info.hostname = std::string(host);
  out_info.is_official_n0 = is_official;
  out_info.is_staging_n0 = is_staging;
  return true;
}

std::string ExpandRelayFlagPreset(std::string_view raw_spec) {
  const std::string lower = AsciiToLower(TrimAsciiWhitespace(raw_spec));
  if (lower.empty() || lower == "auto" || lower == "default" ||
      lower == "n0") {
    return "";
  }
  if (lower == "use1-1" || lower == "usw1-1" || lower == "euc1-1" ||
      lower == "aps1-1") {
    return "https://" + lower + ".relay.n0.iroh.link/";
  }
  if (lower == "use1-1-staging") {
    return "https://use1-1.staging-relay.n0.iroh.link/";
  }
  if (lower == "euc1-1-staging") {
    return "https://euc1-1.staging-relay.n0.iroh.link/";
  }
  return std::string(TrimAsciiWhitespace(raw_spec));
}

bool ValidateClockConfig(const ClockConfig& cfg, std::string& err_out) {
  if (cfg.base_ms != 0 && (cfg.base_ms < 10000 || cfg.base_ms > 10800000)) {
    err_out = "Clock base time must be 0 or between 10s and 3h";
    return false;
  }
  if (cfg.inc_ms < 0 || cfg.inc_ms > 180000 ||
      (cfg.base_ms == 0 && cfg.inc_ms > 0)) {
    err_out = "Clock increment must be between 0s and 180s";
    return false;
  }
  return true;
}

std::optional<ClockConfig> ParseClockSpecString(std::string_view raw_spec,
                                                std::string& err_out) {
  const std::string lower = AsciiToLower(TrimAsciiWhitespace(raw_spec));
  if (lower.empty() || lower == "untimed" || lower == "none" || lower == "0") {
    return ClockConfig{0, 0};
  }
  const size_t plus = lower.find('+');
  std::string min_part =
      (plus == std::string::npos) ? lower : lower.substr(0, plus);
  std::string inc_part =
      (plus == std::string::npos) ? "0" : lower.substr(plus + 1);
  if (min_part.empty() || inc_part.empty()) {
    err_out = "Invalid clock spec (expected 'untimed' or '<mins>+<inc_sec>')";
    return std::nullopt;
  }
  char* end1 = nullptr;
  const double mins = std::strtod(min_part.c_str(), &end1);
  char* end2 = nullptr;
  const double inc_sec = std::strtod(inc_part.c_str(), &end2);
  if (end1 != min_part.c_str() + min_part.size() ||
      end2 != inc_part.c_str() + inc_part.size() || !std::isfinite(mins) ||
      !std::isfinite(inc_sec) || mins < 0.0 || inc_sec < 0.0) {
    err_out = "Invalid numeric values in clock spec";
    return std::nullopt;
  }
  ClockConfig cfg;
  cfg.base_ms = static_cast<int64_t>(std::llround(mins * 60000.0));
  cfg.inc_ms = static_cast<int64_t>(std::llround(inc_sec * 1000.0));
  if (!ValidateClockConfig(cfg, err_out)) {
    return std::nullopt;
  }
  return cfg;
}

std::optional<std::string> ValidateAndNormalizeGoRules(
    std::string_view raw_spec, std::string_view game_id, std::string& err_out) {
  auto shape = LookupKnownGameShape(game_id);
  if (!shape.has_value()) {
    err_out = "Unknown gameId: " + std::string(game_id);
    return std::nullopt;
  }
  const std::string lower = AsciiToLower(TrimAsciiWhitespace(raw_spec));
  if (!shape->is_go) {
    if (!lower.empty()) {
      err_out = "Go scoring rules are only valid for Go games (go9/go13/go19)";
      return std::nullopt;
    }
    return std::string{};
  }
  if (lower.empty() || lower == "chinese" || lower == "cn" || lower == "0") {
    return std::string("chinese");
  }
  if (lower == "japanese" || lower == "jp" || lower == "1") {
    return std::string("japanese");
  }
  err_out = "Invalid Go scoring rules (expected chinese or japanese)";
  return std::nullopt;
}

std::optional<std::string> EncodeLocalBridgeToken(const LocalBridgeToken& tok,
                                                  std::string& err_out) {
  auto shape = LookupKnownGameShape(tok.game_id);
  if (!shape.has_value()) {
    err_out = "Unknown gameId in local bridge token: " + tok.game_id;
    return std::nullopt;
  }
  if (tok.port < 1024) {
    err_out = "Local bridge port must be in 1024..65535";
    return std::nullopt;
  }
  auto norm_tok = NormalizeHexToken(tok.token_hex, 32, 32);
  if (!norm_tok.has_value()) {
    err_out = "Local bridge token secret must be 32 hex chars";
    return std::nullopt;
  }
  nlohmann::ordered_json j;
  j["v"] = 1;
  j["g"] = std::string(shape->game_id);
  j["p"] = static_cast<int>(tok.port);
  j["t"] = *norm_tok;
  std::string encoded = "bplocal1_" + EncodeJsonBase64Url(j);
  if (encoded.size() > kMaxTicketChars) {
    err_out = "Encoded bplocal1 token exceeds MAX_TICKET_CHARS";
    return std::nullopt;
  }
  return encoded;
}

std::optional<LocalBridgeToken> DecodeLocalBridgeToken(std::string_view raw,
                                                       std::string& err_out) {
  auto j_opt = DecodePrefixedJsonToken(raw, "bplocal1_", err_out);
  if (!j_opt.has_value()) return std::nullopt;
  const auto& j = *j_opt;

  const std::string g = AsciiToLower(JsonGetString(j, "g", ""));
  if (!LookupKnownGameShape(g).has_value()) {
    err_out = "Unknown gameId in bplocal1 token";
    return std::nullopt;
  }
  const int port = JsonGetInt(j, "p", 0);
  if (port < 1024 || port > 65535) {
    err_out = "Port in bplocal1 token must be in 1024..65535";
    return std::nullopt;
  }
  auto norm_tok = NormalizeHexToken(JsonGetString(j, "t", ""), 32, 32);
  if (!norm_tok.has_value()) {
    err_out = "Invalid 32-char hex secret token in bplocal1 token";
    return std::nullopt;
  }

  LocalBridgeToken out;
  out.game_id = g;
  out.port = static_cast<uint16_t>(port);
  out.token_hex = std::move(*norm_tok);
  return out;
}

std::string FormatLocalBridgeWsUrl(uint16_t port, std::string_view token_hex) {
  return "ws://127.0.0.1:" + std::to_string(port) +
         "#token=" + AsciiToLower(token_hex);
}

std::optional<LocalBridgeToken> ParseLocalBridgeWsUrl(
    std::string_view raw_url, std::string_view fallback_game_id,
    std::string& err_out) {
  const std::string_view s = TrimAsciiWhitespace(raw_url);
  constexpr std::string_view kPrefix = "ws://127.0.0.1:";
  if (s.size() <= kPrefix.size() ||
      AsciiToLower(s.substr(0, kPrefix.size())) != kPrefix) {
    err_out = "Local bridge WS URL must start with ws://127.0.0.1:<port>";
    return std::nullopt;
  }
  std::string_view rest = s.substr(kPrefix.size());
  const size_t hash_pos = rest.find('#');
  if (hash_pos == std::string_view::npos) {
    err_out = "Local bridge WS URL missing #token=<hex> fragment";
    return std::nullopt;
  }
  std::string_view host_tail = rest.substr(0, hash_pos);
  std::string_view frag = rest.substr(hash_pos + 1);
  if (!host_tail.empty() && host_tail.back() == '/') {
    host_tail.remove_suffix(1);
  }
  if (host_tail.empty() || host_tail.find_first_not_of("0123456789") !=
                               std::string_view::npos) {
    err_out = "Invalid numeric port in ws://127.0.0.1:<port>";
    return std::nullopt;
  }
  uint32_t port_num = 0;
  auto [ptr, ec] = std::from_chars(
      host_tail.data(), host_tail.data() + host_tail.size(), port_num);
  if (ec != std::errc{} || ptr != host_tail.data() + host_tail.size() ||
      port_num < 1024 || port_num > 65535) {
    err_out = "Port in ws://127.0.0.1:<port> must be in 1024..65535";
    return std::nullopt;
  }
  constexpr std::string_view kTokPrefix = "token=";
  if (frag.size() <= kTokPrefix.size() ||
      AsciiToLower(frag.substr(0, kTokPrefix.size())) != kTokPrefix) {
    err_out = "Expected #token=<hex> fragment in local bridge WS URL";
    return std::nullopt;
  }
  std::string_view tok_raw = frag.substr(kTokPrefix.size());
  const size_t amp = tok_raw.find('&');
  if (amp != std::string_view::npos) {
    tok_raw = tok_raw.substr(0, amp);
  }
  auto norm_tok =
      NormalizeHexToken(tok_raw, 1, 128, /*require_even=*/false);
  if (!norm_tok.has_value()) {
    err_out = "Invalid hex token in local bridge WS URL";
    return std::nullopt;
  }
  std::string game_lower = AsciiToLower(TrimAsciiWhitespace(fallback_game_id));
  if (!game_lower.empty() && !LookupKnownGameShape(game_lower).has_value()) {
    err_out = "Unknown gameId: " + game_lower;
    return std::nullopt;
  }
  LocalBridgeToken out;
  out.game_id = std::move(game_lower);
  out.port = static_cast<uint16_t>(port_num);
  out.token_hex = std::move(*norm_tok);
  return out;
}

std::optional<std::string> EncodeIrohBridgeToken(const IrohBridgeToken& tok,
                                                 std::string& err_out) {
  auto shape = LookupKnownGameShape(tok.game_id);
  if (!shape.has_value()) {
    err_out = "Unknown gameId in iroh bridge token: " + tok.game_id;
    return std::nullopt;
  }
  const std::string id_lower = AsciiToLower(tok.endpoint_id_hex);
  if (id_lower.size() != 64 || !IsValidLowerHex(id_lower) ||
      iroh::base::EndpointId::from_str(id_lower).is_err()) {
    err_out = "Invalid 64-hex EndpointId in iroh bridge token";
    return std::nullopt;
  }
  ValidatedRelayInfo rinfo;
  if (!ValidateRelayUrl(tok.relay_url, rinfo, err_out)) {
    return std::nullopt;
  }
  auto norm_tok = NormalizeHexToken(tok.token_hex, 32, 32);
  if (!norm_tok.has_value()) {
    err_out = "iroh bridge token secret must be 32 hex chars";
    return std::nullopt;
  }
  nlohmann::ordered_json j;
  j["v"] = 1;
  j["g"] = std::string(shape->game_id);
  j["id"] = id_lower;
  j["r"] = rinfo.canonical_https_url;
  j["t"] = *norm_tok;
  j["pk"] = (rinfo.is_official_n0 && tok.enable_pkarr) ? 1 : 0;
  std::string encoded = "bpbot1_" + EncodeJsonBase64Url(j);
  if (encoded.size() > kMaxTicketChars) {
    err_out = "Encoded bpbot1 token exceeds MAX_TICKET_CHARS";
    return std::nullopt;
  }
  return encoded;
}

std::optional<IrohBridgeToken> DecodeIrohBridgeToken(std::string_view raw,
                                                     std::string& err_out) {
  auto j_opt = DecodePrefixedJsonToken(raw, "bpbot1_", err_out);
  if (!j_opt.has_value()) return std::nullopt;
  const auto& j = *j_opt;

  const std::string g = AsciiToLower(JsonGetString(j, "g", ""));
  if (!LookupKnownGameShape(g).has_value()) {
    err_out = "Unknown gameId in bpbot1 token";
    return std::nullopt;
  }
  const std::string id = AsciiToLower(JsonGetString(j, "id", ""));
  if (id.size() != 64 || !IsValidLowerHex(id) ||
      iroh::base::EndpointId::from_str(id).is_err()) {
    err_out = "Invalid 64-hex EndpointId in bpbot1 token";
    return std::nullopt;
  }
  ValidatedRelayInfo rinfo;
  if (!ValidateRelayUrl(JsonGetString(j, "r", ""), rinfo, err_out)) {
    return std::nullopt;
  }
  auto norm_tok = NormalizeHexToken(JsonGetString(j, "t", ""), 32, 32);
  if (!norm_tok.has_value()) {
    err_out = "Invalid 32-char hex secret in bpbot1 token";
    return std::nullopt;
  }
  int pk_val = 0;
  if (j.contains("pk")) {
    if (j["pk"].is_boolean()) {
      pk_val = j["pk"].get<bool>() ? 1 : 0;
    } else {
      pk_val = JsonGetInt(j, "pk", -1);
      if (pk_val != 0 && pk_val != 1) {
        err_out = "Invalid pk flag in bpbot1 token (expected 0 or 1)";
        return std::nullopt;
      }
    }
  }

  IrohBridgeToken out;
  out.game_id = g;
  out.endpoint_id_hex = id;
  out.relay_url = rinfo.canonical_https_url;
  out.is_official_n0 = rinfo.is_official_n0;
  out.enable_pkarr = rinfo.is_official_n0 && (pk_val == 1);
  out.token_hex = std::move(*norm_tok);
  return out;
}

std::optional<std::string> EncodeMatchTicket(const MatchInviteTicket& spec,
                                             std::string& err_out) {
  auto shape = LookupKnownGameShape(spec.game_id);
  if (!shape.has_value()) {
    err_out = "Unknown gameId in ticket: " + spec.game_id;
    return std::nullopt;
  }
  const std::string id_lower = AsciiToLower(spec.endpoint_id_hex);
  if (id_lower.size() != 64 || !IsValidLowerHex(id_lower) ||
      iroh::base::EndpointId::from_str(id_lower).is_err()) {
    err_out = "Ticket EndpointId must be 64 valid hex chars";
    return std::nullopt;
  }
  ValidatedRelayInfo rinfo;
  if (!ValidateRelayUrl(spec.relay_url, rinfo, err_out)) {
    return std::nullopt;
  }
  if (!ValidateClockConfig(spec.clock_cfg, err_out)) {
    return std::nullopt;
  }
  auto go_rules_opt =
      ValidateAndNormalizeGoRules(spec.go_rules, shape->game_id, err_out);
  if (!go_rules_opt.has_value()) {
    return std::nullopt;
  }

  const std::string pol = (spec.policy == "open") ? "open" : "fair";
  nlohmann::ordered_json payload;
  payload["v"] = 1;
  payload["g"] = std::string(shape->game_id);
  payload["id"] = id_lower;
  payload["r"] = rinfo.canonical_https_url;
  if (rinfo.is_official_n0 && spec.enable_pkarr) {
    payload["pk"] = 1;
  }
  if (!spec.host_name.empty()) {
    payload["host"] = SanitizeDisplayName(spec.host_name, "Host");
  }
  const int max_spec = spec.allow_spectators
                           ? std::clamp(spec.max_spectators, 1,
                                        kMaxSpectatorsLimit)
                           : 0;
  payload["pol"] = pol;
  payload["spec"] = spec.allow_spectators ? 1 : 0;
  if (spec.allow_spectators && max_spec != kDefaultMaxSpectators) {
    payload["sc"] = max_spec;
  }
  if (!spec.allow_ai_seats) {
    payload["ai"] = 0;
  }
  if (spec.clock_cfg.base_ms > 0) {
    nlohmann::ordered_json clk;
    clk["baseMs"] = spec.clock_cfg.base_ms;
    clk["incMs"] = spec.clock_cfg.inc_ms;
    payload["clk"] = std::move(clk);
  }
  if (*go_rules_opt == "japanese") {
    payload["gr"] = "jp";
  }

  std::string token = "bp1_" + EncodeJsonBase64Url(payload);
  if (token.size() > kMaxTicketChars) {
    err_out = "Encoded ticket exceeds MAX_TICKET_CHARS";
    return std::nullopt;
  }
  return token;
}

std::optional<MatchInviteTicket> DecodeMatchTicket(std::string_view raw,
                                                   std::string& err_out) {
  std::string_view s = TrimAsciiWhitespace(raw);
  if (s.empty()) {
    err_out = "Empty invite ticket";
    return std::nullopt;
  }
  if (ContainsQueryTicketParam(s) &&
      s.find("#join=") == std::string_view::npos) {
    err_out =
        "Query-string invite links are rejected for privacy; use #join= "
        "fragments";
    return std::nullopt;
  }
  std::string_view candidate = s;
  const size_t hash_idx = s.find("#join=");
  if (hash_idx != std::string_view::npos) {
    candidate = s.substr(hash_idx + 6);
    const size_t amp_idx = candidate.find('&');
    if (amp_idx != std::string_view::npos) {
      candidate = candidate.substr(0, amp_idx);
    }
  } else if (s.front() == '#') {
    err_out = "Unrecognized URL fragment (expected #join=bp1_...)";
    return std::nullopt;
  }

  auto j_opt = DecodePrefixedJsonToken(candidate, "bp1_", err_out);
  if (!j_opt.has_value()) return std::nullopt;
  const auto& j = *j_opt;

  const std::string g = AsciiToLower(JsonGetString(j, "g", ""));
  auto shape = LookupKnownGameShape(g);
  if (!shape.has_value()) {
    err_out = "Unknown game identifier in ticket";
    return std::nullopt;
  }
  const std::string id = AsciiToLower(JsonGetString(j, "id", ""));
  if (id.size() != 64 || !IsValidLowerHex(id) ||
      iroh::base::EndpointId::from_str(id).is_err()) {
    err_out = "Invalid 64-char hex EndpointId in ticket";
    return std::nullopt;
  }
  ValidatedRelayInfo rinfo;
  if (!ValidateRelayUrl(JsonGetString(j, "r", ""), rinfo, err_out)) {
    err_out = "Invalid relay URL in ticket: " + err_out;
    return std::nullopt;
  }
  if (j.contains("pol")) {
    const std::string pol_val = JsonGetString(j, "pol", "");
    if (pol_val != "fair" && pol_val != "open") {
      err_out = "Invalid Fair Play policy in ticket";
      return std::nullopt;
    }
  }

  ClockConfig clk_cfg{0, 0};
  if (j.contains("clk") && !j["clk"].is_null()) {
    if (!j["clk"].is_object()) {
      err_out = "Invalid clock configuration object in ticket";
      return std::nullopt;
    }
    const auto& cj = j["clk"];
    if (cj.contains("baseMs") && !JsonExtractInt64(cj["baseMs"], clk_cfg.base_ms)) {
      err_out = "Clock values must be integers";
      return std::nullopt;
    }
    if (cj.contains("incMs") && !JsonExtractInt64(cj["incMs"], clk_cfg.inc_ms)) {
      err_out = "Clock values must be integers";
      return std::nullopt;
    }
    if (!ValidateClockConfig(clk_cfg, err_out)) {
      return std::nullopt;
    }
  }

  std::string raw_gr;
  bool has_gr = false;
  if (j.contains("gr") && !j["gr"].is_null()) {
    has_gr = true;
    if (j["gr"].is_string()) {
      raw_gr = j["gr"].get<std::string>();
    } else if (j["gr"].is_number_integer()) {
      raw_gr = std::to_string(j["gr"].get<int>());
    } else {
      err_out = "Invalid Go scoring rules in ticket";
      return std::nullopt;
    }
  }
  if (!shape->is_go && has_gr) {
    err_out = "Go scoring rules are only valid for Go games";
    return std::nullopt;
  }
  auto go_rules_opt =
      ValidateAndNormalizeGoRules(raw_gr, shape->game_id, err_out);
  if (!go_rules_opt.has_value()) {
    return std::nullopt;
  }

  const bool allow_spec = !(j.contains("spec") && JsonGetInt(j, "spec", 1) == 0);
  int max_spec = allow_spec ? kDefaultMaxSpectators : 0;
  if (j.contains("sc") && !j["sc"].is_null()) {
    int sc_val = -1;
    if (!JsonExtractInt32(j["sc"], sc_val)) {
      err_out = "Invalid spectator cap in ticket";
      return std::nullopt;
    }
    if (!allow_spec) {
      if (sc_val != 0) {
        err_out = "Spectator cap cannot be set when spectators are disabled";
        return std::nullopt;
      }
      max_spec = 0;
    } else {
      if (sc_val < 1 || sc_val > kMaxSpectatorsLimit) {
        err_out = "Invalid spectator cap in ticket (expected 1..100)";
        return std::nullopt;
      }
      max_spec = sc_val;
    }
  }

  MatchInviteTicket out;
  out.token = std::string(candidate);
  out.game_id = std::string(shape->game_id);
  out.rows = shape->rows;
  out.cols = shape->cols;
  out.endpoint_id_hex = id;
  out.relay_url = rinfo.canonical_https_url;
  out.is_official_n0 = rinfo.is_official_n0;
  out.is_staging_n0 = rinfo.is_staging_n0;
  out.enable_pkarr = rinfo.is_official_n0 && (JsonGetInt(j, "pk", 0) == 1);
  out.host_name = SanitizeDisplayName(JsonGetString(j, "host", ""), "Host");
  out.policy = (JsonGetString(j, "pol", "fair") == "open") ? "open" : "fair";
  out.allow_spectators = allow_spec;
  out.max_spectators = max_spec;
  out.allow_ai_seats = !(j.contains("ai") && JsonGetInt(j, "ai", 1) == 0);
  out.clock_cfg = clk_cfg;
  out.go_rules = std::move(*go_rules_opt);
  return out;
}

}  // namespace bp::bridge
