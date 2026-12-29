#include <gtest/gtest.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "iroh/iroh.hpp"

namespace {

class NullHttpClient final : public iroh::io::HttpClient {
 public:
  iroh::io::RequestHandle send(
      iroh::io::HttpRequest,
      std::function<void(iroh::io::HttpResponse)> cb) override {
    if (cb) {
      iroh::io::HttpResponse resp;
      resp.error = iroh::io::IoError::Make(iroh::io::IoErrorCode::kConnectFailed,
                                           "disabled in TestNetwork consumer");
      cb(std::move(resp));
    }
    return {};
  }
};

class NullWebSocketClient final : public iroh::io::WebSocketClient {
 public:
  std::shared_ptr<iroh::io::WebSocketConnection> connect(
      iroh::io::WsConnectOptions, iroh::io::WsCallbacks) override {
    return nullptr;
  }
};

bool drive_until(iroh::io::MockEventLoop& loop,
                 const std::function<bool()>& pred,
                 int64_t max_ms = 5000) {
  loop.drain_ready();
  if (pred()) return true;
  for (int64_t elapsed = 0; elapsed < max_ms; elapsed += 5) {
    loop.advance_ms(5);
    if (pred()) return true;
  }
  return pred();
}

std::string to_str(std::span<const uint8_t> b) {
  return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

}  // namespace

TEST(SubprojectConsumerTest, BaseDnsAndNativeIoViaUmbrellaHeader) {
  // 1. iroh::base identity + RelayUrl
  const auto sk = iroh::base::SecretKey::generate();
  const auto pk = sk.public_key();
  EXPECT_EQ(pk.to_string().size(), 64u);
  EXPECT_EQ(pk.to_z32().size(), 52u);

  auto relay_res =
      iroh::base::RelayUrl::parse("https://use1-1.staging-relay.n0.iroh.link.");
  ASSERT_TRUE(relay_res.is_ok());
  EXPECT_EQ(relay_res.value().signature_canonical(),
            "https://use1-1.staging-relay.n0.iroh.link/");

  // 2. iroh::dns EndpointInfo + Pkarr SignedPacket roundtrip
  iroh::dns::EndpointInfo info(pk);
  info.with_relay_url(relay_res.value());
  auto pkt_res = info.to_pkarr_signed_packet(sk, /*ttl=*/30);
  ASSERT_TRUE(pkt_res.is_ok());

  auto decoded_res =
      iroh::dns::EndpointInfo::from_pkarr_signed_packet(pkt_res.value());
  ASSERT_TRUE(decoded_res.is_ok());
  EXPECT_EQ(decoded_res.value().endpoint_id, pk);
  ASSERT_EQ(decoded_res.value().relay_urls().size(), 1u);
  EXPECT_EQ(decoded_res.value().relay_urls()[0], relay_res.value());

  // 3. Verify platform-selected native I/O adapter is linked cleanly via @iroh_cpp//:iroh
  iroh::io::NativeEventLoop native_loop;
  EXPECT_GE(native_loop.now_monotonic_us(), 0);
}

TEST(SubprojectConsumerTest, FullEndpointAndRouterOverTestNetwork) {
  constexpr std::string_view kAlpn = "/subproject/echo/1";

  iroh::io::MockEventLoop loop;
  NullHttpClient http;
  NullWebSocketClient ws;
  iroh::net::TestNetwork net;

  const auto server_sk = iroh::base::SecretKey::generate();
  const auto client_sk = iroh::base::SecretKey::generate();

  auto server_tr = net.create_transport(server_sk.public_key());
  auto client_tr = net.create_transport(client_sk.public_key());
  ASSERT_TRUE(server_tr.is_ok());
  ASSERT_TRUE(client_tr.is_ok());
  auto lookup = net.address_lookup();

  auto server_res =
      iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
          .secret_key(server_sk)
          .relay_mode(iroh::endpoint::RelayMode::disabled())
          .add_custom_transport(server_tr.value())
          .address_lookup(lookup)
          .bind(loop, http, ws);
  ASSERT_TRUE(server_res.is_ok()) << server_res.error().message;

  auto client_res =
      iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
          .secret_key(client_sk)
          .relay_mode(iroh::endpoint::RelayMode::disabled())
          .add_custom_transport(client_tr.value())
          .address_lookup(lookup)
          .bind(loop, http, ws);
  ASSERT_TRUE(client_res.is_ok()) << client_res.error().message;

  iroh::endpoint::Endpoint server = std::move(server_res.value());
  iroh::endpoint::Endpoint client = std::move(client_res.value());

  bool handler_accepted = false;
  bool handler_shutdown = false;

  auto handler = iroh::protocol::make_protocol_handler(
      [&](iroh::endpoint::Connection conn) {
        handler_accepted = true;
        conn.accept_bi(
            [](iroh::Result<std::pair<iroh::endpoint::SendStream,
                                      iroh::endpoint::RecvStream>,
                            iroh::quic::StreamError>
                   bi) {
              if (bi.is_err()) return;
              auto [send, recv] = std::move(bi.value());
              recv.read_to_end(
                  64 * 1024,
                  [send](iroh::Result<std::vector<uint8_t>,
                                      iroh::quic::StreamError>
                             data) mutable {
                    if (data.is_err()) return;
                    send.write_all(
                        std::move(data.value()),
                        [send](iroh::Result<void, iroh::quic::StreamError> w) mutable {
                          if (w.is_ok()) (void)send.finish();
                        });
                  });
            });
        conn.read_datagram(
            [conn](iroh::Result<std::vector<uint8_t>,
                                iroh::quic::DatagramError>
                       dgram) mutable {
              if (dgram.is_err()) return;
              (void)conn.send_datagram(dgram.value());
            });
      },
      [&](std::function<void()> on_done) {
        handler_shutdown = true;
        if (on_done) on_done();
      });

  auto router = iroh::protocol::Router::builder(server)
                    .accept(kAlpn, handler)
                    .spawn();

  // Dial strictly by EndpointId via TestNetwork::address_lookup().
  std::optional<iroh::endpoint::Connection> client_conn;
  std::string connect_err;
  client.connect(
      server.id(), kAlpn,
      [&](iroh::Result<iroh::endpoint::Connection, iroh::endpoint::ConnectError>
              res) {
        if (res.is_err()) {
          connect_err = res.error().message;
        } else {
          client_conn = std::move(res.value());
        }
      });

  ASSERT_TRUE(drive_until(
      loop, [&]() { return client_conn.has_value() || !connect_err.empty(); }))
      << "connect timed out";
  ASSERT_TRUE(connect_err.empty()) << connect_err;
  ASSERT_TRUE(client_conn.has_value());
  ASSERT_TRUE(drive_until(loop, [&]() { return handler_accepted; }));

  EXPECT_EQ(client_conn->remote_id(), server.id());
  EXPECT_EQ(client_conn->tls_version(), "TLSv1.3");
  EXPECT_EQ(client_conn->negotiated_group(), "X25519MLKEM768");
  EXPECT_EQ(to_str(client_conn->alpn()), kAlpn);

  // Bidi stream echo via Router handler.
  auto bi = client_conn->open_bi();
  ASSERT_TRUE(bi.is_ok()) << bi.error().message;
  auto [send, recv] = std::move(bi.value());
  const std::string kMsg = "Hello from external Bazel subproject consumer!";
  std::optional<std::string> echoed;
  send.write_all(
      kMsg, [send](iroh::Result<void, iroh::quic::StreamError> w) mutable {
        ASSERT_TRUE(w.is_ok()) << w.error().message;
        ASSERT_TRUE(send.finish().is_ok());
      });
  recv.read_to_end(
      64 * 1024,
      [&](iroh::Result<std::vector<uint8_t>, iroh::quic::StreamError> r) {
        ASSERT_TRUE(r.is_ok()) << r.error().message;
        echoed = to_str(r.value());
      });
  ASSERT_TRUE(drive_until(loop, [&]() { return echoed.has_value(); }));
  EXPECT_EQ(*echoed, kMsg);

  // RFC 9221 QUIC Datagram roundtrip via Router handler.
  const std::string kDgram = "subproject-quic-datagram";
  std::optional<std::string> dgram_echo;
  client_conn->read_datagram(
      [&](iroh::Result<std::vector<uint8_t>, iroh::quic::DatagramError> r) {
        ASSERT_TRUE(r.is_ok()) << r.error().message;
        dgram_echo = to_str(r.value());
      });
  const std::vector<uint8_t> dgram_bytes(kDgram.begin(), kDgram.end());
  ASSERT_TRUE(client_conn->send_datagram(dgram_bytes).is_ok());
  ASSERT_TRUE(drive_until(loop, [&]() { return dgram_echo.has_value(); }));
  EXPECT_EQ(*dgram_echo, kDgram);

  // Graceful Router + Endpoint teardown.
  client_conn->close(0, "done");
  bool router_done = false;
  bool client_done = false;
  router.shutdown([&]() { router_done = true; });
  client.close([&]() { client_done = true; });
  ASSERT_TRUE(drive_until(loop, [&]() { return router_done && client_done; }));
  EXPECT_TRUE(handler_shutdown);
  EXPECT_TRUE(router.is_shutdown());
}
