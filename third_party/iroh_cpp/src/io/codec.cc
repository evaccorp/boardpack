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

std::string_view TrimAscii(std::string_view sv) {
  while (!sv.empty() &&
         (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() &&
         (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r')) {
    sv.remove_suffix(1);
  }
  return sv;
}

uint32_t RotL32(uint32_t x, unsigned n) {
  return (x << n) | (x >> (32U - n));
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
    if (AsciiEqualsIgnoreCase(TrimAscii(part), token)) {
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
  out.append(key);
  out.push_back('=');
  out.append(PercentEncodeQueryValue(value));
  out.append(fragment);
  return out;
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

std::optional<ParsedUrl> ParseUrl(std::string_view url, std::string* err) {
  auto fail = [&](std::string msg) -> std::optional<ParsedUrl> {
    if (err) *err = std::move(msg);
    return std::nullopt;
  };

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
  std::string_view target =
      (path_pos == std::string_view::npos) ? std::string_view("/")
                                           : rest.substr(path_pos);

  if (target.empty() || target.front() == '?') {
    out.target = "/" + std::string(target);
  } else {
    out.target = std::string(target);
  }

  // Strip optional userinfo.
  const size_t at_pos = authority.rfind('@');
  if (at_pos != std::string_view::npos) {
    authority = authority.substr(at_pos + 1);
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
    std::string_view after = authority.substr(close_bracket + 1);
    if (!after.empty()) {
      if (after.front() != ':') {
        return fail("Unexpected characters after IPv6 literal");
      }
      port_str = after.substr(1);
    }
  } else {
    const size_t colon = authority.rfind(':');
    if (colon != std::string_view::npos) {
      out.host = std::string(authority.substr(0, colon));
      port_str = authority.substr(colon + 1);
    } else {
      out.host = std::string(authority);
    }
  }

  if (out.host.empty()) {
    return fail("URL host is empty");
  }
  // Reject control characters/whitespace in host or target.
  for (unsigned char c : out.host) {
    if (c <= 0x20 || c >= 0x7F) {
      return fail("Invalid character in URL host");
    }
  }
  for (unsigned char c : out.target) {
    if (c <= 0x20 || c >= 0x7F) {
      return fail("Invalid character in URL target");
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
    buf_.insert(buf_.end(), data.begin(), data.end());
  }

  if (!headers_complete_) {
    if (!parse_headers()) {
      return !has_error();
    }
  }

  if (headers_complete_ && !complete_) {
    return parse_body();
  }
  return !has_error();
}

bool HttpResponseParser::parse_headers() {
  static constexpr char kHeaderEnd[] = "\r\n\r\n";
  const char* begin = reinterpret_cast<const char*>(buf_.data() + pos_);
  const size_t avail = buf_.size() - pos_;
  std::string_view view(begin, avail);

  const size_t end_pos = view.find(kHeaderEnd);
  if (end_pos == std::string_view::npos) {
    if (avail > max_header_bytes_) {
      set_error(IoErrorCode::kProtocolError, "HTTP response headers too large");
    }
    return false;
  }
  if (end_pos > max_header_bytes_) {
    set_error(IoErrorCode::kProtocolError, "HTTP response headers too large");
    return false;
  }

  std::string_view header_block = view.substr(0, end_pos);
  pos_ += end_pos + 4;

  // Status line: HTTP/1.x NNN Reason
  const size_t first_crlf = header_block.find("\r\n");
  std::string_view status_line =
      (first_crlf == std::string_view::npos)
          ? header_block
          : header_block.substr(0, first_crlf);

  if (status_line.size() < 12 || status_line.substr(0, 7) != "HTTP/1.") {
    set_error(IoErrorCode::kProtocolError, "Malformed HTTP status line");
    return false;
  }
  const size_t sp1 = status_line.find(' ');
  if (sp1 == std::string_view::npos || sp1 + 4 > status_line.size()) {
    set_error(IoErrorCode::kProtocolError, "Malformed HTTP status code");
    return false;
  }
  std::string_view code_sv = status_line.substr(sp1 + 1, 3);
  int code = 0;
  auto [ptr, ec] =
      std::from_chars(code_sv.data(), code_sv.data() + code_sv.size(), code);
  if (ec != std::errc{} || ptr != code_sv.data() + 3 || code < 100 ||
      code > 599) {
    set_error(IoErrorCode::kProtocolError, "Invalid HTTP status code");
    return false;
  }
  status_code_ = code;

  // Header lines.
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
      headers_.push_back(HttpHeader{
          std::string(TrimAscii(line.substr(0, colon))),
          std::string(TrimAscii(line.substr(colon + 1))),
      });
      if (line_end == std::string_view::npos) break;
      cursor = line_end + 2;
    }
  }

  headers_complete_ = true;

  // Determine body framing per RFC 9112 §6.3.
  if (is_head_request_ || (status_code_ >= 100 && status_code_ < 200) ||
      status_code_ == 204 || status_code_ == 304) {
    body_mode_ = BodyMode::kNone;
    complete_ = true;
    return true;
  }

  if (auto te = header("Transfer-Encoding");
      te.has_value() && AsciiContainsTokenIgnoreCase(*te, "chunked")) {
    body_mode_ = BodyMode::kChunked;
    chunk_state_ = ChunkState::kSizeLine;
    return true;
  }

  if (auto cl = header("Content-Length"); cl.has_value()) {
    size_t len = 0;
    auto [cptr, cec] =
        std::from_chars(cl->data(), cl->data() + cl->size(), len);
    if (cec != std::errc{} || cptr != cl->data() + cl->size()) {
      set_error(IoErrorCode::kProtocolError, "Invalid Content-Length header");
      return false;
    }
    if (len > max_body_bytes_) {
      set_error(IoErrorCode::kFrameTooLarge, "HTTP body exceeds max size");
      return false;
    }
    expected_content_length_ = len;
    body_mode_ = BodyMode::kContentLength;
    body_.reserve(len);
    if (len == 0) {
      complete_ = true;
    }
    return true;
  }

  body_mode_ = BodyMode::kUntilEof;
  return true;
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
    if (body_.size() + avail > max_body_bytes_) {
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
      std::string_view size_sv = view.substr(0, crlf);
      const size_t semi = size_sv.find(';');
      if (semi != std::string_view::npos) {
        size_sv = size_sv.substr(0, semi);
      }
      size_sv = TrimAscii(size_sv);
      if (size_sv.empty()) {
        set_error(IoErrorCode::kProtocolError, "Empty chunk size");
        return false;
      }
      size_t chunk_len = 0;
      auto [ptr, ec] = std::from_chars(size_sv.data(),
                                       size_sv.data() + size_sv.size(),
                                       chunk_len, 16);
      if (ec != std::errc{} || ptr != size_sv.data() + size_sv.size()) {
        set_error(IoErrorCode::kProtocolError, "Invalid hex chunk size");
        return false;
      }
      pos_ += crlf + 2;
      if (chunk_len == 0) {
        chunk_state_ = ChunkState::kTrailers;
      } else {
        if (body_.size() + chunk_len > max_body_bytes_) {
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
      pos_ += 2;
      chunk_state_ = ChunkState::kSizeLine;
    } else if (chunk_state_ == ChunkState::kTrailers) {
      std::string_view view(reinterpret_cast<const char*>(buf_.data() + pos_),
                            avail);
      if (avail >= 2 && view.substr(0, 2) == "\r\n") {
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
  const size_t max_reason = 123;
  const size_t rlen = std::min(reason.size(), max_reason);
  std::vector<uint8_t> out;
  out.reserve(2 + rlen);
  out.push_back(static_cast<uint8_t>((code >> 8) & 0xFFU));
  out.push_back(static_cast<uint8_t>(code & 0xFFU));
  out.insert(out.end(), reason.begin(), reason.begin() + rlen);
  return out;
}

// ============================================================================
// WsFrameDecoder
// ============================================================================

WsFrameDecoder::WsFrameDecoder(size_t max_message_size)
    : max_message_size_(max_message_size) {}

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

    size_t header_len = 2;
    if (payload_len == 126) {
      if (avail < 4) break;
      payload_len = (static_cast<uint64_t>(buf_[pos_ + 2]) << 8) |
                    static_cast<uint64_t>(buf_[pos_ + 3]);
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
          msg.close_reason.assign(
              reinterpret_cast<const char*>(payload.data() + 2),
              payload.size() - 2);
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
        if (fragment_buf_.size() + payload.size() > max_message_size_) {
          set_error(IoErrorCode::kFrameTooLarge,
                    "Reassembled WebSocket message exceeds max_message_size");
          return false;
        }
        fragment_buf_.insert(fragment_buf_.end(), payload.begin(),
                             payload.end());
        if (fin) {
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
