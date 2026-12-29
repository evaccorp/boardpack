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
      "Transfer-Encoding: gzip, chunked\r\n"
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

    WsFrameDecoder decoder;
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

}  // namespace
}  // namespace iroh::io
