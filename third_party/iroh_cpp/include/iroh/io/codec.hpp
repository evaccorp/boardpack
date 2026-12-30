#ifndef IROH_IO_CODEC_HPP
#define IROH_IO_CODEC_HPP

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/io/error.hpp"
#include "iroh/io/http_client.hpp"

namespace iroh::io {

// Case-insensitive ASCII comparison helpers.
bool AsciiEqualsIgnoreCase(std::string_view a, std::string_view b);
bool AsciiContainsTokenIgnoreCase(std::string_view header_value,
                                  std::string_view token);
std::string PercentEncodeQueryValue(std::string_view value);
std::string AppendQueryParam(std::string_view url, std::string_view key,
                             std::string_view value);

// RFC 9110 / RFC 6455 HTTP field-name token and field-value validation helpers.
bool IsValidHttpToken(std::string_view token);
bool IsValidHttpHeaderValue(std::string_view value);
bool ValidateHttpHeaders(std::span<const HttpHeader> headers,
                         std::string* err = nullptr);
// Validates HTTP request headers and method/body consistency across Native & WASM:
// rejects invalid names/values, Transfer-Encoding, duplicate Host/Content-Length/
// Authorization/User-Agent, conflicting Connection, mismatched Content-Length,
// and non-empty body (or non-zero Content-Length) on GET/HEAD.
bool ValidateHttpRequestHeaders(HttpMethod method,
                                std::span<const HttpHeader> headers,
                                size_t body_size,
                                std::string* err = nullptr);

// Dependency-free RFC 6890 + special-use SSRF IP classification predicates
// (keeps src/io zero-dep on base/).
bool IsDisallowedPeerIpv4(std::array<uint8_t, 4> ip);
bool IsDisallowedPeerIpv6(std::array<uint8_t, 16> ip);
// Returns true if `host` (raw domain or bracketless IPv6) is `localhost`,
// `*.localhost`, or a disallowed IPv4/IPv6 literal.
bool IsDisallowedPeerHost(std::string_view host, bool is_ipv6 = false);

// Strict RFC 3629 UTF-8 validation and code-point-safe byte truncation.
bool IsValidUtf8(std::string_view s);
std::string TruncateUtf8Bytes(std::string_view s, size_t max_bytes);

// Returns true iff `code` is permitted on the wire in a RFC 6455 Close frame.
bool IsValidWsWireCloseCode(uint16_t code);

// Minimal RFC 3986 URL parser for http/https/ws/wss transport URLs.
struct ParsedUrl {
  std::string scheme;         // lowercase: http, https, ws, wss
  std::string host;           // raw host without IPv6 brackets (preserves trailing '.')
  bool is_ipv6 = false;
  uint16_t port = 0;
  bool has_explicit_port = false;
  std::string target;         // path + optional ?query (always starts with '/')

  bool is_tls() const { return scheme == "https" || scheme == "wss"; }
  uint16_t default_port() const { return is_tls() ? 443 : 80; }

  // RFC 6066 SNI / X.509 DNS SAN host: strips single trailing '.' on domain names.
  std::string sni_host() const;

  // HTTP Host header value (brackets for IPv6, omits default port).
  std::string host_header() const;

  // Normalized URL string without userinfo or fragment.
  std::string canonical_url(bool strip_trailing_dot = false) const;
};

std::optional<ParsedUrl> ParseUrl(std::string_view url,
                                  std::string* err = nullptr);

const char* HttpMethodToString(HttpMethod method);

// Streaming HTTP/1.1 response parser supporting Content-Length,
// Transfer-Encoding: chunked, HEAD/1xx/204/304, and EOF-delimited bodies.
class HttpResponseParser {
 public:
  explicit HttpResponseParser(bool is_head_request = false,
                              size_t max_header_bytes = 64 * 1024,
                              size_t max_body_bytes = 16 * 1024 * 1024);

  // Feeds newly received bytes. Returns false on protocol/size error.
  bool feed(std::span<const uint8_t> data);

  // Signals transport EOF (completes EOF-delimited bodies).
  bool on_eof();

  bool headers_complete() const { return headers_complete_; }
  bool complete() const { return complete_; }
  bool has_error() const { return !error_.ok(); }
  const IoError& error() const { return error_; }

