#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <string>
#include <vector>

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

}  // namespace
}  // namespace iroh::io
