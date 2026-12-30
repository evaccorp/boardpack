#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include "iroh/io/codec.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/io/native.hpp"

namespace iroh::io {
namespace {

std::span<const uint8_t> AsBytes(std::string_view sv) {
  return std::span<const uint8_t>(
      reinterpret_cast<const uint8_t*>(sv.data()), sv.size());
}

// ============================================================================
// MockEventLoop Tests
// ============================================================================

TEST(MockEventLoopTest, TimersFireInChronologicalOrderAndCancelWorks) {
  MockEventLoop loop(/*initial_monotonic_us=*/1000, /*initial_unix_us=*/5000);
  std::vector<std::string> log;

  loop.schedule_after(30, [&]() {
    log.push_back("t30@" + std::to_string(loop.now_monotonic_us()));
  });
  TimerId cancelled = loop.schedule_after(20, [&]() {
    log.push_back("should_not_fire");
  });
  loop.schedule_after(10, [&]() {
    log.push_back("t10@" + std::to_string(loop.now_monotonic_us()));
    loop.schedule_after(5, [&]() {
      log.push_back("t15@" + std::to_string(loop.now_monotonic_us()));
    });
  });
  loop.post([&]() { log.push_back("post0"); });
  loop.cancel_timer(cancelled);

  loop.advance_ms(35);

  ASSERT_EQ(log.size(), 4u);
  EXPECT_EQ(log[0], "post0");
  EXPECT_EQ(log[1], "t10@11000");
  EXPECT_EQ(log[2], "t15@16000");
  EXPECT_EQ(log[3], "t30@31000");
  EXPECT_EQ(loop.now_monotonic_us(), 36000);
  EXPECT_EQ(loop.now_unix_us(), 40000);
  EXPECT_EQ(loop.pending_timers(), 0u);
}

TEST(MockEventLoopTest, RunDrainsAllTimersAndStopInterrupts) {
  MockEventLoop loop;
  int count = 0;
  loop.schedule_after(10, [&]() {
    ++count;
    loop.stop();
  });
  loop.schedule_after(50, [&]() { ++count; });

  loop.run();
  EXPECT_EQ(count, 1);
  EXPECT_EQ(loop.now_monotonic_us(), 10'000);
}

TEST(MockEventLoopTest, CancellingAlreadyFiredTimerDoesNotUndercountPending) {
  MockEventLoop loop;
  const TimerId t1 = loop.schedule_after(5, []() {});
  const TimerId t2 = loop.schedule_after(50, []() {});
  (void)t2;
  loop.advance_ms(10);
  EXPECT_EQ(loop.pending_timers(), 1u);
  loop.cancel_timer(t1);  // already fired
  EXPECT_EQ(loop.pending_timers(), 1u);
}

// ============================================================================
// NativeEventLoop Tests
// ============================================================================

TEST(NativeEventLoopTest, TimersPostAndCancelWork) {
  NativeEventLoop loop;
  const int64_t t0 = loop.now_monotonic_us();
  EXPECT_GT(loop.now_unix_us(), 1'700'000'000'000'000LL);

  std::vector<std::string> events;
  loop.post([&]() { events.push_back("posted"); });
  TimerId bad = loop.schedule_after(10, [&]() { events.push_back("bad"); });
  loop.cancel_timer(bad);
  loop.schedule_after(25, [&]() {
    events.push_back("timer25");
    loop.stop();
  });

  loop.run();
  const int64_t t1 = loop.now_monotonic_us();
  EXPECT_GE(t1 - t0, 15'000);
  ASSERT_EQ(events.size(), 2u);
  EXPECT_EQ(events[0], "posted");
  EXPECT_EQ(events[1], "timer25");
}

// ============================================================================
// URL Parsing & Query Encoding Tests
// ============================================================================

TEST(UrlCodecTest, ParsesHttpHttpsWsWssAndTrailingDot) {
  auto u1 = ParseUrl("https://use1-1.staging-relay.n0.iroh.link./ping");
  ASSERT_TRUE(u1.has_value());
  EXPECT_EQ(u1->scheme, "https");
  EXPECT_EQ(u1->host, "use1-1.staging-relay.n0.iroh.link.");
  EXPECT_EQ(u1->sni_host(), "use1-1.staging-relay.n0.iroh.link");
  EXPECT_EQ(u1->port, 443);
  EXPECT_FALSE(u1->has_explicit_port);
  EXPECT_EQ(u1->target, "/ping");
  EXPECT_EQ(u1->host_header(), "use1-1.staging-relay.n0.iroh.link.");

  auto u2 = ParseUrl("WSS://[::1]:8443/relay?foo=1#ignored");
  ASSERT_TRUE(u2.has_value());
  EXPECT_EQ(u2->scheme, "wss");
  EXPECT_TRUE(u2->is_ipv6);
  EXPECT_EQ(u2->host, "::1");
  EXPECT_EQ(u2->port, 8443);
  EXPECT_TRUE(u2->has_explicit_port);
  EXPECT_EQ(u2->target, "/relay?foo=1");
  EXPECT_EQ(u2->host_header(), "[::1]:8443");

  auto u3 = ParseUrl("http://example.com:80");
  ASSERT_TRUE(u3.has_value());
  EXPECT_EQ(u3->target, "/");
  EXPECT_EQ(u3->host_header(), "example.com");

  EXPECT_FALSE(ParseUrl("ftp://example.com/").has_value());
  EXPECT_FALSE(ParseUrl("https://example.com:99999/").has_value());
  EXPECT_FALSE(ParseUrl("https:///nohost").has_value());
}

TEST(UrlCodecTest, AppendQueryParamPercentEncodesToken) {
  EXPECT_EQ(AppendQueryParam("wss://relay.example.com/relay", "token",
                             "abc+def/123=456&x"),
            "wss://relay.example.com/relay?token=abc%2Bdef%2F123%3D456%26x");
  EXPECT_EQ(AppendQueryParam("wss://relay.example.com/relay?v=3#frag", "token",
                             "secret"),
            "wss://relay.example.com/relay?v=3&token=secret#frag");
}

// ============================================================================
// HttpResponseParser Tests
// ============================================================================

TEST(HttpParserTest, ContentLengthStreamingByteByByte) {
  const std::string raw =
      "HTTP/1.1 200 OK\r\n"
      "Content-Type: text/plain\r\n"
      "Content-Length: 11\r\n"
      "X-Custom:   hello world  \r\n"
      "\r\n"
      "hello iroh!";

  HttpResponseParser parser;
  for (char c : raw) {
    uint8_t b = static_cast<uint8_t>(c);
    ASSERT_TRUE(parser.feed(std::span<const uint8_t>(&b, 1)));
  }
  ASSERT_TRUE(parser.complete());
  EXPECT_EQ(parser.status_code(), 200);
  EXPECT_EQ(parser.header("content-type"), "text/plain");
  EXPECT_EQ(parser.header("x-custom"), "hello world");
  EXPECT_EQ(std::string(parser.body().begin(), parser.body().end()),
            "hello iroh!");
}

TEST(HttpParserTest, ChunkedEncodingWithExtensionsAndTrailers) {
  const std::string raw =
      "HTTP/1.1 200 OK\r\n"
      "Transfer-Encoding: chunked\r\n"
      "\r\n"
      "5;ext=1\r\n"
      "Hello\r\n"
      "7\r\n"
      ", iroh!\r\n"
      "0\r\n"
      "X-Trailer: done\r\n"
      "\r\n";

  HttpResponseParser parser;
  // Feed 2 bytes at a time to exercise all chunk state transitions.
  for (size_t i = 0; i < raw.size(); i += 2) {
    const size_t n = std::min<size_t>(2, raw.size() - i);
    ASSERT_TRUE(parser.feed(AsBytes(std::string_view(raw).substr(i, n))));
  }
  ASSERT_TRUE(parser.complete());
  EXPECT_EQ(parser.status_code(), 200);
  EXPECT_EQ(std::string(parser.body().begin(), parser.body().end()),
            "Hello, iroh!");
}

TEST(HttpParserTest, Upgrade101PreservesLeftoverBytesForWebSocket) {
  const std::string raw =
      "HTTP/1.1 101 Switching Protocols\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"
      "Sec-WebSocket-Protocol: iroh-relay-v3\r\n"
      "\r\n"
      "\x82\x03" "abc";

  HttpResponseParser parser;
  ASSERT_TRUE(parser.feed(AsBytes(raw)));
  ASSERT_TRUE(parser.headers_complete());
  ASSERT_TRUE(parser.complete());
  EXPECT_EQ(parser.status_code(), 101);
  EXPECT_EQ(parser.header("sec-websocket-protocol"), "iroh-relay-v3");
  ASSERT_EQ(parser.leftover().size(), 5u);
  EXPECT_EQ(parser.leftover()[0], 0x82);
}

TEST(HttpParserTest, HeadAndEofBodies) {
  HttpResponseParser head_parser(/*is_head_request=*/true);
  ASSERT_TRUE(head_parser.feed(
      AsBytes("HTTP/1.1 200 OK\r\nContent-Length: 9999\r\n\r\n")));
  EXPECT_TRUE(head_parser.complete());
  EXPECT_TRUE(head_parser.body().empty());

  HttpResponseParser eof_parser;
  ASSERT_TRUE(eof_parser.feed(AsBytes("HTTP/1.1 200 OK\r\n\r\nabcdef")));
  EXPECT_FALSE(eof_parser.complete());
  ASSERT_TRUE(eof_parser.on_eof());
  EXPECT_TRUE(eof_parser.complete());
  EXPECT_EQ(std::string(eof_parser.body().begin(), eof_parser.body().end()),
            "abcdef");
}

// ============================================================================
// RFC 6455 WebSocket Codec Tests
// ============================================================================

TEST(WsCodecTest, Rfc6455AcceptVector) {
  // Exact test vector from RFC 6455 Section 1.3.
  EXPECT_EQ(ComputeWebSocketAccept("dGhlIHNhbXBsZSBub25jZQ=="),
            "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=");
}

TEST(WsCodecTest, ClientFrameEncodeAndDecodeAllLengthTiers) {
  const std::array<uint8_t, 4> mask = {0x37, 0xfa, 0x21, 0x3d};
  const std::vector<size_t> sizes = {0, 17, 125, 126, 500, 65535, 65536, 70000};

  for (size_t sz : sizes) {
    std::vector<uint8_t> payload(sz);
    for (size_t i = 0; i < sz; ++i) {
      payload[i] = static_cast<uint8_t>((i * 31 + 7) & 0xFF);
    }

    auto wire = EncodeWsClientFrame(WsOpcode::kBinary, payload, mask, true);
    // Verify MASK bit is set on client frames.
    ASSERT_GE(wire.size(), 6u);
    EXPECT_NE(wire[1] & 0x80U, 0U);

    WsFrameDecoder decoder(1024 * 1024, /*allow_masked=*/true);
    std::vector<WsDecodedMessage> out;
    // Feed in uneven chunks to verify incremental parsing.
    size_t off = 0;
    while (off < wire.size()) {
      const size_t step = std::min<size_t>(19, wire.size() - off);
      ASSERT_TRUE(decoder.feed(
          std::span<const uint8_t>(wire.data() + off, step), &out));
      off += step;
    }
    ASSERT_EQ(out.size(), 1u) << "size=" << sz;
    EXPECT_EQ(out[0].opcode, WsOpcode::kBinary);
    EXPECT_EQ(out[0].payload, payload);
  }
}

TEST(WsCodecTest, FragmentedMessageWithInterleavedPingAndClose) {
  // Unmasked server frames: Binary(fin=0, "Hel") + Ping("p!") + Cont(fin=1, "lo") + Close(1000, "bye")
  std::vector<uint8_t> wire;
  // Fragment 1: Binary, FIN=0, len=3
  wire.insert(wire.end(), {0x02, 0x03, 'H', 'e', 'l'});
  // Interleaved Ping: FIN=1, len=2
  wire.insert(wire.end(), {0x89, 0x02, 'p', '!'});
  // Fragment 2: Continuation, FIN=1, len=2
  wire.insert(wire.end(), {0x80, 0x02, 'l', 'o'});
  // Close frame: code 1000 (0x03 0xE8) + "bye"
  auto close_pl = EncodeWsClosePayload(1000, "bye");
  wire.push_back(0x88);
  wire.push_back(static_cast<uint8_t>(close_pl.size()));
  wire.insert(wire.end(), close_pl.begin(), close_pl.end());

  WsFrameDecoder decoder;
  std::vector<WsDecodedMessage> out;
  for (uint8_t b : wire) {
    ASSERT_TRUE(decoder.feed(std::span<const uint8_t>(&b, 1), &out));
  }

  ASSERT_EQ(out.size(), 3u);
  EXPECT_EQ(out[0].opcode, WsOpcode::kPing);
  EXPECT_EQ(std::string(out[0].payload.begin(), out[0].payload.end()), "p!");

  EXPECT_EQ(out[1].opcode, WsOpcode::kBinary);
  EXPECT_EQ(std::string(out[1].payload.begin(), out[1].payload.end()), "Hello");

  EXPECT_EQ(out[2].opcode, WsOpcode::kClose);
  EXPECT_EQ(out[2].close_code, 1000);
  EXPECT_EQ(out[2].close_reason, "bye");
}

TEST(WsCodecTest, RejectsProtocolViolationsAndOversizedMessages) {
  std::vector<WsDecodedMessage> out;

  // Non-zero RSV1 bit.
  {
    WsFrameDecoder d;
    const uint8_t bad[] = {0xC2, 0x00};
    EXPECT_FALSE(d.feed(bad, &out));
    EXPECT_EQ(d.error().code, IoErrorCode::kProtocolError);
  }
  // Fragmented Ping (control frame with FIN=0).
  {
    WsFrameDecoder d;
    const uint8_t bad[] = {0x09, 0x00};
    EXPECT_FALSE(d.feed(bad, &out));
    EXPECT_EQ(d.error().code, IoErrorCode::kProtocolError);
  }
  // Oversized control frame (126 bytes).
  {
    WsFrameDecoder d;
    const uint8_t bad[] = {0x89, 126, 0x00, 126};
    EXPECT_FALSE(d.feed(bad, &out));
    EXPECT_EQ(d.error().code, IoErrorCode::kProtocolError);
  }
  // Message exceeding max_message_size.
  {
    WsFrameDecoder d(/*max_message_size=*/16);
    const uint8_t bad[] = {0x82, 20};
    EXPECT_FALSE(d.feed(bad, &out));
    EXPECT_EQ(d.error().code, IoErrorCode::kFrameTooLarge);
  }
}

// ============================================================================
// Phase 2 Security Regression Tests (IO-1 .. IO-11)
// ============================================================================

TEST(UrlCodecSecurityTest, RejectsEmptySniHostDotsBackslashUserinfoNulAndFakeIpv6) {
  // IO-2: Hostnames that collapse to empty string or malformed dot labels.
  EXPECT_FALSE(ParseUrl("https://./").has_value());
  EXPECT_FALSE(ParseUrl("wss://./relay").has_value());
  EXPECT_FALSE(ParseUrl("https://../").has_value());
  EXPECT_FALSE(ParseUrl("https://example.com../").has_value());
  EXPECT_FALSE(ParseUrl("https://.example.com/").has_value());
  EXPECT_FALSE(ParseUrl("https://a..b.example.com/").has_value());

  // IO-7: Embedded NUL, backslash authority confusion, userinfo, and percent host.
  const std::string nul_url("https://attacker.example\0@trusted.example/ping", 46);
  EXPECT_FALSE(ParseUrl(nul_url).has_value());
  EXPECT_FALSE(ParseUrl("https://trusted.example\\@attacker.example/").has_value());
  EXPECT_FALSE(ParseUrl("https://example.com/path\\evil").has_value());
  EXPECT_FALSE(ParseUrl("https://user:pass@example.com/").has_value());
  EXPECT_FALSE(ParseUrl("wss://attacker@trusted.example/relay").has_value());
  EXPECT_FALSE(ParseUrl("https://%31%32%37.0.0.1/").has_value());

  // IO-7: Non-IPv6 / zone-ID / malformed bracketed literals must fail.
  EXPECT_FALSE(ParseUrl("https://[attacker.example.com]/").has_value());
  EXPECT_FALSE(ParseUrl("http://[127.0.0.1]/").has_value());
  EXPECT_FALSE(ParseUrl("https://[fe80::1%25eth0]/").has_value());
  EXPECT_FALSE(ParseUrl("https://[1:::2]/").has_value());
  EXPECT_FALSE(ParseUrl("https://[1:2:3:4:5:6:7::8]/").has_value());
  EXPECT_FALSE(ParseUrl("https://[::gggg]/").has_value());

  // Valid IPv6 literals and canonical_url normalization.
  auto v6_loopback = ParseUrl("https://[::1]:8443/ping#frag");
  ASSERT_TRUE(v6_loopback.has_value());
  EXPECT_TRUE(v6_loopback->is_ipv6);
  EXPECT_EQ(v6_loopback->canonical_url(true), "https://[::1]:8443/ping");

  auto v6_mapped = ParseUrl("https://[::ffff:127.0.0.1]/ping");
  ASSERT_TRUE(v6_mapped.has_value());
  EXPECT_TRUE(v6_mapped->is_ipv6);

  auto v6_full = ParseUrl("wss://[2001:db8:0:0:0:0:2:1]:443/relay");
  ASSERT_TRUE(v6_full.has_value());
  EXPECT_EQ(v6_full->canonical_url(true),
            "wss://[2001:db8:0:0:0:0:2:1]/relay");

  auto fqdn = ParseUrl("https://use1-1.relay.n0.iroh.link.:443/ping#frag");
  ASSERT_TRUE(fqdn.has_value());
  EXPECT_EQ(fqdn->canonical_url(/*strip_trailing_dot=*/true),
            "https://use1-1.relay.n0.iroh.link/ping");
}

TEST(HeaderValidationSecurityTest, RejectsCrlfNulDelimitersAndInvalidTokens) {
  // IO-6: RFC 9110 tchar & field-value enforcement.
  EXPECT_TRUE(IsValidHttpToken("X-Iroh-Challenge"));
  EXPECT_TRUE(IsValidHttpToken("iroh-relay-v3"));
  EXPECT_FALSE(IsValidHttpToken(""));
  EXPECT_FALSE(IsValidHttpToken("Bad Header"));
  EXPECT_FALSE(IsValidHttpToken("Bad:Header"));
  EXPECT_FALSE(IsValidHttpToken("proto,injected"));
  EXPECT_FALSE(IsValidHttpToken(std::string_view("a\0b", 3)));
  EXPECT_FALSE(IsValidHttpToken("proto\x1eproto2"));

  EXPECT_TRUE(IsValidHttpHeaderValue("Bearer token_123\tval"));
  EXPECT_FALSE(IsValidHttpHeaderValue("val\r\nInjected: 1"));
  EXPECT_FALSE(IsValidHttpHeaderValue("val\nInjected: 1"));
  EXPECT_FALSE(IsValidHttpHeaderValue("val\rInjected: 1"));
  EXPECT_FALSE(IsValidHttpHeaderValue(std::string_view("val\0ue", 6)));
  EXPECT_FALSE(IsValidHttpHeaderValue("val\x1eInjected\x1f" "1"));
  EXPECT_FALSE(IsValidHttpHeaderValue("val\x7f"));

  std::string err;
  EXPECT_FALSE(ValidateHttpHeaders(
      std::vector<HttpHeader>{{"Authorization", "Bearer ok\r\nX-Evil: 1"}},
      &err));
}

TEST(HttpParserSecurityTest, RejectsChunkedOverflowAndAmbiguousFraming) {
  // IO-5: size_t wraparound on body_.size() + chunk_len > max_body_bytes_.
  {
    char max_hex[32];
    std::snprintf(max_hex, sizeof(max_hex), "%zx",
                  std::numeric_limits<size_t>::max());
    const std::string payload =
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: chunked\r\n\r\n"
        "4\r\nabcd\r\n" +
        std::string(max_hex) + "\r\nA";

    HttpResponseParser parser(/*is_head_request=*/false, 64 * 1024, 1024);
    EXPECT_FALSE(parser.feed(AsBytes(payload)));
    EXPECT_EQ(parser.error().code, IoErrorCode::kFrameTooLarge);
  }

  // IO-5: Reject Transfer-Encoding combined with Content-Length (smuggling).
  {
    HttpResponseParser parser;
    EXPECT_FALSE(parser.feed(AsBytes(
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Content-Length: 5\r\n\r\n"
        "0\r\n\r\n")));
    EXPECT_EQ(parser.error().code, IoErrorCode::kProtocolError);
  }

  // IO-5: Reject non-chunked final Transfer-Encoding.
  {
    HttpResponseParser parser;
    EXPECT_FALSE(parser.feed(AsBytes(
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: chunked, gzip\r\n\r\n")));
    EXPECT_EQ(parser.error().code, IoErrorCode::kProtocolError);
  }

  // IO-5: Reject conflicting duplicate Content-Length headers.
  {
    HttpResponseParser parser;
    EXPECT_FALSE(parser.feed(AsBytes(
        "HTTP/1.1 200 OK\r\n"
        "Content-Length: 4\r\n"
        "Content-Length: 8\r\n\r\n"
        "abcd")));
    EXPECT_EQ(parser.error().code, IoErrorCode::kProtocolError);
  }
}

TEST(EventLoopSecurityTest, SaturatingDelayAndImmediateCancelDestroysClosure) {
  // IO-8: INT64_MAX delay_ms must saturate instead of wrapping negative and firing.
  {
    MockEventLoop loop(5'000'000);
    bool fired = false;
    auto sentinel = std::make_shared<int>(42);
    std::weak_ptr<int> weak_sentinel = sentinel;
    const TimerId id = loop.schedule_after(
        std::numeric_limits<int64_t>::max(),
        [&fired, captured = std::move(sentinel)]() {
          (void)captured;
          fired = true;
        });
    loop.advance_ms(60'000);
    EXPECT_FALSE(fired);
    EXPECT_FALSE(weak_sentinel.expired());

    // Cancelling immediately frees the closure rather than leaving it in a heap.
    loop.cancel_timer(id);
    EXPECT_TRUE(weak_sentinel.expired());
    EXPECT_EQ(loop.pending_timers(), 0u);
  }

  // IO-8: Same verification on NativeEventLoop.
  {
    NativeEventLoop loop;
    bool huge_fired = false;
    auto sentinel = std::make_shared<int>(99);
    std::weak_ptr<int> weak_sentinel = sentinel;
    const TimerId huge = loop.schedule_after(
        std::numeric_limits<int64_t>::max(),
        [&huge_fired, captured = std::move(sentinel)]() {
          (void)captured;
          huge_fired = true;
        });
    loop.poll_once(0);
    EXPECT_FALSE(huge_fired);
    EXPECT_EQ(loop.pending_timers(), 1u);

    loop.cancel_timer(huge);
    EXPECT_TRUE(weak_sentinel.expired());
    EXPECT_EQ(loop.pending_timers(), 0u);
  }
}

namespace {

#ifdef _WIN32
using TestRawSocket = SOCKET;
constexpr TestRawSocket kBadRawSocket = INVALID_SOCKET;
void CloseRawSocket(TestRawSocket s) {
  if (s != INVALID_SOCKET) closesocket(s);
}
#else
using TestRawSocket = int;
constexpr TestRawSocket kBadRawSocket = -1;
void CloseRawSocket(TestRawSocket s) {
  if (s >= 0) ::close(s);
}
#endif

struct LoopbackListener {
  TestRawSocket fd = kBadRawSocket;
  uint16_t port = 0;

  bool start() {
    fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == kBadRawSocket) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    if (::bind(fd, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
      CloseRawSocket(fd);
      fd = kBadRawSocket;
      return false;
    }
    if (::listen(fd, 8) != 0) {
      CloseRawSocket(fd);
      fd = kBadRawSocket;
      return false;
    }
    sockaddr_in bound{};
#ifdef _WIN32
    int len = sizeof(bound);
#else
    socklen_t len = sizeof(bound);
#endif
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&bound), &len) != 0) {
      CloseRawSocket(fd);
      fd = kBadRawSocket;
      return false;
    }
    port = ntohs(bound.sin_port);
    return true;
  }

  ~LoopbackListener() { CloseRawSocket(fd); }
};

}  // namespace

TEST(NativeEventLoopSecurityTest, FdReuseAbaSuppressesStaleReadinessEvents) {
  // IO-8: Create two connected TCP socket pairs so both client sockets are
  // simultaneously writable in a single poll_once() turn. When the first ready
  // callback unwatches and re-watches the other SocketFd, the new watcher
  // generation must NOT receive the stale revents from the same poll_once batch.
  NativeEventLoop loop;
  LoopbackListener listener;
  ASSERT_TRUE(listener.start());

  auto make_connected_pair = [&](TestRawSocket* c_out, TestRawSocket* s_out) {
    *c_out = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    ASSERT_NE(*c_out, kBadRawSocket);
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dst.sin_port = htons(listener.port);
    ASSERT_EQ(::connect(*c_out, reinterpret_cast<const sockaddr*>(&dst),
                        sizeof(dst)),
              0);
    *s_out = ::accept(listener.fd, nullptr, nullptr);
    ASSERT_NE(*s_out, kBadRawSocket);
  };

  TestRawSocket c1 = kBadRawSocket, s1 = kBadRawSocket;
  TestRawSocket c2 = kBadRawSocket, s2 = kBadRawSocket;
  make_connected_pair(&c1, &s1);
  make_connected_pair(&c2, &s2);

  const SocketFd fd1 = static_cast<SocketFd>(c1);
  const SocketFd fd2 = static_cast<SocketFd>(c2);

  bool first_fired = false;
  bool stale_delivered_to_new_watcher = false;

  auto install_rebound = [&](SocketFd other_fd) {
    loop.unwatch_socket(other_fd);
    loop.watch_socket(other_fd, kPollRead, [&](uint32_t) {
      stale_delivered_to_new_watcher = true;
    });
  };

  loop.watch_socket(fd1, kPollWrite, [&](uint32_t) {
    if (!first_fired) {
      first_fired = true;
      install_rebound(fd2);
    }
  });
  loop.watch_socket(fd2, kPollWrite, [&](uint32_t) {
    if (!first_fired) {
      first_fired = true;
      install_rebound(fd1);
    }
  });

  loop.poll_once(50);
  EXPECT_TRUE(first_fired);
  EXPECT_FALSE(stale_delivered_to_new_watcher);

  loop.unwatch_socket(fd1);
  loop.unwatch_socket(fd2);
  CloseRawSocket(c1);
  CloseRawSocket(s1);
  CloseRawSocket(c2);
  CloseRawSocket(s2);
}

TEST(NativeClientSecurityTest, RejectsHeaderInjectionAndEnforcesMaxResponseBytes) {
  NativeEventLoop loop;
  NativeHttpClient http(&loop);
  NativeWebSocketClient ws(&loop);

  // IO-6: HTTP CRLF header injection rejected before network connect.
  {
    HttpRequest req;
    req.url = "http://127.0.0.1:9/test";
    req.headers.push_back({"X-Test", "ok\r\nX-Injected: pwn"});
    HttpResponse got;
    bool done = false;
    http.send(std::move(req), [&](HttpResponse r) {
      got = std::move(r);
      done = true;
      loop.stop();
    });
    loop.run();
    ASSERT_TRUE(done);
    EXPECT_EQ(got.error.code, IoErrorCode::kProtocolError);
  }

  // IO-6: WebSocket extra_headers & subprotocol injection rejected.
  {
    WsConnectOptions opts;
    opts.url = "ws://127.0.0.1:9/relay";
    opts.extra_headers.push_back({"Authorization", "Bearer tok\r\nEvil: 1"});
    bool got_err = false;
    WsCallbacks cbs;
    cbs.on_error = [&](std::string_view) {
      got_err = true;
      loop.stop();
    };
    auto conn = ws.connect(std::move(opts), std::move(cbs));
    loop.run();
    EXPECT_TRUE(got_err);
  }
  {
    WsConnectOptions opts;
    opts.url = "ws://127.0.0.1:9/relay";
    opts.subprotocols = {"iroh-relay-v3\r\nEvil: 1"};
    bool got_err = false;
    WsCallbacks cbs;
    cbs.on_error = [&](std::string_view) {
      got_err = true;
      loop.stop();
    };
    auto conn = ws.connect(std::move(opts), std::move(cbs));
    loop.run();
    EXPECT_TRUE(got_err);
  }

  // IO-5 / DISC-4: HttpRequest::max_response_bytes strictly enforced.
  {
    LoopbackListener server;
    ASSERT_TRUE(server.start());
    std::thread srv([&]() {
      TestRawSocket peer = ::accept(server.fd, nullptr, nullptr);
      if (peer == kBadRawSocket) return;
      char req_buf[512];
      (void)::recv(peer, req_buf, sizeof(req_buf), 0);
      const std::string body(2048, 'Z');
      const std::string resp =
          "HTTP/1.1 200 OK\r\nContent-Length: 2048\r\nConnection: close\r\n\r\n" +
          body;
      (void)::send(peer, resp.data(), static_cast<int>(resp.size()), 0);
      CloseRawSocket(peer);
    });

    HttpRequest req;
    req.url = "http://127.0.0.1:" + std::to_string(server.port) + "/pkarr";
    req.max_response_bytes = 1072;
    HttpResponse got;
    bool done = false;
    http.send(std::move(req), [&](HttpResponse r) {
      got = std::move(r);
      done = true;
      loop.stop();
    });
    loop.run();
    srv.join();
    ASSERT_TRUE(done);
    EXPECT_EQ(got.error.code, IoErrorCode::kFrameTooLarge);
  }
}

TEST(NativeClientSecurityTest, WsRejectsUnrequestedSubprotocolAndWriteResetNoUaf) {
  NativeEventLoop loop;
  NativeWebSocketClient ws(&loop);

  auto parse_ws_key = [](std::string_view req) -> std::string {
    const std::string_view needle = "Sec-WebSocket-Key: ";
    const size_t pos = req.find(needle);
    if (pos == std::string_view::npos) return {};
    const size_t start = pos + needle.size();
    const size_t end = req.find("\r\n", start);
    return std::string(req.substr(start, end - start));
  };

  // IO-11: Server returning unrequested Sec-WebSocket-Protocol must fail.
  {
    LoopbackListener server;
    ASSERT_TRUE(server.start());
    std::thread srv([&]() {
      TestRawSocket peer = ::accept(server.fd, nullptr, nullptr);
      if (peer == kBadRawSocket) return;
      char req_buf[1024]{};
      const int n = ::recv(peer, req_buf, sizeof(req_buf) - 1, 0);
      if (n > 0) {
        const std::string key = parse_ws_key(std::string_view(req_buf, n));
        const std::string accept = ComputeWebSocketAccept(key);
        const std::string resp =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + accept + "\r\n"
            "Sec-WebSocket-Protocol: unrequested-proto\r\n\r\n";
        (void)::send(peer, resp.data(), static_cast<int>(resp.size()), 0);
      }
      CloseRawSocket(peer);
    });

    WsConnectOptions opts;
    opts.url = "ws://127.0.0.1:" + std::to_string(server.port) + "/relay";
    opts.subprotocols = {"iroh-relay-v3"};
    bool opened = false;
    bool errored = false;
    WsCallbacks cbs;
    cbs.on_open = [&](std::string_view) { opened = true; };
    cbs.on_error = [&](std::string_view) {
      errored = true;
      loop.stop();
    };
    auto conn = ws.connect(std::move(opts), std::move(cbs));
    loop.run();
    srv.join();
    EXPECT_FALSE(opened);
    EXPECT_TRUE(errored);
  }

  // IO-4: Synchronous write failure after server TCP RST (when stream_ has
  // use_count() == 1 outside on_socket_event) must cleanly fail without UAF.
  {
    LoopbackListener server;
    ASSERT_TRUE(server.start());
    std::thread srv([&]() {
      TestRawSocket peer = ::accept(server.fd, nullptr, nullptr);
      if (peer == kBadRawSocket) return;
      char req_buf[1024]{};
      const int n = ::recv(peer, req_buf, sizeof(req_buf) - 1, 0);
      if (n > 0) {
        const std::string key = parse_ws_key(std::string_view(req_buf, n));
        const std::string accept = ComputeWebSocketAccept(key);
        const std::string resp =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + accept + "\r\n"
            "Sec-WebSocket-Protocol: iroh-relay-v3\r\n\r\n";
        (void)::send(peer, resp.data(), static_cast<int>(resp.size()), 0);
      }
      // Force immediate TCP RST on close.
      linger lg{};
      lg.l_onoff = 1;
      lg.l_linger = 0;
#ifdef _WIN32
      setsockopt(peer, SOL_SOCKET, SO_LINGER,
                 reinterpret_cast<const char*>(&lg), sizeof(lg));
#else
      setsockopt(peer, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));
#endif
      CloseRawSocket(peer);
    });

    std::shared_ptr<WebSocketConnection> conn;
    WsConnectOptions opts;
    opts.url = "ws://127.0.0.1:" + std::to_string(server.port) + "/relay";
    opts.subprotocols = {"iroh-relay-v3"};
    bool closed_or_errored = false;
    WsCallbacks cbs;
    cbs.on_open = [&](std::string_view proto) {
      EXPECT_EQ(proto, "iroh-relay-v3");
      // Schedule writes from a timer callback (outside on_socket_event) after
      // the server sends RST, exercising NonBlockingStream::write() self-pinning.
      loop.schedule_after(15, [&]() {
        const std::vector<uint8_t> chunk(32768, 0xAB);
        for (int i = 0; i < 8 && conn; ++i) {
          if (!conn->send_binary(chunk)) break;
        }
      });
    };
    cbs.on_error = [&](std::string_view) {
      closed_or_errored = true;
      conn.reset();
      loop.stop();
    };
    cbs.on_close = [&](uint16_t, std::string_view) {
      closed_or_errored = true;
      conn.reset();
      loop.stop();
    };
    conn = ws.connect(std::move(opts), std::move(cbs));
    loop.schedule_after(1000, [&]() { loop.stop(); });
    loop.run();
    srv.join();
    EXPECT_TRUE(closed_or_errored);
  }
}

TEST(NativeTlsSecurityTest, FilteredSystemTrustStoreInitializesAndStartsHandshake) {
  // IO-3: Verify CreateNativeTlsClientContext(insecure_skip_verify=false)
  // successfully loads Server-Auth trusted root CAs and initiates a TLS
  // client handshake (failing cleanly against a non-TLS loopback peer).
  NativeEventLoop loop;
  NativeHttpClient http(&loop);
  LoopbackListener server;
  ASSERT_TRUE(server.start());

  std::thread srv([&]() {
    TestRawSocket peer = ::accept(server.fd, nullptr, nullptr);
    if (peer == kBadRawSocket) return;
    char client_hello[256];
    const int n = ::recv(peer, client_hello, sizeof(client_hello), 0);
    if (n > 0) {
      const char plain[] = "NOT_TLS\r\n";
      (void)::send(peer, plain, sizeof(plain) - 1, 0);
    }
    CloseRawSocket(peer);
  });

  HttpRequest req;
  req.url = "https://127.0.0.1:" + std::to_string(server.port) + "/ping";
  req.insecure_skip_verify = false;
  req.timeout_ms = 3000;

  HttpResponse got;
  bool done = false;
  http.send(std::move(req), [&](HttpResponse r) {
    got = std::move(r);
    done = true;
    loop.stop();
  });
  loop.run();
  srv.join();

  ASSERT_TRUE(done);
  EXPECT_EQ(got.error.code, IoErrorCode::kTlsHandshakeFailed);
  EXPECT_EQ(got.error.message.find("No root CA certificates loaded"),
            std::string::npos);
  EXPECT_EQ(got.error.message.find("CertOpenSystemStoreA"),
            std::string::npos);
}

TEST(NativeTlsSecurityTest, LoopbackOpenSslServerVerifiesAndRejectsSelfSignedCert) {
  // Generate an ephemeral self-signed P-256 certificate with IP:127.0.0.1 SAN.
  EVP_PKEY* raw_pkey = EVP_EC_gen("P-256");
  ASSERT_NE(raw_pkey, nullptr);
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey(raw_pkey,
                                                           &EVP_PKEY_free);

  std::unique_ptr<X509, decltype(&X509_free)> cert(X509_new(), &X509_free);
  ASSERT_NE(cert, nullptr);
  ASSERT_EQ(X509_set_version(cert.get(), 2), 1);  // X.509 v3
  ASSERT_EQ(ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), 1), 1);
  ASSERT_NE(X509_gmtime_adj(X509_getm_notBefore(cert.get()), -300), nullptr);
  ASSERT_NE(X509_gmtime_adj(X509_getm_notAfter(cert.get()), 3600), nullptr);
  ASSERT_EQ(X509_set_pubkey(cert.get(), pkey.get()), 1);

  std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> name(X509_NAME_new(),
                                                             &X509_NAME_free);
  ASSERT_NE(name, nullptr);
  ASSERT_EQ(X509_NAME_add_entry_by_txt(
                name.get(), "CN", MBSTRING_ASC,
                reinterpret_cast<const unsigned char*>("127.0.0.1"), -1, -1, 0),
            1);
  ASSERT_EQ(X509_set_subject_name(cert.get(), name.get()), 1);
  ASSERT_EQ(X509_set_issuer_name(cert.get(), name.get()), 1);

  X509V3_CTX v3ctx;
  X509V3_set_ctx_nodb(&v3ctx);
  X509V3_set_ctx(&v3ctx, cert.get(), cert.get(), nullptr, nullptr, 0);
  X509_EXTENSION* san_ext = X509V3_EXT_conf_nid(
      nullptr, &v3ctx, NID_subject_alt_name, "IP:127.0.0.1");
  ASSERT_NE(san_ext, nullptr);
  ASSERT_EQ(X509_add_ext(cert.get(), san_ext, -1), 1);
  X509_EXTENSION_free(san_ext);

  ASSERT_GT(X509_sign(cert.get(), pkey.get(), EVP_sha256()), 0);

  std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> srv_ctx(
      SSL_CTX_new(TLS_server_method()), &SSL_CTX_free);
  ASSERT_NE(srv_ctx, nullptr);
  ASSERT_EQ(SSL_CTX_use_certificate(srv_ctx.get(), cert.get()), 1);
  ASSERT_EQ(SSL_CTX_use_PrivateKey(srv_ctx.get(), pkey.get()), 1);

  NativeEventLoop loop;
  NativeHttpClient http(&loop);
  LoopbackListener server;
  ASSERT_TRUE(server.start());

  std::thread srv([&]() {
    for (int i = 0; i < 2; ++i) {
      TestRawSocket peer = ::accept(server.fd, nullptr, nullptr);
      if (peer == kBadRawSocket) break;
      SSL* ssl = SSL_new(srv_ctx.get());
      if (ssl) {
        SSL_set_fd(ssl, static_cast<int>(peer));
        if (SSL_accept(ssl) == 1) {
          char req_buf[1024];
          const int rn = SSL_read(ssl, req_buf, sizeof(req_buf));
          if (rn > 0) {
            const char resp[] =
                "HTTP/1.1 200 OK\r\n"
                "Content-Length: 6\r\n"
                "Connection: close\r\n\r\n"
                "tls-ok";
            (void)SSL_write(ssl, resp, static_cast<int>(sizeof(resp) - 1));
          }
          (void)SSL_shutdown(ssl);
        }
        SSL_free(ssl);
      }
      CloseRawSocket(peer);
    }
  });

  // 1. Default strict verification (insecure_skip_verify = false) MUST reject
  //    the untrusted self-signed cert with IoErrorCode::kTlsVerifyFailed.
  {
    HttpRequest req;
    req.url = "https://127.0.0.1:" + std::to_string(server.port) + "/strict";
    req.insecure_skip_verify = false;
    req.timeout_ms = 5000;
    HttpResponse got;
    bool done = false;
    http.send(std::move(req), [&](HttpResponse r) {
      got = std::move(r);
      done = true;
      loop.stop();
    });
    loop.run();
    ASSERT_TRUE(done);
    EXPECT_EQ(got.error.code, IoErrorCode::kTlsVerifyFailed)
        << got.error.message;
  }

  // 2. Test-only insecure_skip_verify = true completes full TLS handshake and
  //    receives 200 OK over encrypted stream.
  {
    HttpRequest req;
    req.url = "https://127.0.0.1:" + std::to_string(server.port) + "/insecure";
    req.insecure_skip_verify = true;
    req.timeout_ms = 5000;
    HttpResponse got;
    bool done = false;
    http.send(std::move(req), [&](HttpResponse r) {
      got = std::move(r);
      done = true;
      loop.stop();
    });
    loop.run();
    ASSERT_TRUE(done);
    EXPECT_TRUE(got.ok()) << got.error.message;
    EXPECT_EQ(got.status_code, 200);
    EXPECT_EQ(std::string(got.body.begin(), got.body.end()), "tls-ok");
  }

  srv.join();
}

// ============================================================================
// Pair 3 Security Regression Tests (Codec + MockEventLoop)
// ============================================================================

TEST(SsrfPredicateTest, ClassifiesIpv4Ipv6AndHostnames) {
  // Disallowed IPv4 ranges (RFC 6890 + VERIFY-RELAY-2).
  EXPECT_TRUE(IsDisallowedPeerIpv4({0, 0, 0, 0}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({0, 1, 2, 3}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({10, 0, 0, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({100, 64, 0, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({100, 127, 255, 254}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({127, 0, 0, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({127, 255, 255, 254}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({169, 254, 169, 254}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({172, 16, 0, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({172, 31, 255, 254}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({192, 0, 0, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({192, 0, 2, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({192, 168, 1, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({198, 18, 0, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({198, 19, 255, 254}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({198, 51, 100, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({203, 0, 113, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({224, 0, 0, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({240, 0, 0, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv4({255, 255, 255, 255}));

  // Allowed public IPv4 addresses (including range boundaries).
  EXPECT_FALSE(IsDisallowedPeerIpv4({1, 1, 1, 1}));
  EXPECT_FALSE(IsDisallowedPeerIpv4({8, 8, 8, 8}));
  EXPECT_FALSE(IsDisallowedPeerIpv4({100, 63, 255, 255}));
  EXPECT_FALSE(IsDisallowedPeerIpv4({100, 128, 0, 1}));
  EXPECT_FALSE(IsDisallowedPeerIpv4({172, 15, 255, 255}));
  EXPECT_FALSE(IsDisallowedPeerIpv4({172, 32, 0, 1}));
  EXPECT_FALSE(IsDisallowedPeerIpv4({198, 17, 255, 255}));
  EXPECT_FALSE(IsDisallowedPeerIpv4({198, 20, 0, 1}));
  EXPECT_FALSE(IsDisallowedPeerIpv4({223, 255, 255, 255}));

  // Disallowed IPv6 ranges.
  EXPECT_TRUE(IsDisallowedPeerIpv6({}));  // ::
  EXPECT_TRUE(IsDisallowedPeerIpv6({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}));  // ::1
  EXPECT_TRUE(IsDisallowedPeerIpv6({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 8, 8, 8, 8}));  // ::/96
  EXPECT_TRUE(IsDisallowedPeerIpv6({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 127, 0, 0, 1}));  // ::ffff:127.0.0.1
  EXPECT_FALSE(IsDisallowedPeerIpv6({0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 8, 8, 8, 8}));   // ::ffff:8.8.8.8
  EXPECT_TRUE(IsDisallowedPeerIpv6({0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0, 0, 10, 0, 0, 1}));   // ::ffff:0:10.0.0.1
  EXPECT_FALSE(IsDisallowedPeerIpv6({0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff, 0, 0, 1, 1, 1, 1}));   // ::ffff:0:1.1.1.1
  EXPECT_TRUE(IsDisallowedPeerIpv6({0, 0x64, 0xff, 0x9b, 0, 0, 0, 0, 0, 0, 0, 0, 169, 254, 169, 254}));  // 64:ff9b::169.254.169.254
  EXPECT_FALSE(IsDisallowedPeerIpv6({0, 0x64, 0xff, 0x9b, 0, 0, 0, 0, 0, 0, 0, 0, 8, 8, 4, 4}));           // 64:ff9b::8.8.4.4
  EXPECT_TRUE(IsDisallowedPeerIpv6({0, 0x64, 0xff, 0x9b, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}));  // 64:ff9b:1::1
  EXPECT_TRUE(IsDisallowedPeerIpv6({0x01, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}));     // 100::1
  EXPECT_TRUE(IsDisallowedPeerIpv6({0x20, 0x01, 0x00, 0x00, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}));  // Teredo
  EXPECT_TRUE(IsDisallowedPeerIpv6({0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}));  // 2001:db8::1
  EXPECT_TRUE(IsDisallowedPeerIpv6({0x20, 0x02, 127, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}));      // 6to4 loopback
  EXPECT_FALSE(IsDisallowedPeerIpv6({0x20, 0x02, 8, 8, 8, 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}));       // 6to4 public
  EXPECT_TRUE(IsDisallowedPeerIpv6({0xfc, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv6({0xfd, 0x12, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv6({0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv6({0xfe, 0xc0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}));
  EXPECT_TRUE(IsDisallowedPeerIpv6({0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1}));
  // Allowed public IPv6.
  EXPECT_FALSE(IsDisallowedPeerIpv6({0x20, 0x01, 0x48, 0x60, 0x48, 0x60, 0, 0, 0, 0, 0, 0, 0, 0, 0x88, 0x88}));

  // Hostname & literal helper.
  EXPECT_TRUE(IsDisallowedPeerHost(""));
  EXPECT_TRUE(IsDisallowedPeerHost("."));
  EXPECT_TRUE(IsDisallowedPeerHost("localhost"));
  EXPECT_TRUE(IsDisallowedPeerHost("LOCALHOST."));
  EXPECT_TRUE(IsDisallowedPeerHost("sub.localhost"));
  EXPECT_TRUE(IsDisallowedPeerHost("sub.LOCALHOST."));
  EXPECT_FALSE(IsDisallowedPeerHost("notlocalhost"));
  EXPECT_TRUE(IsDisallowedPeerHost("127.0.0.1"));
  EXPECT_TRUE(IsDisallowedPeerHost("127.0.0.1."));
  EXPECT_FALSE(IsDisallowedPeerHost("8.8.8.8"));
  EXPECT_FALSE(IsDisallowedPeerHost("relay.example.com."));
  EXPECT_TRUE(IsDisallowedPeerHost("::1", /*is_ipv6=*/true));
  EXPECT_TRUE(IsDisallowedPeerHost("::ffff:127.0.0.1", /*is_ipv6=*/true));
  EXPECT_FALSE(IsDisallowedPeerHost("::ffff:8.8.8.8", /*is_ipv6=*/true));
  EXPECT_TRUE(IsDisallowedPeerHost("2001:db8::1", /*is_ipv6=*/true));
  EXPECT_TRUE(IsDisallowedPeerHost("invalid-ipv6", /*is_ipv6=*/true));
  EXPECT_FALSE(IsDisallowedPeerHost("2001:4860:4860::8888", /*is_ipv6=*/true));
}

TEST(UrlCodecSecurityTest, RejectsNumericHostsAndNormalizesPathOnly) {
  // IO-4: WHATWG "ends in a number" hosts rejected unless canonical dotted-quad
  // without trailing dot.
  EXPECT_FALSE(ParseUrl("http://127.1/").has_value());
  EXPECT_FALSE(ParseUrl("http://0177.0.0.1/").has_value());
  EXPECT_FALSE(ParseUrl("http://2130706433/").has_value());
  EXPECT_FALSE(ParseUrl("http://0x7f000001/").has_value());
  EXPECT_FALSE(ParseUrl("http://127.0.0.1./").has_value());
  EXPECT_FALSE(ParseUrl("https://foo.123/").has_value());
  EXPECT_FALSE(ParseUrl("https://foo.0x1/").has_value());
  EXPECT_FALSE(ParseUrl("https://foo.0X/").has_value());
  EXPECT_TRUE(ParseUrl("http://127.0.0.1/").has_value());
  EXPECT_TRUE(ParseUrl("https://127.0.0.1.nip.io/").has_value());

  // IO-7: RFC 3986 target validation & dot-segment collapse strictly on path.
  EXPECT_EQ(ParseUrl("https://example.com/a/b/../c")->target, "/a/c");
  EXPECT_EQ(ParseUrl("https://example.com/a/b/..")->target, "/a/");
  EXPECT_EQ(ParseUrl("https://example.com/a/%2e%2e/b")->target, "/b");
  EXPECT_EQ(ParseUrl("https://example.com/a/%2E./b")->target, "/b");
  EXPECT_EQ(ParseUrl("https://example.com/../a")->target, "/a");
  EXPECT_EQ(ParseUrl("https://example.com/a/.")->target, "/a/");
  EXPECT_EQ(ParseUrl("https://example.com/a/b/../c?x=a/b/../d?q=1")->target,
            "/a/c?x=a/b/../d?q=1");
  EXPECT_EQ(ParseUrl("https://example.com?x=../keep")->target, "/?x=../keep");

  EXPECT_FALSE(ParseUrl("https://example.com/a/%2").has_value());
  EXPECT_FALSE(ParseUrl("https://example.com/a/%ZZ").has_value());
  EXPECT_FALSE(ParseUrl("https://example.com/a?x=%").has_value());
  EXPECT_FALSE(ParseUrl("https://example.com/a[b]").has_value());
}

TEST(HeaderValidationSecurityTest, ValidateHttpRequestHeadersEnforcesPolicy) {
  std::string err;
  EXPECT_TRUE(ValidateHttpRequestHeaders(
      HttpMethod::kGet,
      std::vector<HttpHeader>{{"Accept", "*/*"}, {"Connection", "close"}}, 0,
      &err));
  EXPECT_TRUE(ValidateHttpRequestHeaders(
      HttpMethod::kPost,
      std::vector<HttpHeader>{{"Content-Length", "5"}}, 5, &err));

  // GET/HEAD with body or non-zero Content-Length.
  EXPECT_FALSE(ValidateHttpRequestHeaders(HttpMethod::kGet, {}, 1, &err));
  EXPECT_FALSE(ValidateHttpRequestHeaders(HttpMethod::kHead, {}, 4, &err));
  EXPECT_FALSE(ValidateHttpRequestHeaders(
      HttpMethod::kGet,
      std::vector<HttpHeader>{{"Content-Length", "2"}}, 0, &err));

  // Transfer-Encoding disallowed on requests.
  EXPECT_FALSE(ValidateHttpRequestHeaders(
      HttpMethod::kPost,
      std::vector<HttpHeader>{{"Transfer-Encoding", "chunked"}}, 0, &err));

  // Duplicate Host / Content-Length / Authorization / User-Agent / Connection.
  EXPECT_FALSE(ValidateHttpRequestHeaders(
      HttpMethod::kGet,
      std::vector<HttpHeader>{{"Host", "a"}, {"host", "b"}}, 0, &err));
  EXPECT_FALSE(ValidateHttpRequestHeaders(
      HttpMethod::kPost,
      std::vector<HttpHeader>{{"Content-Length", "3"}, {"Content-Length", "3"}},
      3, &err));
  EXPECT_FALSE(ValidateHttpRequestHeaders(
      HttpMethod::kGet,
      std::vector<HttpHeader>{{"Authorization", "a"}, {"Authorization", "b"}},
      0, &err));
  EXPECT_FALSE(ValidateHttpRequestHeaders(
      HttpMethod::kGet,
      std::vector<HttpHeader>{{"User-Agent", "a"}, {"user-agent", "b"}}, 0,
      &err));
  EXPECT_FALSE(ValidateHttpRequestHeaders(
      HttpMethod::kGet,
      std::vector<HttpHeader>{{"Connection", "close"}, {"Connection", "close"}},
      0, &err));

  // Non-close Connection rejected.
  EXPECT_FALSE(ValidateHttpRequestHeaders(
      HttpMethod::kGet,
      std::vector<HttpHeader>{{"Connection", "keep-alive"}}, 0, &err));

  // Strict decimal Content-Length matching body_size.
  EXPECT_FALSE(ValidateHttpRequestHeaders(
      HttpMethod::kPost,
      std::vector<HttpHeader>{{"Content-Length", "+5"}}, 5, &err));
  EXPECT_FALSE(ValidateHttpRequestHeaders(
      HttpMethod::kPost,
      std::vector<HttpHeader>{{"Content-Length", " 5"}}, 5, &err));
  EXPECT_FALSE(ValidateHttpRequestHeaders(
      HttpMethod::kPost,
      std::vector<HttpHeader>{{"Content-Length", "4"}}, 5, &err));
}

TEST(HttpParserSecurityTest, HandlesInterim1xxAndStrictFramingLimits) {
  // IO-10: Multiple non-101 1xx responses consumed across chunks.
  {
    HttpResponseParser p;
    const std::string part1 =
        "HTTP/1.1 100 Continue\r\n\r\n"
        "HTTP/1.1 103 Early Hints\r\nLink: </a.css>\r\n\r\n";
    ASSERT_TRUE(p.feed(AsBytes(part1)));
    EXPECT_FALSE(p.headers_complete());
    EXPECT_FALSE(p.has_error());

    const std::string part2 =
        "HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok";
    ASSERT_TRUE(p.feed(AsBytes(part2)));
    ASSERT_TRUE(p.complete());
    EXPECT_EQ(p.status_code(), 200);
    EXPECT_EQ(std::string(p.body().begin(), p.body().end()), "ok");
    EXPECT_FALSE(p.header("Link").has_value());
  }

  // IO-10: Reject > 8 interim 1xx blocks.
  {
    std::string raw;
    for (int i = 0; i < 9; ++i) {
      raw += "HTTP/1.1 100 Continue\r\n\r\n";
    }
    raw += "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
    HttpResponseParser p;
    EXPECT_FALSE(p.feed(AsBytes(raw)));
    EXPECT_EQ(p.error().code, IoErrorCode::kProtocolError);
  }

  // IO-10: Cumulative header byte limit enforced across 1xx + final headers.
  {
    const std::string raw =
        "HTTP/1.1 100 Continue\r\n\r\n"
        "HTTP/1.1 200 OK\r\n\r\n";
    // First block is 25 bytes incl. \r\n\r\n, second is 19 bytes (total 44).
    HttpResponseParser p(false, /*max_header_bytes=*/43, 1024);
    EXPECT_FALSE(p.feed(AsBytes(raw)));
    EXPECT_EQ(p.error().code, IoErrorCode::kProtocolError);
  }

  // IO-11 + CROSS-50: Strict status line & header name/value rules.
  {
    HttpResponseParser ok_no_reason;
    ASSERT_TRUE(ok_no_reason.feed(AsBytes("HTTP/1.1 200\r\n\r\n")));
    ASSERT_TRUE(ok_no_reason.on_eof());
    EXPECT_EQ(ok_no_reason.status_code(), 200);

    HttpResponseParser ok_empty_reason;
    ASSERT_TRUE(ok_empty_reason.feed(AsBytes("HTTP/1.1 200 \r\n\r\n")));
    ASSERT_TRUE(ok_empty_reason.on_eof());
    EXPECT_EQ(ok_empty_reason.status_code(), 200);

    HttpResponseParser bad_ver;
    EXPECT_FALSE(bad_ver.feed(AsBytes("HTTP/1.2 200 OK\r\n\r\n")));

    HttpResponseParser bad_no_sp;
    EXPECT_FALSE(bad_no_sp.feed(AsBytes("HTTP/1.1 200OK\r\n\r\n")));

    HttpResponseParser bad_two_sp;
    EXPECT_FALSE(bad_two_sp.feed(AsBytes("HTTP/1.1  200 OK\r\n\r\n")));

    HttpResponseParser bad_reason_cr;
    EXPECT_FALSE(bad_reason_cr.feed(AsBytes("HTTP/1.1 200 O\rK\r\n\r\n")));

    HttpResponseParser bad_name_space;
    EXPECT_FALSE(bad_name_space.feed(AsBytes("HTTP/1.1 200 OK\r\nX-A : 1\r\n\r\n")));

    HttpResponseParser bad_val_cr;
    EXPECT_FALSE(bad_val_cr.feed(AsBytes("HTTP/1.1 200 OK\r\nX-A: 1\r\r\n\r\n")));
  }

  // IO-12: Only a single "chunked" Transfer-Encoding token allowed.
  {
    HttpResponseParser p1;
    EXPECT_FALSE(p1.feed(AsBytes(
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip, chunked\r\n\r\n")));
    HttpResponseParser p2;
    EXPECT_FALSE(p2.feed(AsBytes(
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked, chunked\r\n\r\n")));
    HttpResponseParser p3;
    EXPECT_FALSE(p3.feed(AsBytes(
        "HTTP/1.1 200 OK\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Transfer-Encoding: chunked\r\n\r\n")));
  }

  // IO-13: Uniform +4 accounting for headers/trailers and chunk size line cap.
  {
    const std::string hdr = "HTTP/1.1 200 OK\r\n\r\n";  // 15 + 4 = 19 bytes
    HttpResponseParser p_fail(false, /*max_header_bytes=*/18, 1024);
    EXPECT_FALSE(p_fail.feed(AsBytes(hdr)));
    HttpResponseParser p_ok(false, /*max_header_bytes=*/19, 1024);
    ASSERT_TRUE(p_ok.feed(AsBytes(hdr)));

    const std::string long_chunk =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n" +
        std::string(4097, '0') + "\r\n\r\n";
    HttpResponseParser p_long;
    EXPECT_FALSE(p_long.feed(AsBytes(long_chunk)));
    EXPECT_EQ(p_long.error().code, IoErrorCode::kProtocolError);
  }

  // IO-14: Strict chunk size line and trailer validation.
  {
    HttpResponseParser lead_sp;
    EXPECT_FALSE(lead_sp.feed(AsBytes(
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n 1\r\na\r\n0\r\n\r\n")));

    HttpResponseParser bad_ext;
    EXPECT_FALSE(bad_ext.feed(AsBytes(
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1;a\rb\r\na\r\n0\r\n\r\n")));

    HttpResponseParser bad_trailer_name;
    EXPECT_FALSE(bad_trailer_name.feed(AsBytes(
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nX-T : 1\r\n\r\n")));

    HttpResponseParser bad_trailer_cr;
    EXPECT_FALSE(bad_trailer_cr.feed(AsBytes(
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n0\r\nX-T: 1\r\r\n\r\n")));

    HttpResponseParser trailing_bws_ok;
    ASSERT_TRUE(trailing_bws_ok.feed(AsBytes(
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n1 \t;k=v\r\na\r\n0\r\n\r\n")));
    ASSERT_TRUE(trailing_bws_ok.complete());
    EXPECT_EQ(std::string(trailing_bws_ok.body().begin(),
                          trailing_bws_ok.body().end()),
              "a");
  }

  // D8: Huge max_header_bytes_ does not wrap size_t * 4 in parse_chunked.
  {
    HttpResponseParser p(false, std::numeric_limits<size_t>::max() / 2, 1024);
    ASSERT_TRUE(p.feed(AsBytes(
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\nhi\r\n0\r\n\r\n")));
    ASSERT_TRUE(p.complete());
    EXPECT_EQ(std::string(p.body().begin(), p.body().end()), "hi");
  }
}

TEST(WsCodecSecurityTest, ValidatesUtf8CloseCodesMaskingAndMinimalLengths) {
  // Strict UTF-8 validation & truncation.
  EXPECT_TRUE(IsValidUtf8(""));
  EXPECT_TRUE(IsValidUtf8("hello"));
  EXPECT_TRUE(IsValidUtf8("\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80"));  // é € 😀
  EXPECT_FALSE(IsValidUtf8(std::string_view("\xC0\xAF", 2)));          // overlong
  EXPECT_FALSE(IsValidUtf8(std::string_view("\xED\xA0\x80", 3)));      // surrogate
  EXPECT_FALSE(IsValidUtf8(std::string_view("\xF4\x90\x80\x80", 4)));  // > U+10FFFF
  EXPECT_FALSE(IsValidUtf8(std::string_view("\xE2\x82", 2)));          // truncated
  EXPECT_FALSE(IsValidUtf8(std::string_view("\x80", 1)));              // stray cont

  EXPECT_EQ(TruncateUtf8Bytes("ab\xF0\x9F\x98\x80", 5), "ab");
  EXPECT_EQ(TruncateUtf8Bytes("ab\xF0\x9F\x98\x80", 6), "ab\xF0\x9F\x98\x80");
  EXPECT_EQ(TruncateUtf8Bytes(std::string_view("ok\xFFx", 4), 10), "ok");

  // Close codes & EncodeWsClosePayload normalization/truncation.
  EXPECT_FALSE(IsValidWsWireCloseCode(999));
  EXPECT_TRUE(IsValidWsWireCloseCode(1000));
  EXPECT_TRUE(IsValidWsWireCloseCode(1003));
  EXPECT_FALSE(IsValidWsWireCloseCode(1004));
  EXPECT_FALSE(IsValidWsWireCloseCode(1005));
  EXPECT_FALSE(IsValidWsWireCloseCode(1006));
  EXPECT_TRUE(IsValidWsWireCloseCode(1007));
  EXPECT_TRUE(IsValidWsWireCloseCode(1014));
  EXPECT_FALSE(IsValidWsWireCloseCode(1015));
  EXPECT_FALSE(IsValidWsWireCloseCode(2999));
  EXPECT_TRUE(IsValidWsWireCloseCode(3000));
  EXPECT_TRUE(IsValidWsWireCloseCode(4999));
  EXPECT_FALSE(IsValidWsWireCloseCode(5000));

  std::string long_reason(122, 'a');
  long_reason += "\xC3\xA9";  // 2-byte char straddling byte 123
  auto encoded = EncodeWsClosePayload(1006, long_reason);
  ASSERT_EQ(encoded.size(), 2u + 122u);
  EXPECT_EQ(static_cast<uint16_t>((encoded[0] << 8) | encoded[1]), 1000u);

  std::vector<WsDecodedMessage> out;

  // IO-17: Default decoder rejects masked server frames.
  {
    WsFrameDecoder d;
    const uint8_t masked[] = {0x82, 0x80, 1, 2, 3, 4};
    EXPECT_FALSE(d.feed(masked, &out));
    EXPECT_EQ(d.error().code, IoErrorCode::kProtocolError);
  }

  // IO-18: Reject non-minimal 16-bit (< 126) and 64-bit (<= 0xFFFF) lengths.
  {
    WsFrameDecoder d;
    const uint8_t bad16[] = {0x82, 126, 0x00, 125};
    EXPECT_FALSE(d.feed(bad16, &out));
    EXPECT_EQ(d.error().code, IoErrorCode::kProtocolError);
  }
  {
    WsFrameDecoder d;
    const uint8_t bad64[] = {0x82, 127, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
    EXPECT_FALSE(d.feed(bad64, &out));
    EXPECT_EQ(d.error().code, IoErrorCode::kProtocolError);
  }

  // IO-19: Reject invalid UTF-8 in unfragmented text, fragmented text, and close.
  {
    WsFrameDecoder d;
    const uint8_t bad_text[] = {0x81, 0x02, 0xC3, 0x28};
    EXPECT_FALSE(d.feed(bad_text, &out));
    EXPECT_EQ(d.error().code, IoErrorCode::kProtocolError);
  }
  {
    WsFrameDecoder d;
    const uint8_t frag1[] = {0x01, 0x01, 0xC3};
    const uint8_t frag2[] = {0x80, 0x01, 0x28};
    ASSERT_TRUE(d.feed(frag1, &out));
    EXPECT_FALSE(d.feed(frag2, &out));
    EXPECT_EQ(d.error().code, IoErrorCode::kProtocolError);
  }
  {
    WsFrameDecoder d;
    const uint8_t bad_close_utf8[] = {0x88, 0x04, 0x03, 0xE8, 0xFF, 0xFE};
    EXPECT_FALSE(d.feed(bad_close_utf8, &out));
    EXPECT_EQ(d.error().code, IoErrorCode::kProtocolError);
  }

  // IO-20: Reject disallowed close codes on the wire.
  {
    WsFrameDecoder d;
    const uint8_t bad_close_code[] = {0x88, 0x02, 0x03, 0xEE};  // 1006
    EXPECT_FALSE(d.feed(bad_close_code, &out));
    EXPECT_EQ(d.error().code, IoErrorCode::kProtocolError);
  }
}

TEST(MockEventLoopSecurityTest, CancelTimerUpdatesMapsBeforeClosureDestruction) {
  MockEventLoop loop;
  bool dtor_saw_zero = false;

  struct Guard {
    MockEventLoop* loop;
    bool* observed;
    ~Guard() { *observed = (loop->pending_timers() == 0); }
  };

  auto guard = std::make_shared<Guard>(Guard{&loop, &dtor_saw_zero});
  const TimerId id = loop.schedule_after(10, [g = std::move(guard)]() {
    (void)g;
  });
  EXPECT_EQ(loop.pending_timers(), 1u);
  loop.cancel_timer(id);
  EXPECT_TRUE(dtor_saw_zero);
  EXPECT_EQ(loop.pending_timers(), 0u);
}

// ============================================================================
// Pair 3 Security Regression Tests (Native Loop, HTTP, WebSocket, SSRF, Async DNS)
// ============================================================================

TEST(NativeEventLoopSecurityTest, CancelTimerAndUnwatchUpdateStateBeforeDtorAndStopPreservesPosts) {
  // IO-25: cancel_timer updates maps before destroying closure.
  {
    NativeEventLoop loop;
    EXPECT_EQ(loop.active_socket_count(), 0u);  // wake_fd excluded
    bool dtor_saw_zero = false;
    struct Guard {
      NativeEventLoop* loop;
      bool* observed;
      ~Guard() { *observed = (loop->pending_timers() == 0); }
    };
    auto g = std::make_shared<Guard>(Guard{&loop, &dtor_saw_zero});
    const TimerId id = loop.schedule_after(100, [g = std::move(g)]() {
      (void)g;
    });
    EXPECT_EQ(loop.pending_timers(), 1u);
    loop.cancel_timer(id);
    EXPECT_TRUE(dtor_saw_zero);
    EXPECT_EQ(loop.pending_timers(), 0u);
  }

  // IO-25: unwatch_socket updates watchers_ before destroying callback closure.
  {
    NativeEventLoop loop;
    LoopbackListener listener;
    ASSERT_TRUE(listener.start());
    bool dtor_saw_zero = false;
    struct Guard {
      NativeEventLoop* loop;
      bool* observed;
      ~Guard() { *observed = (loop->active_socket_count() == 0); }
    };
    auto g = std::make_shared<Guard>(Guard{&loop, &dtor_saw_zero});
    const SocketFd fd = static_cast<SocketFd>(listener.fd);
    loop.watch_socket(fd, kPollRead, [g = std::move(g)](uint32_t) {
      (void)g;
    });
    EXPECT_EQ(loop.active_socket_count(), 1u);
    loop.unwatch_socket(fd);
    EXPECT_TRUE(dtor_saw_zero);
    EXPECT_EQ(loop.active_socket_count(), 0u);
  }

  // IO-26: stop() mid-batch preserves remaining queued posts in FIFO order.
  {
    NativeEventLoop loop;
    std::vector<std::string> ran;
    loop.post([&]() {
      ran.push_back("A");
      loop.post([&]() { ran.push_back("C"); });
      loop.stop();
    });
    loop.post([&]() {
      ran.push_back("B");
      loop.stop();
    });

    loop.run();
    ASSERT_EQ(ran.size(), 1u);
    EXPECT_EQ(ran[0], "A");

    loop.run();
    ASSERT_EQ(ran.size(), 2u);
    EXPECT_EQ(ran[1], "B");

    loop.post([&]() { loop.stop(); });
    loop.run();
    ASSERT_EQ(ran.size(), 3u);
    EXPECT_EQ(ran[2], "C");
  }
}

TEST(NativeClientSecurityTest, SsrfBlockingOnHttpAndWsAndAsyncDnsLocalhost) {
  NativeEventLoop loop;
  NativeHttpClient http(&loop);
  NativeWebSocketClient ws(&loop);

  // Per-request block_private_ips blocks 127.0.0.1, [::1], and localhost.
  for (const std::string& url : {
           "http://127.0.0.1:9/test",
           "http://[::1]:9/test",
           "http://localhost:9/test",
           "http://sub.localhost:9/test",
       }) {
    HttpRequest req;
    req.url = url;
    req.block_private_ips = true;
    HttpResponse got;
    bool done = false;
    http.send(std::move(req), [&](HttpResponse r) {
      got = std::move(r);
      done = true;
      loop.stop();
    });
    loop.run();
    ASSERT_TRUE(done) << "url=" << url;
    EXPECT_EQ(got.error.code, IoErrorCode::kConnectFailed) << "url=" << url;
  }

  // Client-level set_block_private_ips(true) applies even if req flag is false.
  http.set_block_private_ips(true);
  {
    HttpRequest req;
    req.url = "http://127.0.0.1:9/test";
    req.block_private_ips = false;
    HttpResponse got;
    bool done = false;
    http.send(std::move(req), [&](HttpResponse r) {
      got = std::move(r);
      done = true;
      loop.stop();
    });
    loop.run();
    ASSERT_TRUE(done);
    EXPECT_EQ(got.error.code, IoErrorCode::kConnectFailed);
  }
  http.set_block_private_ips(false);

  // WebSocket per-request and client-level SSRF blocking.
  {
    WsConnectOptions opts;
    opts.url = "ws://127.0.0.1:9/relay";
    opts.block_private_ips = true;
    bool errored = false;
    WsCallbacks cbs;
    cbs.on_error = [&](std::string_view) {
      errored = true;
      loop.stop();
    };
    auto conn = ws.connect(std::move(opts), std::move(cbs));
    loop.run();
    EXPECT_TRUE(errored);
  }
  ws.set_block_private_ips(true);
  {
    WsConnectOptions opts;
    opts.url = "ws://localhost:9/relay";
    opts.block_private_ips = false;
    bool errored = false;
    WsCallbacks cbs;
    cbs.on_error = [&](std::string_view) {
      errored = true;
      loop.stop();
    };
    auto conn = ws.connect(std::move(opts), std::move(cbs));
    loop.run();
    EXPECT_TRUE(errored);
  }
  ws.set_block_private_ips(false);

  // IO-28: Async DNS resolution of "localhost" wakes poll_once even with zero
  // watched sockets and completes an HTTP GET cleanly when blocking is off.
  {
    LoopbackListener server;
    ASSERT_TRUE(server.start());
    std::thread srv([&]() {
      TestRawSocket peer = ::accept(server.fd, nullptr, nullptr);
      if (peer == kBadRawSocket) return;
      char req_buf[512];
      (void)::recv(peer, req_buf, sizeof(req_buf), 0);
      const std::string resp =
          "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
      (void)::send(peer, resp.data(), static_cast<int>(resp.size()), 0);
      CloseRawSocket(peer);
    });

    HttpRequest req;
    req.url = "http://localhost:" + std::to_string(server.port) + "/dns";
    req.timeout_ms = 5000;
    HttpResponse got;
    bool done = false;
    http.send(std::move(req), [&](HttpResponse r) {
      got = std::move(r);
      done = true;
      loop.stop();
    });
    loop.run();
    srv.join();
    ASSERT_TRUE(done);
    EXPECT_TRUE(got.ok()) << got.error.message;
    EXPECT_EQ(std::string(got.body.begin(), got.body.end()), "ok");
    EXPECT_EQ(loop.active_socket_count(), 0u);
  }
}

TEST(NativeClientSecurityTest, HttpRejectsGetBodyAnd101AndConsumes100Continue) {
  NativeEventLoop loop;
  NativeHttpClient http(&loop);

  // IO-8/IO-9: Reject GET with body, HEAD with body, and Transfer-Encoding.
  {
    HttpRequest req;
    req.method = HttpMethod::kGet;
    req.url = "http://127.0.0.1:9/x";
    req.body = {'a'};
    HttpResponse got;
    bool done = false;
    http.send(std::move(req), [&](HttpResponse r) {
      got = std::move(r);
      done = true;
      loop.stop();
    });
    loop.run();
    ASSERT_TRUE(done);
    EXPECT_EQ(got.error.code, IoErrorCode::kProtocolError);
  }

  // IO-10: Consume 100 Continue interim block and return final 200 OK.
  {
    LoopbackListener server;
    ASSERT_TRUE(server.start());
    std::thread srv([&]() {
      TestRawSocket peer = ::accept(server.fd, nullptr, nullptr);
      if (peer == kBadRawSocket) return;
      char req_buf[512];
      (void)::recv(peer, req_buf, sizeof(req_buf), 0);
      const std::string resp =
          "HTTP/1.1 100 Continue\r\n\r\n"
          "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\npong";
      (void)::send(peer, resp.data(), static_cast<int>(resp.size()), 0);
      CloseRawSocket(peer);
    });

    HttpRequest req;
    req.url = "http://127.0.0.1:" + std::to_string(server.port) + "/100";
    HttpResponse got;
    bool done = false;
    http.send(std::move(req), [&](HttpResponse r) {
      got = std::move(r);
      done = true;
      loop.stop();
    });
    loop.run();
    srv.join();
    ASSERT_TRUE(done);
    EXPECT_TRUE(got.ok()) << got.error.message;
    EXPECT_EQ(got.status_code, 200);
    EXPECT_EQ(std::string(got.body.begin(), got.body.end()), "pong");
  }

  // IO-10 / CROSS-41: Reject unsolicited HTTP 101 on plain HTTP request.
  {
    LoopbackListener server;
    ASSERT_TRUE(server.start());
    std::thread srv([&]() {
      TestRawSocket peer = ::accept(server.fd, nullptr, nullptr);
      if (peer == kBadRawSocket) return;
      char req_buf[512];
      (void)::recv(peer, req_buf, sizeof(req_buf), 0);
      const std::string resp =
          "HTTP/1.1 101 Switching Protocols\r\n"
          "Upgrade: websocket\r\n"
          "Connection: Upgrade\r\n\r\n";
      (void)::send(peer, resp.data(), static_cast<int>(resp.size()), 0);
      CloseRawSocket(peer);
    });

    HttpRequest req;
    req.url = "http://127.0.0.1:" + std::to_string(server.port) + "/101";
    HttpResponse got;
    bool done = false;
    http.send(std::move(req), [&](HttpResponse r) {
      got = std::move(r);
      done = true;
      loop.stop();
    });
    loop.run();
    srv.join();
    ASSERT_TRUE(done);
    EXPECT_EQ(got.error.code, IoErrorCode::kProtocolError);
  }
}

TEST(NativeClientSecurityTest, WsHandshakeHeaderValidationAndGracefulCloseAndRaii) {
  NativeEventLoop loop;
  NativeWebSocketClient ws(&loop);

  auto parse_ws_key = [](std::string_view req) -> std::string {
    const std::string_view needle = "Sec-WebSocket-Key: ";
    const size_t pos = req.find(needle);
    if (pos == std::string_view::npos) return {};
    const size_t start = pos + needle.size();
    const size_t end = req.find("\r\n", start);
    return std::string(req.substr(start, end - start));
  };

  // IO-15: Reject forbidden extra headers, duplicate Authorization, conflicting
  // Authorization + auth_token, and duplicate subprotocols.
  auto expect_ws_err = [&](WsConnectOptions opts) {
    bool errored = false;
    WsCallbacks cbs;
    cbs.on_error = [&](std::string_view) {
      errored = true;
      loop.stop();
    };
    auto conn = ws.connect(std::move(opts), std::move(cbs));
    loop.run();
    EXPECT_TRUE(errored);
  };

  {
    WsConnectOptions opts;
    opts.url = "ws://127.0.0.1:9/relay";
    opts.extra_headers.push_back({"Host", "evil.example"});
    expect_ws_err(std::move(opts));
  }
  {
    WsConnectOptions opts;
    opts.url = "ws://127.0.0.1:9/relay";
    opts.extra_headers.push_back({"Sec-WebSocket-Extensions", "permessage-deflate"});
    expect_ws_err(std::move(opts));
  }
  {
    WsConnectOptions opts;
    opts.url = "ws://127.0.0.1:9/relay";
    opts.auth_token = "tok1";
    opts.extra_headers.push_back({"Authorization", "Bearer tok2"});
    expect_ws_err(std::move(opts));
  }
  {
    WsConnectOptions opts;
    opts.url = "ws://127.0.0.1:9/relay";
    opts.extra_headers.push_back({"Authorization", "Bearer tok1"});
    opts.extra_headers.push_back({"Authorization", "Bearer tok2"});
    expect_ws_err(std::move(opts));
  }
  {
    WsConnectOptions opts;
    opts.url = "ws://127.0.0.1:9/relay";
    opts.subprotocols = {"iroh-relay-v3", "iroh-relay-v3"};
    expect_ws_err(std::move(opts));
  }

  // IO-16: Reject Sec-WebSocket-Extensions, duplicate Accept, bad Upgrade, and
  // non-zero Content-Length on 101 response.
  for (const std::string& extra_resp_hdr : {
           "Sec-WebSocket-Extensions: permessage-deflate\r\n",
           "Upgrade: h2c\r\n",
           "Content-Length: 5\r\n",
           "Transfer-Encoding: chunked\r\n",
       }) {
    LoopbackListener server;
    ASSERT_TRUE(server.start());
    std::thread srv([&]() {
      TestRawSocket peer = ::accept(server.fd, nullptr, nullptr);
      if (peer == kBadRawSocket) return;
      char req_buf[1024]{};
      const int n = ::recv(peer, req_buf, sizeof(req_buf) - 1, 0);
      if (n > 0) {
        const std::string key = parse_ws_key(std::string_view(req_buf, n));
        const std::string accept = ComputeWebSocketAccept(key);
        const std::string resp =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + accept + "\r\n" +
            extra_resp_hdr + "\r\n";
        (void)::send(peer, resp.data(), static_cast<int>(resp.size()), 0);
      }
      CloseRawSocket(peer);
    });

    WsConnectOptions opts;
    opts.url = "ws://127.0.0.1:" + std::to_string(server.port) + "/relay";
    bool opened = false;
    bool errored = false;
    WsCallbacks cbs;
    cbs.on_open = [&](std::string_view) { opened = true; };
    cbs.on_error = [&](std::string_view) {
      errored = true;
      loop.stop();
    };
    auto conn = ws.connect(std::move(opts), std::move(cbs));
    loop.run();
    srv.join();
    EXPECT_FALSE(opened) << extra_resp_hdr;
    EXPECT_TRUE(errored) << extra_resp_hdr;
  }

  // IO-15 (single Authorization in extra_headers when auth_token empty),
  // IO-16 (multi-line Connection), D9 (max_message_size == 0 -> 1 MiB),
  // IO-21 (close() sets is_open() == false immediately and sends Close frame),
  // IO-22 (dropping handle releases socket with zero leak).
  {
    LoopbackListener server;
    ASSERT_TRUE(server.start());
    bool server_saw_auth = false;
    bool server_saw_close_frame = false;
    std::thread srv([&]() {
      TestRawSocket peer = ::accept(server.fd, nullptr, nullptr);
      if (peer == kBadRawSocket) return;
      char req_buf[1024]{};
      const int n = ::recv(peer, req_buf, sizeof(req_buf) - 1, 0);
      if (n > 0) {
        const std::string_view req_sv(req_buf, static_cast<size_t>(n));
        server_saw_auth =
            req_sv.find("Authorization: Bearer relay-auth\r\n") !=
            std::string_view::npos;
        const std::string key = parse_ws_key(req_sv);
        const std::string accept = ComputeWebSocketAccept(key);
        const std::string resp =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: keep-alive\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
        (void)::send(peer, resp.data(), static_cast<int>(resp.size()), 0);
        // Send a small unmasked binary frame (tests D9 max_message_size == 0).
        const uint8_t bin[] = {0x82, 0x03, 'a', 'b', 'c'};
        (void)::send(peer, reinterpret_cast<const char*>(bin), sizeof(bin), 0);

        // Wait for client's masked Close frame (opcode 0x88).
        uint8_t cbuf[64]{};
        const int cn = ::recv(peer, reinterpret_cast<char*>(cbuf), sizeof(cbuf), 0);
        if (cn >= 2 && (cbuf[0] & 0x0F) == 0x08) {
          server_saw_close_frame = true;
        }
      }
      CloseRawSocket(peer);
    });

    WsConnectOptions opts;
    opts.url = "ws://127.0.0.1:" + std::to_string(server.port) + "/relay";
    opts.extra_headers.push_back({"Authorization", "Bearer relay-auth"});
    opts.max_message_size = 0;  // D9: defaults to 1 MiB

    std::shared_ptr<WebSocketConnection> conn;
    std::string received;
    WsCallbacks cbs;
    cbs.on_binary = [&](std::span<const uint8_t> data) {
      received.assign(reinterpret_cast<const char*>(data.data()), data.size());
      ASSERT_TRUE(conn != nullptr);
      EXPECT_TRUE(conn->is_open());
      conn->close(1000, "done");
      EXPECT_FALSE(conn->is_open());
      conn.reset();
      loop.stop();
    };
    cbs.on_error = [&](std::string_view err) {
      ADD_FAILURE() << "Unexpected WS error: " << err;
      loop.stop();
    };
    conn = ws.connect(std::move(opts), std::move(cbs));
    loop.run();
    srv.join();

    EXPECT_TRUE(server_saw_auth);
    EXPECT_EQ(received, "abc");
    EXPECT_TRUE(server_saw_close_frame);
    EXPECT_EQ(loop.active_socket_count(), 0u);
  }

  // IO-22: Dropping an open WebSocketConnection handle without calling close()
  // automatically sends a Close frame and releases the socket (no cycle leak).
  {
    LoopbackListener server;
    ASSERT_TRUE(server.start());
    bool server_saw_close_on_drop = false;
    std::thread srv([&]() {
      TestRawSocket peer = ::accept(server.fd, nullptr, nullptr);
      if (peer == kBadRawSocket) return;
      char req_buf[1024]{};
      const int n = ::recv(peer, req_buf, sizeof(req_buf) - 1, 0);
      if (n > 0) {
        const std::string key = parse_ws_key(std::string_view(req_buf, n));
        const std::string accept = ComputeWebSocketAccept(key);
        const std::string resp =
            "HTTP/1.1 101 Switching Protocols\r\n"
            "Upgrade: websocket\r\n"
            "Connection: Upgrade\r\n"
            "Sec-WebSocket-Accept: " + accept + "\r\n\r\n";
        (void)::send(peer, resp.data(), static_cast<int>(resp.size()), 0);
        uint8_t cbuf[64]{};
        const int cn =
            ::recv(peer, reinterpret_cast<char*>(cbuf), sizeof(cbuf), 0);
        if (cn >= 2 && (cbuf[0] & 0x0F) == 0x08) {
          server_saw_close_on_drop = true;
        }
      }
      CloseRawSocket(peer);
    });

    std::shared_ptr<WebSocketConnection> conn;
    WsConnectOptions opts;
    opts.url = "ws://127.0.0.1:" + std::to_string(server.port) + "/relay";
    WsCallbacks cbs;
    cbs.on_open = [&](std::string_view) {
      // Drop handle directly without calling conn->close().
      conn.reset();
      loop.stop();
    };
    conn = ws.connect(std::move(opts), std::move(cbs));
    loop.run();
    srv.join();
    EXPECT_TRUE(server_saw_close_on_drop);
    EXPECT_EQ(loop.active_socket_count(), 0u);
  }
}

TEST(NativeClientSecurityTest, OutlivingLoopAndClientTeardownAreUafFree) {
  // IO-22 & IO-23: Destroying NativeEventLoop before clients/handles must not
  // UAF when handles/clients are subsequently used or destroyed.
  LoopbackListener server;
  ASSERT_TRUE(server.start());
  std::thread srv([&]() {
    TestRawSocket p1 = ::accept(server.fd, nullptr, nullptr);
    TestRawSocket p2 = ::accept(server.fd, nullptr, nullptr);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CloseRawSocket(p1);
    CloseRawSocket(p2);
  });

  std::unique_ptr<NativeEventLoop> loop = std::make_unique<NativeEventLoop>();
  NativeHttpClient http(loop.get());
  NativeWebSocketClient ws(loop.get());

  HttpRequest req;
  req.url = "http://127.0.0.1:" + std::to_string(server.port) + "/hang";
  req.timeout_ms = 5000;
  RequestHandle http_handle = http.send(std::move(req), [](HttpResponse) {});

  WsConnectOptions ws_opts;
  ws_opts.url = "ws://127.0.0.1:" + std::to_string(server.port) + "/hang";
  ws_opts.timeout_ms = 5000;
  std::shared_ptr<WebSocketConnection> ws_conn =
      ws.connect(std::move(ws_opts), WsCallbacks{});

  loop->poll_once(10);

  // Destroy the event loop while HTTP request & WS connection are active!
  loop.reset();

  // Exercising handles & clients after loop destruction must fail cleanly with
  // zero UAF.
  http_handle.cancel();
  EXPECT_FALSE(ws_conn->is_open());
  EXPECT_FALSE(ws_conn->send_binary({}));
  ws_conn->close(1000, "after-loop");
  ws_conn.reset();

  bool post_destroy_http_called = false;
  HttpRequest req2;
  req2.url = "http://127.0.0.1:9/dead";
  http.send(std::move(req2), [&](HttpResponse r) {
    post_destroy_http_called = (r.error.code == IoErrorCode::kClosed);
  });
  EXPECT_TRUE(post_destroy_http_called);

  bool post_destroy_ws_err = false;
  WsConnectOptions ws_opts2;
  ws_opts2.url = "ws://127.0.0.1:9/dead";
  WsCallbacks cbs2;
  cbs2.on_error = [&](std::string_view) { post_destroy_ws_err = true; };
  auto dead_ws = ws.connect(std::move(ws_opts2), std::move(cbs2));
  EXPECT_TRUE(post_destroy_ws_err);
  EXPECT_FALSE(dead_ws->is_open());

  srv.join();
}

TEST(NativeClientSecurityTest, ClientDestructorAbortsOwnedActiveOps) {
  // IO-22: Destroying NativeHttpClient / NativeWebSocketClient aborts active
  // operations owned by that client and cleans up sockets immediately.
  NativeEventLoop loop;
  LoopbackListener server;
  ASSERT_TRUE(server.start());
  std::thread srv([&]() {
    TestRawSocket p1 = ::accept(server.fd, nullptr, nullptr);
    TestRawSocket p2 = ::accept(server.fd, nullptr, nullptr);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CloseRawSocket(p1);
    CloseRawSocket(p2);
  });

  bool http_cb_called = false;
  bool ws_cb_called = false;
  std::shared_ptr<WebSocketConnection> leaked_ws;
  {
    NativeHttpClient http(&loop);
    NativeWebSocketClient ws(&loop);

    HttpRequest req;
    req.url = "http://127.0.0.1:" + std::to_string(server.port) + "/slow";
    req.timeout_ms = 5000;
    (void)http.send(std::move(req), [&](HttpResponse) { http_cb_called = true; });

    WsConnectOptions opts;
    opts.url = "ws://127.0.0.1:" + std::to_string(server.port) + "/slow";
    opts.timeout_ms = 5000;
    WsCallbacks cbs;
    cbs.on_error = [&](std::string_view) { ws_cb_called = true; };
    cbs.on_close = [&](uint16_t, std::string_view) { ws_cb_called = true; };
    leaked_ws = ws.connect(std::move(opts), std::move(cbs));

    loop.poll_once(10);
    EXPECT_GT(loop.active_socket_count(), 0u);
  }
  // Clients destroyed -> active sockets cleaned up and callbacks suppressed.
  EXPECT_EQ(loop.active_socket_count(), 0u);
  loop.poll_once(10);
  EXPECT_FALSE(http_cb_called);
  EXPECT_FALSE(ws_cb_called);
  leaked_ws.reset();
  srv.join();
}

}  // namespace
}  // namespace iroh::io
