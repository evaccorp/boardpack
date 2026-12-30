#include "iroh/io/codec.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <limits>

namespace iroh::io {

namespace {

constexpr std::string_view kWsMagicGuid =
    "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

char AsciiLower(char c) {
  if (c >= 'A' && c <= 'Z') return static_cast<char>(c - 'A' + 'a');
  return c;
}

std::string_view TrimOws(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
    sv.remove_suffix(1);
  }
  return sv;
}

uint32_t RotL32(uint32_t x, unsigned n) {
  return (x << n) | (x >> (32U - n));
}

bool IsAsciiHexDigit(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
         (c >= 'A' && c <= 'F');
}

uint8_t HexValue(char c) {
  if (c >= '0' && c <= '9') return static_cast<uint8_t>(c - '0');
  if (c >= 'a' && c <= 'f') return static_cast<uint8_t>(c - 'a' + 10);
  return static_cast<uint8_t>(c - 'A' + 10);
}

bool ParseIpv4DottedQuadBytes(std::string_view s,
                             std::array<uint8_t, 4>* out) {
  if (s.empty() || s.size() > 15) return false;
  std::array<uint8_t, 4> bytes{};
  int parts = 0;
  size_t start = 0;
  while (start <= s.size()) {
    if (parts >= 4) return false;
    const size_t dot = s.find('.', start);
    const std::string_view seg =
        (dot == std::string_view::npos) ? s.substr(start)
                                        : s.substr(start, dot - start);
    if (seg.empty() || seg.size() > 3) return false;
    if (seg.size() > 1 && seg.front() == '0') return false;
    uint32_t val = 0;
    for (char c : seg) {
      if (c < '0' || c > '9') return false;
      val = val * 10U + static_cast<uint32_t>(c - '0');
    }
    if (val > 255U) return false;
    bytes[static_cast<size_t>(parts)] = static_cast<uint8_t>(val);
    ++parts;
    if (dot == std::string_view::npos) break;
    start = dot + 1;
  }
  if (parts != 4) return false;
  if (out) *out = bytes;
  return true;
}

bool IsValidIpv4DottedQuad(std::string_view s) {
  return ParseIpv4DottedQuadBytes(s, nullptr);
}

// Strict RFC 4291 / RFC 3986 IPv6 address literal parser producing 16
// network-order bytes (rejects zone IDs, hostnames, and standalone IPv4
// addresses inside brackets).
bool ParseIpv6LiteralBytes(std::string_view s, std::array<uint8_t, 16>* out) {
  if (s.size() < 2 || s.size() > 45) return false;

  const size_t dbl = s.find("::");
  const bool has_dbl = (dbl != std::string_view::npos);
  if (has_dbl && s.find("::", dbl + 1) != std::string_view::npos) {
    return false;
  }

  const std::string_view left = has_dbl ? s.substr(0, dbl) : s;
  const std::string_view right =
      has_dbl ? s.substr(dbl + 2) : std::string_view{};

  std::array<uint16_t, 8> left_groups{};
  std::array<uint16_t, 8> right_groups{};
  size_t left_count = 0;
  size_t right_count = 0;

  auto parse_side = [&](std::string_view part, bool allow_ipv4_last,
                        std::array<uint16_t, 8>* dest,
                        size_t* count_out) -> bool {
    if (part.empty()) return true;
    size_t pos = 0;
    while (pos <= part.size()) {
      const size_t colon = part.find(':', pos);
      const bool is_last = (colon == std::string_view::npos);
      const std::string_view seg =
          is_last ? part.substr(pos) : part.substr(pos, colon - pos);
      if (seg.empty()) return false;

      if (seg.find('.') != std::string_view::npos) {
        std::array<uint8_t, 4> v4{};
        if (!allow_ipv4_last || !is_last ||
            !ParseIpv4DottedQuadBytes(seg, &v4) || *count_out + 2 > 8) {
          return false;
        }
        (*dest)[(*count_out)++] =
            static_cast<uint16_t>((static_cast<uint16_t>(v4[0]) << 8) | v4[1]);
        (*dest)[(*count_out)++] =
            static_cast<uint16_t>((static_cast<uint16_t>(v4[2]) << 8) | v4[3]);
      } else {
        if (seg.size() > 4 || *count_out + 1 > 8) return false;
        uint16_t val = 0;
        for (char c : seg) {
          if (!IsAsciiHexDigit(c)) return false;
          val = static_cast<uint16_t>((val << 4) | HexValue(c));
        }
        (*dest)[(*count_out)++] = val;
      }

      if (is_last) break;
      pos = colon + 1;
    }
    return true;
  };

  if (!parse_side(left, /*allow_ipv4_last=*/!has_dbl, &left_groups,
                  &left_count)) {
    return false;
  }
  if (!parse_side(right, /*allow_ipv4_last=*/true, &right_groups,
                  &right_count)) {
    return false;
  }

  const size_t total = left_count + right_count;
  if (has_dbl ? (total > 7) : (total != 8)) return false;

  if (out) {
    std::array<uint16_t, 8> words{};
    for (size_t i = 0; i < left_count; ++i) {
      words[i] = left_groups[i];
    }
    const size_t right_start = 8 - right_count;
    for (size_t i = 0; i < right_count; ++i) {
      words[right_start + i] = right_groups[i];
    }
    for (size_t i = 0; i < 8; ++i) {
      (*out)[i * 2] = static_cast<uint8_t>((words[i] >> 8) & 0xFFU);
      (*out)[i * 2 + 1] = static_cast<uint8_t>(words[i] & 0xFFU);
    }
  }
  return true;
}

bool IsValidIpv6Literal(std::string_view s) {
  return ParseIpv6LiteralBytes(s, nullptr);
}

bool IsRfc3986PcharNoPct(unsigned char c) {
  if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
      (c >= '0' && c <= '9')) {
    return true;
  }
  switch (c) {
    case '-':
    case '.':
    case '_':
    case '~':
    case '!':
    case '$':
    case '&':
    case '\'':
    case '(':
    case ')':
    case '*':
    case '+':
    case ',':
    case ';':
    case '=':
    case ':':
    case '@':
      return true;
    default:
      return false;
  }
}

bool IsValidTargetPart(std::string_view part, bool allow_question_mark) {
  for (size_t i = 0; i < part.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(part[i]);
    if (c == '%') {
      if (i + 2 >= part.size() || !IsAsciiHexDigit(part[i + 1]) ||
          !IsAsciiHexDigit(part[i + 2])) {
        return false;
      }
      i += 2;
      continue;
    }
    if (c == '/' || (allow_question_mark && c == '?') ||
        IsRfc3986PcharNoPct(c)) {
      continue;
    }
    return false;
  }
  return true;
}

bool IsDotSegment(std::string_view seg) {
  return seg == "." || AsciiEqualsIgnoreCase(seg, "%2e");
}

bool IsDotDotSegment(std::string_view seg) {
  if (seg.size() == 2) return seg == "..";
  if (seg.size() == 4) {
    return (seg[0] == '.' && AsciiEqualsIgnoreCase(seg.substr(1), "%2e")) ||
           (AsciiEqualsIgnoreCase(seg.substr(0, 3), "%2e") && seg[3] == '.');
  }
  if (seg.size() == 6) {
    return AsciiEqualsIgnoreCase(seg.substr(0, 3), "%2e") &&
           AsciiEqualsIgnoreCase(seg.substr(3, 3), "%2e");
  }
  return false;
}