  int status_code() const { return status_code_; }
  const std::vector<HttpHeader>& headers() const { return headers_; }
  const std::vector<uint8_t>& body() const { return body_; }
  std::vector<uint8_t> take_body() { return std::move(body_); }

  // Bytes remaining unconsumed after headers (for HTTP 101 WebSocket upgrade)
  // or after a completed body.
  std::span<const uint8_t> leftover() const;

  std::optional<std::string> header(std::string_view name) const;

 private:
  enum class BodyMode {
    kNone,
    kContentLength,
    kChunked,
    kUntilEof,
  };

  bool parse_headers();
  bool parse_body();
  bool parse_chunked();
  void set_error(IoErrorCode code, std::string msg);

  bool is_head_request_ = false;
  size_t max_header_bytes_ = 64 * 1024;
  size_t max_body_bytes_ = 16 * 1024 * 1024;

  std::vector<uint8_t> buf_;
  size_t pos_ = 0;
  size_t header_scan_offset_ = 0;
  size_t interim_responses_ = 0;
  size_t total_header_bytes_ = 0;

  bool headers_complete_ = false;
  bool complete_ = false;
  IoError error_;

  int status_code_ = 0;
  std::vector<HttpHeader> headers_;
  std::vector<uint8_t> body_;

  BodyMode body_mode_ = BodyMode::kNone;
  size_t expected_content_length_ = 0;

  // Chunked decoder state.
  enum class ChunkState {
    kSizeLine,
    kData,
    kDataCrlf,
    kTrailers,
  };
  ChunkState chunk_state_ = ChunkState::kSizeLine;
  size_t current_chunk_remaining_ = 0;
  size_t chunk_framing_bytes_ = 0;
};

// RFC 6455 helpers (self-contained Base64 + SHA-1 + frame codec).
std::string Base64Encode(std::span<const uint8_t> data);
std::array<uint8_t, 20> Sha1Digest(std::span<const uint8_t> data);
std::string ComputeWebSocketAccept(std::string_view client_key);

enum class WsOpcode : uint8_t {
  kContinuation = 0x0,
  kText = 0x1,
  kBinary = 0x2,
  kClose = 0x8,
  kPing = 0x9,
  kPong = 0xA,
};

// Encodes a client-to-server masked RFC 6455 frame.
std::vector<uint8_t> EncodeWsClientFrame(
    WsOpcode opcode, std::span<const uint8_t> payload,
    std::array<uint8_t, 4> mask_key, bool fin = true);

// Encodes a Close payload (2-byte big-endian code + UTF-8 reason).
std::vector<uint8_t> EncodeWsClosePayload(uint16_t code,
                                          std::string_view reason);

struct WsDecodedMessage {
  WsOpcode opcode = WsOpcode::kBinary;  // kBinary, kText, kPing, kPong, kClose
  std::vector<uint8_t> payload;
  uint16_t close_code = 1005;           // valid when opcode == kClose
  std::string close_reason;             // valid when opcode == kClose
};

// Streaming RFC 6455 frame decoder with fragmented message reassembly and
// control-frame interleaving support.
class WsFrameDecoder {
 public:
  explicit WsFrameDecoder(size_t max_message_size = 1024 * 1024,
                          bool allow_masked = false);

  // Feeds bytes and appends completed messages to `out_messages`.
  // Returns false on RFC 6455 protocol violation or size limit exceeded.
  bool feed(std::span<const uint8_t> data,
            std::vector<WsDecodedMessage>* out_messages);

  bool has_error() const { return !error_.ok(); }
  const IoError& error() const { return error_; }

 private:
  void set_error(IoErrorCode code, std::string msg);

  size_t max_message_size_ = 1024 * 1024;
  bool allow_masked_ = false;
  std::vector<uint8_t> buf_;
  size_t pos_ = 0;

  bool in_fragment_ = false;
  WsOpcode fragment_opcode_ = WsOpcode::kBinary;
  std::vector<uint8_t> fragment_buf_;

  IoError error_;
};

}  // namespace iroh::io

#endif  // IROH_IO_CODEC_HPP
