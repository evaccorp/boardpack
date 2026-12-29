#include <gtest/gtest.h>

#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "iroh/io/native.hpp"

namespace iroh::io {
namespace {

TEST(LiveN0IoSmokeTest, NativeHttpGetStagingRelayPing) {
  NativeEventLoop loop;
  NativeHttpClient http(&loop);

  bool done = false;
  HttpResponse result;

  HttpRequest req;
  req.method = HttpMethod::kGet;
  req.url = "https://use1-1.staging-relay.n0.iroh.link./ping";
  req.timeout_ms = 10'000;

  http.send(std::move(req), [&](HttpResponse resp) {
    result = std::move(resp);
    done = true;
    loop.stop();
  });

  loop.schedule_after(12'000, [&]() { loop.stop(); });
  loop.run();

  ASSERT_TRUE(done) << "HTTP /ping request did not finish before timeout";
  ASSERT_TRUE(result.error.ok())
      << "HTTP error (" << static_cast<int>(result.error.code)
      << "): " << result.error.message;
  EXPECT_EQ(result.status_code, 200);
  std::cout << "[live-http] GET use1-1.staging-relay.n0.iroh.link./ping -> HTTP "
            << result.status_code << "\n";
}

TEST(LiveN0IoSmokeTest, NativeWebSocketConnectsAndReceivesServerChallenge) {
  NativeEventLoop loop;
  NativeWebSocketClient ws_client(&loop);

  bool opened = false;
  std::string selected_proto;
  std::vector<uint8_t> first_binary;
  std::string error_msg;
  bool closed = false;

  WsConnectOptions opts;
  opts.url = "wss://use1-1.staging-relay.n0.iroh.link./relay";
  opts.subprotocols = {"iroh-relay-v3", "iroh-relay-v2", "iroh-relay-v1"};
  opts.timeout_ms = 10'000;

  std::shared_ptr<WebSocketConnection> conn;
  WsCallbacks cbs;
  cbs.on_open = [&](std::string_view proto) {
    opened = true;
    selected_proto = std::string(proto);
  };
  cbs.on_binary = [&](std::span<const uint8_t> payload) {
    if (first_binary.empty()) {
      first_binary.assign(payload.begin(), payload.end());
      if (conn) conn->close(1000, "smoke done");
      loop.stop();
    }
  };
  cbs.on_error = [&](std::string_view err) {
    error_msg = std::string(err);
    loop.stop();
  };
  cbs.on_close = [&](uint16_t /*code*/, std::string_view /*reason*/) {
    closed = true;
    loop.stop();
  };

  conn = ws_client.connect(std::move(opts), std::move(cbs));
  loop.schedule_after(12'000, [&]() { loop.stop(); });
  loop.run();

  EXPECT_TRUE(error_msg.empty()) << "WS error: " << error_msg;
  ASSERT_TRUE(opened) << "WebSocket did not open (closed=" << closed << ")";
  EXPECT_EQ(selected_proto, "iroh-relay-v3");
  // FrameType::ServerChallenge = 0x00 followed by 16-byte random challenge.
  ASSERT_EQ(first_binary.size(), 17u);
  EXPECT_EQ(first_binary[0], 0x00);

  std::cout << "[live-ws] wss://use1-1.staging-relay.n0.iroh.link./relay "
            << "subprotocol=" << selected_proto
            << " first_frame_len=" << first_binary.size()
            << " tag=0x0" << std::hex << static_cast<int>(first_binary[0])
            << std::dec << "\n";
}

}  // namespace
}  // namespace iroh::io