// RFC 3986 §5.2.4 dot-segment removal on an absolute path (must start with '/').
std::string NormalizeAbsPath(std::string_view path) {
  std::vector<std::string_view> stack;
  bool trailing_slash = false;
  size_t pos = 1;
  while (pos <= path.size()) {
    const size_t slash = path.find('/', pos);
    const bool is_last = (slash == std::string_view::npos);
    const std::string_view seg =
        is_last ? path.substr(pos) : path.substr(pos, slash - pos);
    if (IsDotSegment(seg)) {
      trailing_slash = true;
    } else if (IsDotDotSegment(seg)) {
      if (!stack.empty()) {
        stack.pop_back();
      }
      trailing_slash = true;
    } else if (is_last && seg.empty()) {
      trailing_slash = true;
    } else {
      stack.push_back(seg);
      trailing_slash = false;
    }
    if (is_last) break;
    pos = slash + 1;
  }
  std::string out;
  out.reserve(path.size());
  for (const auto& s : stack) {
    out.push_back('/');
    out.append(s);
  }
  if (out.empty()) {
    return "/";
  }
  if (trailing_slash) {
    out.push_back('/');
  }
  return out;
}

bool IsAllAsciiDigits(std::string_view s) {
  if (s.empty()) return false;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
  }
  return true;
}

bool IsNumericHostLabel(std::string_view label) {
  if (label.empty()) return false;
  if (IsAllAsciiDigits(label)) return true;
  if (label.size() >= 2 && label[0] == '0' &&
      (label[1] == 'x' || label[1] == 'X')) {
    for (size_t i = 2; i < label.size(); ++i) {
      if (!IsAsciiHexDigit(label[i])) return false;
    }
    return true;
  }
  return false;
}

bool AllZero(const std::array<uint8_t, 16>& ip, size_t start, size_t end) {
  for (size_t i = start; i < end; ++i) {
    if (ip[i] != 0) return false;
  }
  return true;
}

std::array<uint8_t, 4> EmbeddedV4(const std::array<uint8_t, 16>& ip,
                                  size_t offset) {
  return {ip[offset], ip[offset + 1], ip[offset + 2], ip[offset + 3]};
}

}  // namespace

std::optional<std::string> HttpResponse::header(std::string_view name) const {
  for (const auto& h : headers) {
    if (AsciiEqualsIgnoreCase(h.name, name)) {
      return h.value;
    }
  }
  return std::nullopt;
}

bool AsciiEqualsIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (AsciiLower(a[i]) != AsciiLower(b[i])) return false;
  }
  return true;
}

bool AsciiContainsTokenIgnoreCase(std::string_view header_value,
                                  std::string_view token) {
  size_t start = 0;
  while (start <= header_value.size()) {
    size_t comma = header_value.find(',', start);
    std::string_view part =
        (comma == std::string_view::npos)
            ? header_value.substr(start)
            : header_value.substr(start, comma - start);
    if (AsciiEqualsIgnoreCase(TrimOws(part), token)) {
      return true;
    }
    if (comma == std::string_view::npos) break;
    start = comma + 1;
  }
  return false;
}

std::string PercentEncodeQueryValue(std::string_view value) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(value.size());
  for (unsigned char c : value) {
    const bool unreserved =
        (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
    if (unreserved) {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4) & 0x0F]);
      out.push_back(kHex[c & 0x0F]);
    }
  }
  return out;
}

std::string AppendQueryParam(std::string_view url, std::string_view key,
                             std::string_view value) {
  std::string_view base = url;
  std::string_view fragment;
  const size_t hash = url.find('#');
  if (hash != std::string_view::npos) {
    base = url.substr(0, hash);
    fragment = url.substr(hash);
  }
  std::string out(base);
  out.push_back(base.find('?') == std::string_view::npos ? '?' : '&');
  out.append(PercentEncodeQueryValue(key));
  out.push_back('=');
  out.append(PercentEncodeQueryValue(value));
  out.append(fragment);
  return out;
}

