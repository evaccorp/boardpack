#include <cstdint>
#include <cstdio>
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
                                           "disabled in TestNetwork WASM consumer");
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

int main() {
  // Verify the WASM platform I/O adapter selected by @iroh_cpp//:iroh is linked.
  iroh::io::WasmEventLoop wasm_loop;
  const int64_t t0 = wasm_loop.now_monotonic_us();
  if (t0 < 0) {
    std::fprintf(stderr, "FAIL: negative monotonic clock\n");
    return 1;
  }

  constexpr std::string_view kAlpn = "/subproject-wasm/echo/1";

  iroh::io::MockEventLoop loop;
  NullHttpClient http;
  NullWebSocketClient ws;
  iroh::net::TestNetwork net;

  const auto server_sk = iroh::base::SecretKey::generate();
  const auto client_sk = iroh::base::SecretKey::generate();

  auto server_tr = net.create_transport(server_sk.public_key());
  auto client_tr = net.create_transport(client_sk.public_key());
  if (server_tr.is_err() || client_tr.is_err()) {
    std::fprintf(stderr, "FAIL: create_transport\n");
    return 2;
  }
  auto lookup = net.address_lookup();

  auto server_res =
      iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
          .secret_key(server_sk)
          .relay_mode(iroh::endpoint::RelayMode::disabled())
          .add_custom_transport(server_tr.value())
          .address_lookup(lookup)
          .bind(loop, http, ws);
  auto client_res =
      iroh::endpoint::Endpoint::builder(iroh::endpoint::Preset::Empty)
          .secret_key(client_sk)
          .relay_mode(iroh::endpoint::RelayMode::disabled())
          .add_custom_transport(client_tr.value())
          .address_lookup(lookup)
          .bind(loop, http, ws);
  if (server_res.is_err() || client_res.is_err()) {
    std::fprintf(stderr, "FAIL: Endpoint::bind\n");
    return 3;
  }

  iroh::endpoint::Endpoint server = std::move(server_res.value());
  iroh::endpoint::Endpoint client = std::move(client_res.value());

  bool handler_shutdown = false;
  auto handler = iroh::protocol::make_protocol_handler(
      [](iroh::endpoint::Connection conn) {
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

  if (!drive_until(loop,
                   [&]() { return client_conn.has_value() || !connect_err.empty(); }) ||
      !client_conn.has_value()) {
    std::fprintf(stderr, "FAIL: connect err=%s\n", connect_err.c_str());
    return 4;
  }

  if (client_conn->remote_id() != server.id() ||
      client_conn->tls_version() != "TLSv1.3" ||
      client_conn->negotiated_group() != "X25519MLKEM768" ||
      to_str(client_conn->alpn()) != kAlpn) {
    std::fprintf(stderr, "FAIL: handshake metadata mismatch tls=%s group=%s\n",
                 client_conn->tls_version().c_str(),
                 client_conn->negotiated_group().c_str());
    return 5;
  }

  auto bi = client_conn->open_bi();
  if (bi.is_err()) {
    std::fprintf(stderr, "FAIL: open_bi\n");
    return 6;
  }
  auto [send, recv] = std::move(bi.value());
  const std::string kMsg = "Hello from external subproject WASM consumer!";
  std::optional<std::string> echoed;
  send.write_all(
      kMsg, [send](iroh::Result<void, iroh::quic::StreamError> w) mutable {
        if (w.is_ok()) (void)send.finish();
      });
  recv.read_to_end(
      64 * 1024,
      [&](iroh::Result<std::vector<uint8_t>, iroh::quic::StreamError> r) {
        if (r.is_ok()) echoed = to_str(r.value());
      });
  if (!drive_until(loop, [&]() { return echoed.has_value(); }) ||
      *echoed != kMsg) {
    std::fprintf(stderr, "FAIL: bidi echo\n");
    return 7;
  }

  const std::string kDgram = "subproject-wasm-dgram";
  std::optional<std::string> dgram_echo;
  client_conn->read_datagram(
      [&](iroh::Result<std::vector<uint8_t>, iroh::quic::DatagramError> r) {
        if (r.is_ok()) dgram_echo = to_str(r.value());
      });
  const std::vector<uint8_t> dgram_bytes(kDgram.begin(), kDgram.end());
  if (client_conn->send_datagram(dgram_bytes).is_err() ||
      !drive_until(loop, [&]() { return dgram_echo.has_value(); }) ||
      *dgram_echo != kDgram) {
    std::fprintf(stderr, "FAIL: datagram echo\n");
    return 8;
  }

  client_conn->close(0, "done");
  bool router_done = false;
  bool client_done = false;
  router.shutdown([&]() { router_done = true; });
  client.close([&]() { client_done = true; });
  if (!drive_until(loop, [&]() { return router_done && client_done; }) ||
      !handler_shutdown || !router.is_shutdown()) {
    std::fprintf(stderr, "FAIL: shutdown\n");
    return 9;
  }

  std::printf(
      "[subproject-wasm] PASS tls=%s group=%s alpn=%s bidi=%zuB dgram=%zuB mono_us=%lld\n",
      client_conn->tls_version().c_str(),
      client_conn->negotiated_group().c_str(),
      to_str(client_conn->alpn()).c_str(),
      echoed->size(),
      dgram_echo->size(),
      static_cast<long long>(t0));
  return 0;
}
