#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "iroh/base/encoding.hpp"
#include "iroh/base/key.hpp"

namespace bp::bridge {

inline constexpr std::string_view kMatchAlpn = "/boardpack/match/1";
inline constexpr uint32_t kMinQuicFrameBytes = 2;
inline constexpr uint32_t kMaxQuicFrameBytes = 65536;
inline constexpr size_t kSafeQuicFrameBudget = kMaxQuicFrameBytes - 512;

// Application QUIC close codes matching boardpack_online.js ERR_CODES.
namespace err_codes {
inline constexpr uint64_t kFrameSize = 4001;
inline constexpr uint64_t kHelloTimeout = 4002;
inline constexpr uint64_t kDuplicateHello = 4003;
inline constexpr uint64_t kSchemaInvalid = 4004;
inline constexpr uint64_t kSessionSuperseded = 4005;
inline constexpr uint64_t kRateLimit = 4006;
inline constexpr uint64_t kSlowSpectator = 4007;
inline constexpr uint64_t kRoomClosed = 4008;
}  // namespace err_codes

// Strict non-throwing JSON field accessors (never call nlohmann::json::value()
// on untrusted network frames or tickets).
inline std::string JsonGetString(const nlohmann::json& obj, const char* key,
                                 std::string fallback = {}) {
  if (!obj.is_object()) return fallback;
  const auto it = obj.find(key);
  if (it != obj.end() && it->is_string()) {
    return it->get<std::string>();
  }
  return fallback;
}

inline bool JsonGetBool(const nlohmann::json& obj, const char* key,
                        bool fallback) {
  if (!obj.is_object()) return fallback;
  const auto it = obj.find(key);
  if (it != obj.end() && it->is_boolean()) {
    return it->get<bool>();
  }
  return fallback;
}

inline bool JsonExtractInt64(const nlohmann::json& val, int64_t& out) {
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

inline bool JsonExtractInt32(const nlohmann::json& val, int32_t& out) {
  int64_t tmp = 0;
  if (!JsonExtractInt64(val, tmp) ||
      tmp < std::numeric_limits<int32_t>::min() ||
      tmp > std::numeric_limits<int32_t>::max()) {
    return false;
  }
  out = static_cast<int32_t>(tmp);
  return true;
}

inline int JsonGetInt(const nlohmann::json& obj, const char* key,
                      int fallback) {
  if (!obj.is_object()) return fallback;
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

inline int64_t JsonGetInt64(const nlohmann::json& obj, const char* key,
                            int64_t fallback) {
  if (!obj.is_object()) return fallback;
  const auto it = obj.find(key);
  if (it == obj.end()) return fallback;
  int64_t tmp = 0;
  if (!JsonExtractInt64(*it, tmp)) return fallback;
  return tmp;
}

inline bool JsonHasInt64(const nlohmann::json& obj, const char* key,
                         int64_t& out) {
  if (!obj.is_object()) return false;
  const auto it = obj.find(key);
  if (it == obj.end()) return false;
  return JsonExtractInt64(*it, out);
}

inline bool JsonHasUint64(const nlohmann::json& obj, const char* key,
                          uint64_t& out) {
  if (!obj.is_object()) return false;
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

inline uint64_t JsonGetUint64(const nlohmann::json& obj, const char* key,
                              uint64_t fallback) {
  uint64_t out = fallback;
  if (JsonHasUint64(obj, key, out)) return out;
  return fallback;
}

// Constant-time string comparison (never exits early on content mismatch).
inline bool ConstantTimeEquals(std::string_view a,
                               std::string_view b) noexcept {
  if (a.empty() || a.size() != b.size()) return false;
  volatile unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    diff = static_cast<unsigned char>(
        diff | (static_cast<unsigned char>(a[i]) ^
                static_cast<unsigned char>(b[i])));
  }
  return diff == 0;
}

// Cryptographically secure lowercase hex generator backed by OpenSSL RAND_bytes
// via iroh::base::SecretKey::generate().
inline std::string GenerateRandomHex(size_t num_bytes = 16) {
  std::vector<uint8_t> buf;
  buf.reserve(num_bytes);
  while (buf.size() < num_bytes) {
    const auto sk = iroh::base::SecretKey::generate();
    const auto& raw = sk.to_bytes();
    const size_t take = std::min<size_t>(raw.size(), num_bytes - buf.size());
    buf.insert(buf.end(), raw.begin(), raw.begin() + take);
  }
  return iroh::base::hex_encode_lower(buf);
}

inline std::string AsciiToLower(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char ch : s) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c >= 'A' && c <= 'Z') {
      out.push_back(static_cast<char>(c - 'A' + 'a'));
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

inline std::string_view TrimAsciiWhitespace(std::string_view s) {
  while (!s.empty() &&
         std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() &&
         std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
}

inline bool IsValidLowerHex(std::string_view s) {
  if (s.empty()) return false;
  for (char ch : s) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
  }
  return true;
}

inline bool IsValidStateHashHex(std::string_view s) {
  return s.size() == 16 && IsValidLowerHex(s);
}

inline std::optional<std::string> NormalizeHexToken(std::string_view raw,
                                                    size_t min_chars = 16,
                                                    size_t max_chars = 128,
                                                    bool require_even = true) {
  if (raw.size() < min_chars || raw.size() > max_chars) {
    return std::nullopt;
  }
  if (require_even && (raw.size() % 2) != 0) {
    return std::nullopt;
  }
  std::string lower = AsciiToLower(raw);
  if (!IsValidLowerHex(lower)) return std::nullopt;
  return lower;
}

namespace detail {

inline bool DecodeNextUtf8Codepoint(std::string_view s, size_t& i,
                                    uint32_t& cp_out, size_t& len_out) {
  const size_t n = s.size();
  if (i >= n) return false;
  const unsigned char b0 = static_cast<unsigned char>(s[i]);
  if (b0 <= 0x7F) {
    cp_out = b0;
    len_out = 1;
    i += 1;
    return true;
  }
  if (b0 >= 0xC2 && b0 <= 0xDF) {
    if (i + 1 >= n) {
      ++i;
      return false;
    }
    const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
    if ((b1 & 0xC0U) != 0x80U) {
      ++i;
      return false;
    }
    cp_out = ((static_cast<uint32_t>(b0 & 0x1FU) << 6) |
              static_cast<uint32_t>(b1 & 0x3FU));
    len_out = 2;
    i += 2;
    return true;
  }
  if (b0 >= 0xE0 && b0 <= 0xEF) {
    if (i + 2 >= n) {
      ++i;
      return false;
    }
    const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
    const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
    if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U ||
        (b0 == 0xE0 && b1 < 0xA0) || (b0 == 0xED && b1 > 0x9F)) {
      ++i;
      return false;
    }
    cp_out = ((static_cast<uint32_t>(b0 & 0x0FU) << 12) |
              (static_cast<uint32_t>(b1 & 0x3FU) << 6) |
              static_cast<uint32_t>(b2 & 0x3FU));
    len_out = 3;
    i += 3;
    return true;
  }
  if (b0 >= 0xF0 && b0 <= 0xF4) {
    if (i + 3 >= n) {
      ++i;
      return false;
    }
    const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
    const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
    const unsigned char b3 = static_cast<unsigned char>(s[i + 3]);
    if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U ||
        (b3 & 0xC0U) != 0x80U || (b0 == 0xF0 && b1 < 0x90) ||
        (b0 == 0xF4 && b1 > 0x8F)) {
      ++i;
      return false;
    }
    cp_out = ((static_cast<uint32_t>(b0 & 0x07U) << 18) |
              (static_cast<uint32_t>(b1 & 0x3FU) << 12) |
              (static_cast<uint32_t>(b2 & 0x3FU) << 6) |
              static_cast<uint32_t>(b3 & 0x3FU));
    len_out = 4;
    i += 4;
    return true;
  }
  ++i;
  return false;
}

inline bool IsUnsafeBidiOrCtrl(uint32_t cp) {
  return cp <= 0x1FU || (cp >= 0x7FU && cp <= 0x9FU) || cp == 0x061CU ||
         (cp >= 0x200BU && cp <= 0x200FU) || (cp >= 0x202AU && cp <= 0x202EU) ||
         (cp >= 0x2066U && cp <= 0x2069U) || cp == 0xFEFFU;
}

inline std::string StripUnsafeAndCapCodepoints(std::string_view raw,
                                               bool collapse_spaces,
                                               size_t max_codepoints) {
  struct Span {
    size_t start;
    size_t len;
    bool is_space;
  };
  std::vector<Span> kept;
  size_t i = 0;
  while (i < raw.size()) {
    const size_t start = i;
    uint32_t cp = 0;
    size_t len = 0;
    if (!DecodeNextUtf8Codepoint(raw, i, cp, len)) continue;
    if (IsUnsafeBidiOrCtrl(cp)) continue;
    const bool is_ws =
        (cp == ' ' || cp == 0x00A0U || cp == 0x1680U ||
         (cp >= 0x2000U && cp <= 0x200AU) || cp == 0x2028U ||
         cp == 0x2029U || cp == 0x202FU || cp == 0x205FU || cp == 0x3000U);
    if (collapse_spaces && is_ws) {
      if (!kept.empty() && !kept.back().is_space) {
        kept.push_back(Span{0, 1, true});
      }
    } else {
      kept.push_back(Span{start, len, is_ws});
    }
  }
  while (!kept.empty() && kept.front().is_space) {
    kept.erase(kept.begin());
  }
  while (!kept.empty() && kept.back().is_space) {
    kept.pop_back();
  }
  if (kept.size() > max_codepoints) {
    kept.resize(max_codepoints);
  }
  std::string out;
  for (const auto& sp : kept) {
    if (collapse_spaces && sp.is_space) {
      out.push_back(' ');
    } else {
      out.append(raw.data() + sp.start, sp.len);
    }
  }
  return out;
}

}  // namespace detail

inline std::string SanitizeDisplayName(std::string_view raw,
                                       std::string_view fallback = "Player") {
  std::string cleaned =
      detail::StripUnsafeAndCapCodepoints(raw, /*collapse_spaces=*/true, 24);
  if (cleaned.empty()) return std::string(fallback);
  return cleaned;
}

inline std::string SanitizeChatText(std::string_view raw) {
  return detail::StripUnsafeAndCapCodepoints(raw, /*collapse_spaces=*/false,
                                             280);
}

// Encodes [4-byte uint32be length || UTF-8 JSON] enforcing [2, 65536] bounds.
inline bool EncodeQuicFrame(const nlohmann::json& msg,
                            std::vector<uint8_t>& out_frame,
                            std::string* err = nullptr) {
  if (!msg.is_object() || !msg.contains("type") || !msg["type"].is_string()) {
    if (err) *err = "Frame must be a JSON object with string type";
    return false;
  }
  const std::string body = msg.dump();
  if (body.size() < kMinQuicFrameBytes || body.size() > kMaxQuicFrameBytes) {
    if (err) *err = "Encoded frame size out of bounds [2, 65536]";
    return false;
  }
  const uint32_t len = static_cast<uint32_t>(body.size());
  out_frame.resize(4 + body.size());
  out_frame[0] = static_cast<uint8_t>((len >> 24) & 0xFFU);
  out_frame[1] = static_cast<uint8_t>((len >> 16) & 0xFFU);
  out_frame[2] = static_cast<uint8_t>((len >> 8) & 0xFFU);
  out_frame[3] = static_cast<uint8_t>(len & 0xFFU);
  std::copy(body.begin(), body.end(), out_frame.begin() + 4);
  return true;
}

// Validates 4-byte uint32be frame length BEFORE buffer allocation / read_exact.
inline std::optional<uint32_t> ValidateQuicFrameLength(
    std::span<const uint8_t> hdr) {
  if (hdr.size() != 4) return std::nullopt;
  const uint32_t len = (static_cast<uint32_t>(hdr[0]) << 24) |
                       (static_cast<uint32_t>(hdr[1]) << 16) |
                       (static_cast<uint32_t>(hdr[2]) << 8) |
                       static_cast<uint32_t>(hdr[3]);
  if (len < kMinQuicFrameBytes || len > kMaxQuicFrameBytes) {
    return std::nullopt;
  }
  return len;
}

}  // namespace bp::bridge