bool IsValidHttpToken(std::string_view token) {
  if (token.empty()) return false;
  for (unsigned char c : token) {
    const bool alpha_num =
        (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
        (c >= 'a' && c <= 'z');
    if (alpha_num) continue;
    switch (c) {
      case '!':
      case '#':
      case '$':
      case '%':
      case '&':
      case '\'':
      case '*':
      case '+':
      case '-':
      case '.':
      case '^':
      case '_':
      case '`':
      case '|':
      case '~':
        continue;
      default:
        return false;
    }
  }
  return true;
}

bool IsValidHttpHeaderValue(std::string_view value) {
  for (unsigned char c : value) {
    if (c == '\t') continue;
    if (c < 0x20 || c == 0x7F) return false;
  }
  return true;
}

bool ValidateHttpHeaders(std::span<const HttpHeader> headers,
                         std::string* err) {
  for (const auto& h : headers) {
    if (!IsValidHttpToken(h.name)) {
      if (err) *err = "Invalid HTTP header name";
      return false;
    }
    if (!IsValidHttpHeaderValue(h.value)) {
      if (err) *err = "Invalid characters in HTTP header value";
      return false;
    }
  }
  return true;
}

bool ValidateHttpRequestHeaders(HttpMethod method,
                                std::span<const HttpHeader> headers,
                                size_t body_size,
                                std::string* err) {
  auto fail = [&](const char* msg) {
    if (err) *err = msg;
    return false;
  };
  if (!ValidateHttpHeaders(headers, err)) {
    return false;
  }
  if ((method == HttpMethod::kGet || method == HttpMethod::kHead) &&
      body_size > 0) {
    return fail("GET/HEAD requests must not include a body");
  }

  bool saw_host = false;
  bool saw_cl = false;
  bool saw_auth = false;
  bool saw_ua = false;
  bool saw_conn = false;

  for (const auto& h : headers) {
    if (AsciiEqualsIgnoreCase(h.name, "Transfer-Encoding")) {
      return fail("Transfer-Encoding request header is not allowed");
    }
    if (AsciiEqualsIgnoreCase(h.name, "Host")) {
      if (saw_host) return fail("Duplicate Host header");
      saw_host = true;
    } else if (AsciiEqualsIgnoreCase(h.name, "Authorization")) {
      if (saw_auth) return fail("Duplicate Authorization header");
      saw_auth = true;
    } else if (AsciiEqualsIgnoreCase(h.name, "User-Agent")) {
      if (saw_ua) return fail("Duplicate User-Agent header");
      saw_ua = true;
    } else if (AsciiEqualsIgnoreCase(h.name, "Connection")) {
      if (saw_conn) return fail("Duplicate Connection header");
      saw_conn = true;
      if (!AsciiEqualsIgnoreCase(TrimOws(h.value), "close")) {
        return fail("Only Connection: close is allowed");
      }
    } else if (AsciiEqualsIgnoreCase(h.name, "Content-Length")) {
      if (saw_cl) return fail("Duplicate Content-Length header");
      saw_cl = true;
      if (!IsAllAsciiDigits(h.value)) {
        return fail("Invalid Content-Length header");
      }
      size_t explicit_len = 0;
      auto [ptr, ec] = std::from_chars(
          h.value.data(), h.value.data() + h.value.size(), explicit_len);
      if (ec != std::errc{} || ptr != h.value.data() + h.value.size()) {
        return fail("Invalid Content-Length header");
      }
      if (explicit_len != body_size) {
        return fail("Content-Length does not match request body size");
      }
    }
  }
  return true;
}

bool IsDisallowedPeerIpv4(std::array<uint8_t, 4> ip) {
  const uint8_t a = ip[0];
  const uint8_t b = ip[1];
  const uint8_t c = ip[2];
  if (a == 0) return true;                             // 0.0.0.0/8
  if (a == 10) return true;                            // 10.0.0.0/8
  if (a == 100 && (b & 0xC0U) == 64U) return true;     // 100.64.0.0/10
  if (a == 127) return true;                           // 127.0.0.0/8
  if (a == 169 && b == 254) return true;               // 169.254.0.0/16
  if (a == 172 && (b & 0xF0U) == 16U) return true;     // 172.16.0.0/12
  if (a == 192 && b == 0 && c == 0) return true;       // 192.0.0.0/24
  if (a == 192 && b == 0 && c == 2) return true;       // 192.0.2.0/24
  if (a == 192 && b == 168) return true;               // 192.168.0.0/16
  if (a == 198 && (b & 0xFEU) == 18U) return true;     // 198.18.0.0/15
  if (a == 198 && b == 51 && c == 100) return true;    // 198.51.100.0/24
  if (a == 203 && b == 0 && c == 113) return true;     // 203.0.113.0/24
  if (a >= 224) return true;                           // 224.0.0.0/4 + 240.0.0.0/4
  return false;
}

bool IsDisallowedPeerIpv6(std::array<uint8_t, 16> ip) {
  // ::/96 (unspecified, loopback, IPv4-compatible)
  if (AllZero(ip, 0, 12)) return true;
  // ::ffff:0:0/96 (IPv4-mapped)
  if (AllZero(ip, 0, 10) && ip[10] == 0xFF && ip[11] == 0xFF) {
    return IsDisallowedPeerIpv4(EmbeddedV4(ip, 12));
  }
  // ::ffff:0:0:0/96 (IPv4-translated)
  if (AllZero(ip, 0, 8) && ip[8] == 0xFF && ip[9] == 0xFF && ip[10] == 0x00 &&
      ip[11] == 0x00) {
    return IsDisallowedPeerIpv4(EmbeddedV4(ip, 12));
  }
  // 64:ff9b::/96 (NAT64 well-known prefix)
  if (ip[0] == 0x00 && ip[1] == 0x64 && ip[2] == 0xFF && ip[3] == 0x9B &&
      AllZero(ip, 4, 12)) {
    return IsDisallowedPeerIpv4(EmbeddedV4(ip, 12));
  }
  // 64:ff9b:1::/48 (NAT64 local-use)
  if (ip[0] == 0x00 && ip[1] == 0x64 && ip[2] == 0xFF && ip[3] == 0x9B &&
      ip[4] == 0x00 && ip[5] == 0x01) {
    return true;
  }
  // 100::/64 (discard-only)
  if (ip[0] == 0x01 && ip[1] == 0x00 && AllZero(ip, 2, 8)) {
    return true;
  }
  // 2001::/32 (Teredo)
  if (ip[0] == 0x20 && ip[1] == 0x01 && ip[2] == 0x00 && ip[3] == 0x00) {
    return true;
  }
  // 2001:db8::/32 (documentation)
  if (ip[0] == 0x20 && ip[1] == 0x01 && ip[2] == 0x0D && ip[3] == 0xB8) {
    return true;
  }
  // 2002::/16 (6to4)
  if (ip[0] == 0x20 && ip[1] == 0x02) {
    return IsDisallowedPeerIpv4(EmbeddedV4(ip, 2));
  }
  // fc00::/7 (unique local)
  if ((ip[0] & 0xFEU) == 0xFCU) return true;
  // fe80::/10 (link-local)
  if (ip[0] == 0xFE && (ip[1] & 0xC0U) == 0x80U) return true;
  // fec0::/10 (deprecated site-local)
  if (ip[0] == 0xFE && (ip[1] & 0xC0U) == 0xC0U) return true;
  // ff00::/8 (multicast)
  if (ip[0] == 0xFF) return true;
  return false;
}

bool IsDisallowedPeerHost(std::string_view host, bool is_ipv6) {
  if (!is_ipv6 && !host.empty() && host.back() == '.') {
    host.remove_suffix(1);
  }
  if (host.empty()) return true;
  if (is_ipv6) {
    std::array<uint8_t, 16> bytes{};
    if (!ParseIpv6LiteralBytes(host, &bytes)) return true;
    return IsDisallowedPeerIpv6(bytes);
  }
  constexpr std::string_view kDotLocalhost = ".localhost";
  if (AsciiEqualsIgnoreCase(host, "localhost") ||
      (host.size() > kDotLocalhost.size() &&
       AsciiEqualsIgnoreCase(host.substr(host.size() - kDotLocalhost.size()),
                             kDotLocalhost))) {
    return true;
  }
  std::array<uint8_t, 4> v4{};
  if (ParseIpv4DottedQuadBytes(host, &v4)) {
    return IsDisallowedPeerIpv4(v4);
  }
  return false;
}

bool IsValidUtf8(std::string_view s) {
  size_t i = 0;
  const size_t n = s.size();
  while (i < n) {
    const unsigned char b0 = static_cast<unsigned char>(s[i]);
    if (b0 <= 0x7F) {
      ++i;
      continue;
    }
    if (b0 >= 0xC2 && b0 <= 0xDF) {
      if (i + 1 >= n) return false;
      const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
      if ((b1 & 0xC0U) != 0x80U) return false;
      i += 2;
      continue;
    }
    if (b0 >= 0xE0 && b0 <= 0xEF) {
      if (i + 2 >= n) return false;
      const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
      const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
      if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U) return false;
      if (b0 == 0xE0 && b1 < 0xA0) return false;
      if (b0 == 0xED && b1 > 0x9F) return false;
      i += 3;
      continue;
    }
    if (b0 >= 0xF0 && b0 <= 0xF4) {
      if (i + 3 >= n) return false;
      const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
      const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
      const unsigned char b3 = static_cast<unsigned char>(s[i + 3]);
      if ((b1 & 0xC0U) != 0x80U || (b2 & 0xC0U) != 0x80U ||
          (b3 & 0xC0U) != 0x80U) {
        return false;
      }
      if (b0 == 0xF0 && b1 < 0x90) return false;
      if (b0 == 0xF4 && b1 > 0x8F) return false;
      i += 4;
      continue;
    }
    return false;
  }
  return true;
}

std::string TruncateUtf8Bytes(std::string_view s, size_t max_bytes) {
  std::string out;
  out.reserve(std::min(s.size(), max_bytes));
  size_t i = 0;
  const size_t n = s.size();
  while (i < n) {
    const unsigned char b0 = static_cast<unsigned char>(s[i]);
    size_t seq_len = 0;
    if (b0 <= 0x7F) {
      seq_len = 1;
    } else if (b0 >= 0xC2 && b0 <= 0xDF) {
      seq_len = 2;
    } else if (b0 >= 0xE0 && b0 <= 0xEF) {
      seq_len = 3;
    } else if (b0 >= 0xF0 && b0 <= 0xF4) {
      seq_len = 4;
    } else {
      break;
    }
    if (i + seq_len > n || i + seq_len > max_bytes) break;
    if (!IsValidUtf8(s.substr(i, seq_len))) break;
    out.append(s.data() + i, seq_len);
    i += seq_len;
  }
  return out;
}

bool IsValidWsWireCloseCode(uint16_t code) {
  return (code >= 1000 && code <= 1003) || (code >= 1007 && code <= 1014) ||
         (code >= 3000 && code <= 4999);
}

std::string ParsedUrl::sni_host() const {
  if (!is_ipv6 && !host.empty() && host.back() == '.') {
    return host.substr(0, host.size() - 1);
  }
  return host;
}

std::string ParsedUrl::host_header() const {
  std::string out;
  if (is_ipv6) {
    out.push_back('[');
    out.append(host);
    out.push_back(']');
  } else {
    out = host;
  }
  if (has_explicit_port && port != default_port()) {
    out.push_back(':');
    out.append(std::to_string(port));
  }
  return out;
}

std::string ParsedUrl::canonical_url(bool strip_trailing_dot) const {
  std::string out;
  out.reserve(scheme.size() + host.size() + target.size() + 16);
  out.append(scheme);
  out.append("://");
  if (is_ipv6) {
    out.push_back('[');
    out.append(host);
    out.push_back(']');
  } else if (strip_trailing_dot) {
    out.append(sni_host());
  } else {
    out.append(host);
  }
  if (has_explicit_port && port != default_port()) {
    out.push_back(':');
    out.append(std::to_string(port));
  }
  out.append(target);
  return out;
}

std::optional<ParsedUrl> ParseUrl(std::string_view url, std::string* err) {
  auto fail = [&](std::string msg) -> std::optional<ParsedUrl> {
    if (err) *err = std::move(msg);
    return std::nullopt;
  };

  // Reject control characters, whitespace, embedded NUL, and backslashes across
  // the entire raw input upfront (prevents C-string NUL truncation and WHATWG
  // vs RFC 3986 backslash authority confusion).
  for (unsigned char c : url) {
    if (c <= 0x20 || c >= 0x7F || c == '\\') {
      return fail("Invalid character in URL");
    }
  }

  // Strip fragment.
  const size_t hash = url.find('#');
  if (hash != std::string_view::npos) {
    url = url.substr(0, hash);
  }

  const size_t scheme_sep = url.find("://");
  if (scheme_sep == std::string_view::npos || scheme_sep == 0) {
    return fail("URL missing scheme://");
  }

  ParsedUrl out;
  out.scheme.reserve(scheme_sep);
  for (char c : url.substr(0, scheme_sep)) {
    out.scheme.push_back(AsciiLower(c));
  }
  if (out.scheme != "http" && out.scheme != "https" && out.scheme != "ws" &&
      out.scheme != "wss") {
    return fail("Unsupported URL scheme: " + out.scheme);
  }

  std::string_view rest = url.substr(scheme_sep + 3);
  size_t path_pos = rest.find_first_of("/?");
  std::string_view authority =
      (path_pos == std::string_view::npos) ? rest : rest.substr(0, path_pos);
  std::string_view raw_target =
      (path_pos == std::string_view::npos) ? std::string_view("/")
                                           : rest.substr(path_pos);

  const size_t qmark = raw_target.find('?');
  const bool has_query = (qmark != std::string_view::npos);
  std::string_view raw_path =
      has_query ? raw_target.substr(0, qmark) : raw_target;
  std::string_view query =
      has_query ? raw_target.substr(qmark + 1) : std::string_view{};

  std::string abs_path;
  if (raw_path.empty()) {
    abs_path = "/";
  } else if (raw_path.front() == '/') {
    abs_path.assign(raw_path.data(), raw_path.size());
  } else {
    abs_path.reserve(1 + raw_path.size());
    abs_path.push_back('/');
    abs_path.append(raw_path.data(), raw_path.size());
  }

  if (!IsValidTargetPart(abs_path, /*allow_question_mark=*/false)) {
    return fail("Invalid character or percent-encoding in URL path");
  }
  if (has_query && !IsValidTargetPart(query, /*allow_question_mark=*/true)) {
    return fail("Invalid character or percent-encoding in URL query");
  }

  out.target = NormalizeAbsPath(abs_path);
  if (has_query) {
    out.target.push_back('?');
    out.target.append(query.data(), query.size());
  }

  // Disallow userinfo ('@') in transport URLs to eliminate authority spoofing.
  if (authority.find('@') != std::string_view::npos) {
    return fail("URL userinfo is not allowed");
  }
  if (authority.empty()) {
    return fail("URL missing host");
  }

  std::string_view port_str;
  if (authority.front() == '[') {
    const size_t close_bracket = authority.find(']');
    if (close_bracket == std::string_view::npos || close_bracket == 1) {
      return fail("Invalid IPv6 host literal");
    }
    out.is_ipv6 = true;
    out.host = std::string(authority.substr(1, close_bracket - 1));
    if (!IsValidIpv6Literal(out.host)) {
      return fail("Invalid IPv6 host literal");
    }
    std::string_view after = authority.substr(close_bracket + 1);
    if (!after.empty()) {
      if (after.front() != ':') {
        return fail("Unexpected characters after IPv6 literal");
      }
      port_str = after.substr(1);
    }
  } else {
    const size_t colon = authority.find(':');
    if (colon != std::string_view::npos) {
      if (authority.find(':', colon + 1) != std::string_view::npos) {
        return fail("Unbracketed IPv6 or multiple colons in authority");
      }
      out.host = std::string(authority.substr(0, colon));
      port_str = authority.substr(colon + 1);
    } else {
      out.host = std::string(authority);
    }
  }

  if (out.host.empty()) {
    return fail("URL host is empty");
  }
  if (!out.is_ipv6) {
    const std::string sni = out.sni_host();
    if (sni.empty() || sni.front() == '.' || sni.back() == '.' ||
        sni.find("..") != std::string::npos) {
      return fail("Invalid domain label in URL host");
    }
    for (unsigned char c : sni) {
      const bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                      (c >= '0' && c <= '9') || c == '-' || c == '.' ||
                      c == '_';
      if (!ok) {
        return fail("Invalid character in URL host");
      }
    }
    // WHATWG "ends in a number" check: reject non-canonical numeric hosts
    // (127.1, 0177.0.0.1, 2130706433, 0x7f000001, 127.0.0.1., foo.123, foo.0x1).
    const bool has_trailing_dot = (!out.host.empty() && out.host.back() == '.');
    const size_t last_dot = sni.rfind('.');
    const std::string_view final_label =
        (last_dot == std::string_view::npos)
            ? std::string_view(sni)
            : std::string_view(sni).substr(last_dot + 1);
    if (IsNumericHostLabel(final_label) &&
        (has_trailing_dot || !IsValidIpv4DottedQuad(sni))) {
      return fail("Disallowed numeric URL host");
    }
  }

  if (!port_str.empty()) {
    uint32_t parsed = 0;
    auto [ptr, ec] =
        std::from_chars(port_str.data(), port_str.data() + port_str.size(), parsed);
    if (ec != std::errc{} || ptr != port_str.data() + port_str.size() ||
        parsed == 0 || parsed > 65535) {
      return fail("Invalid URL port");
    }
    out.port = static_cast<uint16_t>(parsed);
    out.has_explicit_port = true;
  } else {
    out.port = out.default_port();
    out.has_explicit_port = false;
  }

  return out;
}

const char* HttpMethodToString(HttpMethod method) {
  switch (method) {
    case HttpMethod::kGet:
      return "GET";
    case HttpMethod::kPut:
      return "PUT";
    case HttpMethod::kPost:
      return "POST";
    case HttpMethod::kHead:
      return "HEAD";
  }
  return "GET";
}

// ============================================================================
// HttpResponseParser
// ============================================================================

HttpResponseParser::HttpResponseParser(bool is_head_request,
                                       size_t max_header_bytes,
                                       size_t max_body_bytes)
    : is_head_request_(is_head_request),
      max_header_bytes_(max_header_bytes),
      max_body_bytes_(max_body_bytes) {}

void HttpResponseParser::set_error(IoErrorCode code, std::string msg) {
  if (error_.ok()) {
    error_ = IoError::Make(code, std::move(msg));
  }
}

std::optional<std::string> HttpResponseParser::header(
    std::string_view name) const {
  for (const auto& h : headers_) {
    if (AsciiEqualsIgnoreCase(h.name, name)) {
      return h.value;
    }
  }
  return std::nullopt;
}

std::span<const uint8_t> HttpResponseParser::leftover() const {
  if (pos_ >= buf_.size()) return {};
  return std::span<const uint8_t>(buf_.data() + pos_, buf_.size() - pos_);
}

bool HttpResponseParser::feed(std::span<const uint8_t> data) {
  if (has_error()) return false;
  if (complete_) return true;

  if (!data.empty()) {
    if (data.size() > std::numeric_limits<size_t>::max() - buf_.size()) {
      set_error(IoErrorCode::kFrameTooLarge, "HTTP response buffer overflow");
      return false;
    }
    buf_.insert(buf_.end(), data.begin(), data.end());
  }

  if (!headers_complete_) {
    if (!parse_headers()) {
      if (has_error()) return false;
      if (pos_ > 0 && (pos_ == buf_.size() || pos_ >= 64 * 1024)) {
        buf_.erase(buf_.begin(),
                   buf_.begin() + static_cast<std::ptrdiff_t>(pos_));
        pos_ = 0;
        header_scan_offset_ = 0;
      }
      return true;
    }
  }

  bool ok = !has_error();
  if (headers_complete_ && !complete_) {
    ok = parse_body();
  }

  if (ok && pos_ > 0 &&
      ((!complete_ && pos_ == buf_.size()) || pos_ >= 64 * 1024)) {
    buf_.erase(buf_.begin(),
               buf_.begin() + static_cast<std::ptrdiff_t>(pos_));
    pos_ = 0;
    header_scan_offset_ = 0;
  }
  return ok;
}

bool HttpResponseParser::parse_headers() {
  static constexpr char kHeaderEnd[] = "\r\n\r\n";

  for (;;) {
    const char* begin = reinterpret_cast<const char*>(buf_.data() + pos_);
    const size_t avail = buf_.size() - pos_;
    std::string_view view(begin, avail);

    const size_t scan_start =
        header_scan_offset_ > 3 ? header_scan_offset_ - 3 : 0;
    const size_t end_pos =
        (scan_start < avail) ? view.find(kHeaderEnd, scan_start)
                             : std::string_view::npos;
    if (end_pos == std::string_view::npos) {
      if (avail > max_header_bytes_ ||
          total_header_bytes_ > max_header_bytes_ - avail) {
        set_error(IoErrorCode::kProtocolError,
                  "HTTP response headers too large");
      } else {
        header_scan_offset_ = avail;
      }
      return false;
    }
    if (end_pos > max_header_bytes_ || max_header_bytes_ - end_pos < 4 ||
        total_header_bytes_ > max_header_bytes_ - (end_pos + 4)) {
      set_error(IoErrorCode::kProtocolError, "HTTP response headers too large");
      return false;
    }

    total_header_bytes_ += end_pos + 4;
    std::string_view header_block = view.substr(0, end_pos);
    pos_ += end_pos + 4;
    header_scan_offset_ = 0;

    // Status line: HTTP/1.[01] NNN[ reason-phrase]
    const size_t first_crlf = header_block.find("\r\n");
    std::string_view status_line =
        (first_crlf == std::string_view::npos)
            ? header_block
            : header_block.substr(0, first_crlf);

    if (status_line.size() < 12 || status_line.substr(0, 7) != "HTTP/1." ||
        (status_line[7] != '0' && status_line[7] != '1') ||
        status_line[8] != ' ' ||
        (status_line.size() > 12 && status_line[12] != ' ')) {
      set_error(IoErrorCode::kProtocolError, "Malformed HTTP status line");
      return false;
    }
    std::string_view code_sv = status_line.substr(9, 3);
    if (code_sv[0] < '0' || code_sv[0] > '9' || code_sv[1] < '0' ||
        code_sv[1] > '9' || code_sv[2] < '0' || code_sv[2] > '9') {
      set_error(IoErrorCode::kProtocolError, "Invalid HTTP status code");
      return false;
    }
    const int code = (code_sv[0] - '0') * 100 + (code_sv[1] - '0') * 10 +
                     (code_sv[2] - '0');
    if (code < 100 || code > 599) {
      set_error(IoErrorCode::kProtocolError, "Invalid HTTP status code");
      return false;
    }
    if (status_line.size() > 13 &&
        !IsValidHttpHeaderValue(status_line.substr(13))) {
      set_error(IoErrorCode::kProtocolError,
                "Invalid HTTP status reason phrase");
      return false;
    }

    // Header lines: raw name must be a valid HTTP token (no trimming); value
    // trims only OWS (' ' / '\t') and must pass IsValidHttpHeaderValue.
    std::vector<HttpHeader> block_headers;
    if (first_crlf != std::string_view::npos) {
      size_t cursor = first_crlf + 2;
      while (cursor < header_block.size()) {
        size_t line_end = header_block.find("\r\n", cursor);
        std::string_view line =
            (line_end == std::string_view::npos)
                ? header_block.substr(cursor)
                : header_block.substr(cursor, line_end - cursor);
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0) {
          set_error(IoErrorCode::kProtocolError, "Malformed HTTP header line");
          return false;
        }
        const std::string_view raw_name = line.substr(0, colon);
        if (!IsValidHttpToken(raw_name)) {
          set_error(IoErrorCode::kProtocolError, "Invalid HTTP header name");
          return false;
        }
        const std::string_view val = TrimOws(line.substr(colon + 1));
        if (!IsValidHttpHeaderValue(val)) {
          set_error(IoErrorCode::kProtocolError, "Invalid HTTP header value");
          return false;
        }
        block_headers.push_back(
            HttpHeader{std::string(raw_name), std::string(val)});
        if (line_end == std::string_view::npos) break;
        cursor = line_end + 2;
      }
    }

    // Consume non-101 1xx interim responses (max 8 blocks).
    if (code >= 100 && code < 200 && code != 101) {
      if (interim_responses_ >= 8) {
        set_error(IoErrorCode::kProtocolError,
                  "Too many 1xx interim HTTP responses");
        return false;
      }
      ++interim_responses_;
      continue;
    }

    status_code_ = code;
    headers_ = std::move(block_headers);
    headers_complete_ = true;

    // Determine body framing per RFC 9112 §6.3.
    bool has_te = false;
    size_t te_token_count = 0;
    std::string single_te_token;
    bool has_cl = false;
    size_t parsed_cl = 0;

    for (const auto& h : headers_) {
      if (AsciiEqualsIgnoreCase(h.name, "Transfer-Encoding")) {
        has_te = true;
        size_t start = 0;
        bool saw_token_in_header = false;
        while (start <= h.value.size()) {
          const size_t comma = h.value.find(',', start);
          const std::string_view part =
              TrimOws((comma == std::string::npos)
                          ? std::string_view(h.value).substr(start)
                          : std::string_view(h.value).substr(start,
                                                             comma - start));
          if (part.empty()) {
            set_error(IoErrorCode::kProtocolError,
                      "Malformed Transfer-Encoding header");
            return false;
          }
          saw_token_in_header = true;
          ++te_token_count;
          if (te_token_count == 1) {
            single_te_token.assign(part.data(), part.size());
          } else {
            set_error(IoErrorCode::kProtocolError,
                      "Multiple Transfer-Encoding tokens are not supported");
            return false;
          }
          if (comma == std::string::npos) break;
          start = comma + 1;
        }
        if (!saw_token_in_header) {
          set_error(IoErrorCode::kProtocolError,
                    "Empty Transfer-Encoding header");
          return false;
        }
      } else if (AsciiEqualsIgnoreCase(h.name, "Content-Length")) {
        if (!IsAllAsciiDigits(h.value)) {
          set_error(IoErrorCode::kProtocolError,
                    "Invalid Content-Length header");
          return false;
        }
        size_t len = 0;
        auto [cptr, cec] =
            std::from_chars(h.value.data(), h.value.data() + h.value.size(), len);
        if (cec != std::errc{} || cptr != h.value.data() + h.value.size()) {
          set_error(IoErrorCode::kProtocolError,
                    "Invalid Content-Length header");
          return false;
        }
        if (has_cl && len != parsed_cl) {
          set_error(IoErrorCode::kProtocolError,
                    "Conflicting duplicate Content-Length headers");
          return false;
        }
        has_cl = true;
        parsed_cl = len;
      }
    }

    if (has_te && has_cl) {
      set_error(IoErrorCode::kProtocolError,
                "Ambiguous Transfer-Encoding and Content-Length headers");
      return false;
    }

    if (is_head_request_ || status_code_ == 101 || status_code_ == 204 ||
        status_code_ == 304) {
      body_mode_ = BodyMode::kNone;
      complete_ = true;
      return true;
    }

    if (has_te) {
      if (te_token_count != 1 ||
          !AsciiEqualsIgnoreCase(single_te_token, "chunked")) {
        set_error(IoErrorCode::kProtocolError,
                  "Unsupported Transfer-Encoding (expected single chunked)");
        return false;
      }
      body_mode_ = BodyMode::kChunked;
      chunk_state_ = ChunkState::kSizeLine;
      return true;
    }

    if (has_cl) {
      if (parsed_cl > max_body_bytes_) {
        set_error(IoErrorCode::kFrameTooLarge, "HTTP body exceeds max size");
        return false;
      }
      expected_content_length_ = parsed_cl;
      body_mode_ = BodyMode::kContentLength;
      body_.reserve(std::min<size_t>(parsed_cl, 64 * 1024));
      if (parsed_cl == 0) {
        complete_ = true;
      }
      return true;
    }

    body_mode_ = BodyMode::kUntilEof;
    return true;
  }
}

bool HttpResponseParser::parse_body() {
  if (body_mode_ == BodyMode::kNone) {
    complete_ = true;
    return true;
  }
  if (body_mode_ == BodyMode::kContentLength) {
    const size_t avail = buf_.size() - pos_;
    const size_t need = expected_content_length_ - body_.size();
    const size_t take = std::min(avail, need);
    if (take > 0) {
      body_.insert(body_.end(), buf_.begin() + pos_,
                   buf_.begin() + pos_ + take);
      pos_ += take;
    }
    if (body_.size() == expected_content_length_) {
      complete_ = true;
    }
    return true;
  }
  if (body_mode_ == BodyMode::kUntilEof) {
    const size_t avail = buf_.size() - pos_;
    if (avail > max_body_bytes_ || body_.size() > max_body_bytes_ - avail) {
      set_error(IoErrorCode::kFrameTooLarge, "HTTP body exceeds max size");
      return false;
    }
    if (avail > 0) {
      body_.insert(body_.end(), buf_.begin() + pos_, buf_.end());
      pos_ = buf_.size();
    }
    return true;
  }
  return parse_chunked();
}

bool HttpResponseParser::parse_chunked() {
  const size_t base_overhead = std::max<size_t>(max_header_bytes_, 64 * 1024);
  const size_t max_framing_overhead =
      (base_overhead > std::numeric_limits<size_t>::max() / 4)
          ? std::numeric_limits<size_t>::max()
          : base_overhead * 4;
  auto add_framing_bytes = [&](size_t n) -> bool {
    if (n > max_framing_overhead ||
        chunk_framing_bytes_ > max_framing_overhead - n) {
      set_error(IoErrorCode::kFrameTooLarge,
                "Chunked HTTP framing overhead exceeds limit");
      return false;
    }
    chunk_framing_bytes_ += n;
    return true;
  };

  for (;;) {
    const size_t avail = buf_.size() - pos_;
    if (chunk_state_ == ChunkState::kSizeLine) {
      std::string_view view(reinterpret_cast<const char*>(buf_.data() + pos_),
                            avail);
      const size_t crlf = view.find("\r\n");
      if (crlf == std::string_view::npos) {
        if (avail > 4096) {
          set_error(IoErrorCode::kProtocolError, "Chunk size line too long");
          return false;
        }
        return true;
      }
      if (crlf > 4096) {
        set_error(IoErrorCode::kProtocolError, "Chunk size line too long");
        return false;
      }
      std::string_view line = view.substr(0, crlf);
      const size_t semi = line.find(';');
      std::string_view size_sv =
          (semi == std::string_view::npos) ? line : line.substr(0, semi);
      if (semi != std::string_view::npos) {
        std::string_view ext = line.substr(semi + 1);
        if (!IsValidHttpHeaderValue(ext)) {
          set_error(IoErrorCode::kProtocolError, "Invalid chunk extension");
          return false;
        }
      }
      // Reject leading whitespace/bare CR; allow only trailing BWS (' '/'\\t')
      // before ';' or CRLF.
      while (!size_sv.empty() &&
             (size_sv.back() == ' ' || size_sv.back() == '\t')) {
        size_sv.remove_suffix(1);
      }
      if (size_sv.empty()) {
        set_error(IoErrorCode::kProtocolError, "Empty chunk size");
        return false;
      }
      for (char c : size_sv) {
        if (!IsAsciiHexDigit(c)) {
          set_error(IoErrorCode::kProtocolError, "Invalid hex chunk size");
          return false;
        }
      }
      size_t chunk_len = 0;
      auto [ptr, ec] = std::from_chars(size_sv.data(),
                                       size_sv.data() + size_sv.size(),
                                       chunk_len, 16);
      if (ec != std::errc{} || ptr != size_sv.data() + size_sv.size()) {
        set_error(IoErrorCode::kProtocolError, "Invalid hex chunk size");
        return false;
      }
      if (!add_framing_bytes(crlf + 2)) return false;
      pos_ += crlf + 2;
      if (chunk_len == 0) {
        chunk_state_ = ChunkState::kTrailers;
      } else {
        if (chunk_len > max_body_bytes_ ||
            body_.size() > max_body_bytes_ - chunk_len) {
          set_error(IoErrorCode::kFrameTooLarge,
                    "Chunked HTTP body exceeds max size");
          return false;
        }
        current_chunk_remaining_ = chunk_len;
        chunk_state_ = ChunkState::kData;
      }
    } else if (chunk_state_ == ChunkState::kData) {
      if (avail == 0) return true;
      const size_t take = std::min(avail, current_chunk_remaining_);
      body_.insert(body_.end(), buf_.begin() + pos_,
                   buf_.begin() + pos_ + take);
      pos_ += take;
      current_chunk_remaining_ -= take;
      if (current_chunk_remaining_ == 0) {
        chunk_state_ = ChunkState::kDataCrlf;
      }
    } else if (chunk_state_ == ChunkState::kDataCrlf) {
      if (avail < 2) return true;
      if (buf_[pos_] != '\r' || buf_[pos_ + 1] != '\n') {
        set_error(IoErrorCode::kProtocolError, "Missing CRLF after chunk data");
        return false;
      }
      if (!add_framing_bytes(2)) return false;
      pos_ += 2;
      chunk_state_ = ChunkState::kSizeLine;
    } else if (chunk_state_ == ChunkState::kTrailers) {
      std::string_view view(reinterpret_cast<const char*>(buf_.data() + pos_),
                            avail);
      if (avail >= 2 && view.substr(0, 2) == "\r\n") {
        if (!add_framing_bytes(2)) return false;
        pos_ += 2;
        complete_ = true;
        return true;
      }
      const size_t end_trailers = view.find("\r\n\r\n");
      if (end_trailers == std::string_view::npos) {
        if (avail > max_header_bytes_) {
          set_error(IoErrorCode::kProtocolError, "Chunked trailers too large");
          return false;
        }
        return true;
      }
      if (end_trailers > max_header_bytes_ ||
          max_header_bytes_ - end_trailers < 4) {
        set_error(IoErrorCode::kProtocolError, "Chunked trailers too large");
        return false;
      }
      // Validate every trailer line.
      std::string_view trailer_block = view.substr(0, end_trailers);
      size_t cursor = 0;
      while (cursor <= trailer_block.size()) {
        const size_t line_end = trailer_block.find("\r\n", cursor);
        const std::string_view line =
            (line_end == std::string_view::npos)
                ? trailer_block.substr(cursor)
                : trailer_block.substr(cursor, line_end - cursor);
        const size_t colon = line.find(':');
        if (colon == std::string_view::npos || colon == 0) {
          set_error(IoErrorCode::kProtocolError, "Malformed HTTP trailer line");
          return false;
        }
        const std::string_view raw_name = line.substr(0, colon);
        if (!IsValidHttpToken(raw_name)) {
          set_error(IoErrorCode::kProtocolError, "Invalid HTTP trailer name");
          return false;
        }
        const std::string_view val = TrimOws(line.substr(colon + 1));
        if (!IsValidHttpHeaderValue(val)) {
          set_error(IoErrorCode::kProtocolError, "Invalid HTTP trailer value");
          return false;
        }
        if (line_end == std::string_view::npos) break;
        cursor = line_end + 2;
      }
      if (!add_framing_bytes(end_trailers + 4)) return false;
      pos_ += end_trailers + 4;
      complete_ = true;
      return true;
    }
  }
}

bool HttpResponseParser::on_eof() {
  if (has_error()) return false;
  if (complete_) return true;
  if (!headers_complete_) {
    set_error(IoErrorCode::kClosed, "EOF before HTTP response headers complete");
    return false;
  }
  if (body_mode_ == BodyMode::kUntilEof) {
    complete_ = true;
    return true;
  }
  set_error(IoErrorCode::kClosed, "Unexpected EOF before HTTP body complete");
  return false;
}

// ============================================================================
// RFC 6455 Base64 + SHA-1 + Framing
// ============================================================================

std::string Base64Encode(std::span<const uint8_t> data) {
  static constexpr char kTable[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((data.size() + 2) / 3) * 4);
  size_t i = 0;
  while (i + 3 <= data.size()) {
    uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                 (static_cast<uint32_t>(data[i + 1]) << 8) |
                 static_cast<uint32_t>(data[i + 2]);
    out.push_back(kTable[(v >> 18) & 0x3F]);
    out.push_back(kTable[(v >> 12) & 0x3F]);
    out.push_back(kTable[(v >> 6) & 0x3F]);
    out.push_back(kTable[v & 0x3F]);
    i += 3;
  }
  const size_t rem = data.size() - i;
  if (rem == 1) {
    uint32_t v = static_cast<uint32_t>(data[i]) << 16;
    out.push_back(kTable[(v >> 18) & 0x3F]);
    out.push_back(kTable[(v >> 12) & 0x3F]);
    out.push_back('=');
    out.push_back('=');
  } else if (rem == 2) {
    uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                 (static_cast<uint32_t>(data[i + 1]) << 8);
    out.push_back(kTable[(v >> 18) & 0x3F]);
    out.push_back(kTable[(v >> 12) & 0x3F]);
    out.push_back(kTable[(v >> 6) & 0x3F]);
    out.push_back('=');
  }
  return out;
}

std::array<uint8_t, 20> Sha1Digest(std::span<const uint8_t> data) {
  uint32_t h0 = 0x67452301U;
  uint32_t h1 = 0xEFCDAB89U;
  uint32_t h2 = 0x98BADCFEU;
  uint32_t h3 = 0x10325476U;
  uint32_t h4 = 0xC3D2E1F0U;

  const uint64_t bit_len = static_cast<uint64_t>(data.size()) * 8ULL;
  std::vector<uint8_t> msg(data.begin(), data.end());
  msg.push_back(0x80);
  while ((msg.size() % 64) != 56) {
    msg.push_back(0x00);
  }
  for (int shift = 56; shift >= 0; shift -= 8) {
    msg.push_back(static_cast<uint8_t>((bit_len >> shift) & 0xFFU));
  }

  for (size_t offset = 0; offset < msg.size(); offset += 64) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
      w[i] = (static_cast<uint32_t>(msg[offset + i * 4]) << 24) |
             (static_cast<uint32_t>(msg[offset + i * 4 + 1]) << 16) |
             (static_cast<uint32_t>(msg[offset + i * 4 + 2]) << 8) |
             static_cast<uint32_t>(msg[offset + i * 4 + 3]);
    }
    for (int i = 16; i < 80; ++i) {
      w[i] = RotL32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }

    uint32_t a = h0;
    uint32_t b = h1;
    uint32_t c = h2;
    uint32_t d = h3;
    uint32_t e = h4;

    for (int i = 0; i < 80; ++i) {
      uint32_t f = 0;
      uint32_t k = 0;
      if (i < 20) {
        f = (b & c) | ((~b) & d);
        k = 0x5A827999U;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1U;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDCU;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6U;
      }
      uint32_t temp = RotL32(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = RotL32(b, 30);
      b = a;
      a = temp;
    }

    h0 += a;
    h1 += b;
    h2 += c;
    h3 += d;
    h4 += e;
  }

  std::array<uint8_t, 20> out{};
  const uint32_t hs[5] = {h0, h1, h2, h3, h4};
  for (int i = 0; i < 5; ++i) {
    out[i * 4 + 0] = static_cast<uint8_t>((hs[i] >> 24) & 0xFFU);
    out[i * 4 + 1] = static_cast<uint8_t>((hs[i] >> 16) & 0xFFU);
    out[i * 4 + 2] = static_cast<uint8_t>((hs[i] >> 8) & 0xFFU);
    out[i * 4 + 3] = static_cast<uint8_t>(hs[i] & 0xFFU);
  }
  return out;
}

std::string ComputeWebSocketAccept(std::string_view client_key) {
  std::string combined;
  combined.reserve(client_key.size() + kWsMagicGuid.size());
  combined.append(client_key);
  combined.append(kWsMagicGuid);
  auto digest = Sha1Digest(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(combined.data()), combined.size()));
  return Base64Encode(digest);
}

std::vector<uint8_t> EncodeWsClientFrame(WsOpcode opcode,
                                         std::span<const uint8_t> payload,
                                         std::array<uint8_t, 4> mask_key,
                                         bool fin) {
  std::vector<uint8_t> out;
  out.reserve(14 + payload.size());
  const uint8_t b0 =
      static_cast<uint8_t>((fin ? 0x80U : 0x00U) |
                           (static_cast<uint8_t>(opcode) & 0x0FU));
  out.push_back(b0);

  if (payload.size() < 126) {
    out.push_back(static_cast<uint8_t>(0x80U | payload.size()));
  } else if (payload.size() <= 0xFFFFU) {
    out.push_back(static_cast<uint8_t>(0x80U | 126U));
    out.push_back(static_cast<uint8_t>((payload.size() >> 8) & 0xFFU));
    out.push_back(static_cast<uint8_t>(payload.size() & 0xFFU));
  } else {
    out.push_back(static_cast<uint8_t>(0x80U | 127U));
    const uint64_t len64 = static_cast<uint64_t>(payload.size());
    for (int shift = 56; shift >= 0; shift -= 8) {
      out.push_back(static_cast<uint8_t>((len64 >> shift) & 0xFFU));
    }
  }

  out.insert(out.end(), mask_key.begin(), mask_key.end());
  const size_t base = out.size();
  out.resize(base + payload.size());
  for (size_t i = 0; i < payload.size(); ++i) {
    out[base + i] = payload[i] ^ mask_key[i & 3U];
  }
  return out;
}

std::vector<uint8_t> EncodeWsClosePayload(uint16_t code,
                                          std::string_view reason) {
  if (!IsValidWsWireCloseCode(code)) {
    code = 1000;
  }
  const std::string truncated = TruncateUtf8Bytes(reason, 123);
  std::vector<uint8_t> out;
  out.reserve(2 + truncated.size());
  out.push_back(static_cast<uint8_t>((code >> 8) & 0xFFU));
  out.push_back(static_cast<uint8_t>(code & 0xFFU));
  out.insert(out.end(), truncated.begin(), truncated.end());
  return out;
}

// ============================================================================
// WsFrameDecoder
// ============================================================================

WsFrameDecoder::WsFrameDecoder(size_t max_message_size, bool allow_masked)
    : max_message_size_(max_message_size), allow_masked_(allow_masked) {}

void WsFrameDecoder::set_error(IoErrorCode code, std::string msg) {
  if (error_.ok()) {
    error_ = IoError::Make(code, std::move(msg));
  }
}

bool WsFrameDecoder::feed(std::span<const uint8_t> data,
                          std::vector<WsDecodedMessage>* out_messages) {
  if (has_error()) return false;
  if (!data.empty()) {
    buf_.insert(buf_.end(), data.begin(), data.end());
  }

  for (;;) {
    const size_t avail = buf_.size() - pos_;
    if (avail < 2) break;

    const uint8_t b0 = buf_[pos_];
    const uint8_t b1 = buf_[pos_ + 1];
    const bool fin = (b0 & 0x80U) != 0;
    const uint8_t rsv = (b0 & 0x70U);
    const uint8_t op_raw = (b0 & 0x0FU);
    const bool masked = (b1 & 0x80U) != 0;
    uint64_t payload_len = (b1 & 0x7FU);

    if (rsv != 0) {
      set_error(IoErrorCode::kProtocolError, "Non-zero WebSocket RSV bits");
      return false;
    }
    if (masked && !allow_masked_) {
      set_error(IoErrorCode::kProtocolError,
                "Unexpected masked WebSocket frame");
      return false;
    }

    size_t header_len = 2;
    if (payload_len == 126) {
      if (avail < 4) break;
      payload_len = (static_cast<uint64_t>(buf_[pos_ + 2]) << 8) |
                    static_cast<uint64_t>(buf_[pos_ + 3]);
      if (payload_len < 126) {
        set_error(IoErrorCode::kProtocolError,
                  "Non-minimal 16-bit WebSocket payload length");
        return false;
      }
      header_len = 4;
    } else if (payload_len == 127) {
      if (avail < 10) break;
      payload_len = 0;
      for (int i = 0; i < 8; ++i) {
        payload_len = (payload_len << 8) | buf_[pos_ + 2 + i];
      }
      if ((payload_len & (1ULL << 63)) != 0) {
        set_error(IoErrorCode::kProtocolError,
                  "WebSocket 64-bit length MSB must be 0");
        return false;
      }
      if (payload_len <= 0xFFFFULL) {
        set_error(IoErrorCode::kProtocolError,
                  "Non-minimal 64-bit WebSocket payload length");
        return false;
      }
      header_len = 10;
    }

    const bool is_control = (op_raw & 0x08U) != 0;
    if (is_control) {
      if (!fin) {
        set_error(IoErrorCode::kProtocolError,
                  "Fragmented WebSocket control frame");
        return false;
      }
      if (payload_len > 125) {
        set_error(IoErrorCode::kProtocolError,
                  "WebSocket control frame payload > 125 bytes");
        return false;
      }
    } else if (payload_len > max_message_size_) {
      set_error(IoErrorCode::kFrameTooLarge,
                "WebSocket frame exceeds max_message_size");
      return false;
    }

    const size_t mask_len = masked ? 4 : 0;
    if (avail < header_len + mask_len) break;
    if (avail - header_len - mask_len < payload_len) break;

    std::array<uint8_t, 4> mask_key{};
    if (masked) {
      std::memcpy(mask_key.data(), buf_.data() + pos_ + header_len, 4);
    }

    const uint8_t* payload_ptr = buf_.data() + pos_ + header_len + mask_len;
    const size_t plen = static_cast<size_t>(payload_len);
    std::vector<uint8_t> payload(plen);
    if (masked) {
      for (size_t i = 0; i < plen; ++i) {
        payload[i] = payload_ptr[i] ^ mask_key[i & 3U];
      }
    } else if (plen > 0) {
      std::memcpy(payload.data(), payload_ptr, plen);
    }

    pos_ += header_len + mask_len + plen;

    switch (op_raw) {
      case static_cast<uint8_t>(WsOpcode::kPing):
      case static_cast<uint8_t>(WsOpcode::kPong): {
        WsDecodedMessage msg;
        msg.opcode = static_cast<WsOpcode>(op_raw);
        msg.payload = std::move(payload);
        out_messages->push_back(std::move(msg));
        break;
      }
      case static_cast<uint8_t>(WsOpcode::kClose): {
        if (payload.size() == 1) {
          set_error(IoErrorCode::kProtocolError,
                    "WebSocket close payload length 1 is invalid");
          return false;
        }
        WsDecodedMessage msg;
        msg.opcode = WsOpcode::kClose;
        if (payload.size() >= 2) {
          msg.close_code =
              static_cast<uint16_t>((payload[0] << 8) | payload[1]);
          if (!IsValidWsWireCloseCode(msg.close_code)) {
            set_error(IoErrorCode::kProtocolError,
                      "Invalid WebSocket close code");
            return false;
          }
          msg.close_reason.assign(
              reinterpret_cast<const char*>(payload.data() + 2),
              payload.size() - 2);
          if (!IsValidUtf8(msg.close_reason)) {
            set_error(IoErrorCode::kProtocolError,
                      "Invalid UTF-8 in WebSocket close reason");
            return false;
          }
        } else {
          msg.close_code = 1005;
        }
        msg.payload = std::move(payload);
        out_messages->push_back(std::move(msg));
        break;
      }
      case static_cast<uint8_t>(WsOpcode::kText):
      case static_cast<uint8_t>(WsOpcode::kBinary): {
        if (in_fragment_) {
          set_error(IoErrorCode::kProtocolError,
                    "New WebSocket data frame received before FIN");
          return false;
        }
        if (fin) {
          if (op_raw == static_cast<uint8_t>(WsOpcode::kText) &&
              !IsValidUtf8(std::string_view(
                  reinterpret_cast<const char*>(payload.data()),
                  payload.size()))) {
            set_error(IoErrorCode::kProtocolError,
                      "Invalid UTF-8 in WebSocket text frame");
            return false;
          }
          WsDecodedMessage msg;
          msg.opcode = static_cast<WsOpcode>(op_raw);
          msg.payload = std::move(payload);
          out_messages->push_back(std::move(msg));
        } else {
          in_fragment_ = true;
          fragment_opcode_ = static_cast<WsOpcode>(op_raw);
          fragment_buf_ = std::move(payload);
        }
        break;
      }
      case static_cast<uint8_t>(WsOpcode::kContinuation): {
        if (!in_fragment_) {
          set_error(IoErrorCode::kProtocolError,
                    "Unexpected WebSocket continuation frame");
          return false;
        }
        if (payload.size() > max_message_size_ ||
            fragment_buf_.size() > max_message_size_ - payload.size()) {
          set_error(IoErrorCode::kFrameTooLarge,
                    "Reassembled WebSocket message exceeds max_message_size");
          return false;
        }
        fragment_buf_.insert(fragment_buf_.end(), payload.begin(),
                             payload.end());
        if (fin) {
          if (fragment_opcode_ == WsOpcode::kText &&
              !IsValidUtf8(std::string_view(
                  reinterpret_cast<const char*>(fragment_buf_.data()),
                  fragment_buf_.size()))) {
            set_error(IoErrorCode::kProtocolError,
                      "Invalid UTF-8 in fragmented WebSocket text message");
            return false;
          }
          WsDecodedMessage msg;
          msg.opcode = fragment_opcode_;
          msg.payload = std::move(fragment_buf_);
          fragment_buf_.clear();
          in_fragment_ = false;
          out_messages->push_back(std::move(msg));
        }
        break;
      }
      default:
        set_error(IoErrorCode::kProtocolError, "Unknown WebSocket opcode");
        return false;
    }
  }

  // Compact consumed prefix periodically.
  if (pos_ > 0 && (pos_ == buf_.size() || pos_ >= 64 * 1024)) {
    buf_.erase(buf_.begin(), buf_.begin() + pos_);
    pos_ = 0;
  }
  return true;
}

}  // namespace iroh::io
