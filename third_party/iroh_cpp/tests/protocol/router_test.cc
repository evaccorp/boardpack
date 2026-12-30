#include "iroh/iroh.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace iroh::protocol {
namespace {

using base::EndpointAddr;
using base::EndpointId;
using base::RelayUrl;
using base::SecretKey;
using endpoint::BeforeConnectOutcome;
using endpoint::ConnectError;
using endpoint::ConnectErrorKind;
using endpoint::ConnectOptions;
using endpoint::Connection;
using endpoint::Endpoint;
using endpoint::EndpointHooks;
using endpoint::Incoming;
using endpoint::Preset;
using endpoint::RecvStream;
using endpoint::RelayMode;
using endpoint::SendStream;

constexpr std::string_view kEchoAlpn = "/iroh/echo/1";

SecretKey make_key(uint8_t fill) {
    std::array<uint8_t, 32> seed{};
    seed.fill(fill);
    return SecretKey::from_bytes(seed);
}

std::vector<uint8_t> to_bytes(std::string_view s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}

std::string to_str(std::span<const uint8_t> bytes) {
    return std::string(bytes.begin(), bytes.end());
}

/// Self-contained in-memory HTTP + WebSocket mock relay fabric for router relay tests.
class ProtocolTestNetwork {
public:
    explicit ProtocolTestNetwork(io::MockEventLoop& loop)
        : loop_(loop), http_(loop), ws_(loop) {}

    void add_relay(const RelayUrl& url) {
        http_.add_ping_ok(url);
        ws_.add_relay(url);
    }

    io::HttpClient& http() { return http_; }
    io::WebSocketClient& ws() { return ws_; }

    /// Advances the deterministic mock clock until `pred()` is true or `max_ms` elapses.
    bool drive_until(const std::function<bool()>& pred, int64_t max_ms = 5000) {
        loop_.drain_ready();
        if (pred()) {
            return true;
        }
        int64_t elapsed = 0;
        while (elapsed < max_ms) {
            constexpr int64_t kStep = 5;
            loop_.advance_ms(kStep);
            elapsed += kStep;
            if (pred()) {
                return true;
            }
        }
        return pred();
    }

private:
    class MockHttpClient final : public io::HttpClient {
    public:
        explicit MockHttpClient(io::MockEventLoop& loop) : loop_(loop) {}

        void add_ping_ok(const RelayUrl& url) {
            auto ping = relay::relay_ping_url(url);
            if (ping.is_ok()) {
                ping_urls_.insert(ping.value());
            }
        }

        io::RequestHandle send(io::HttpRequest req,
                               std::function<void(io::HttpResponse)> callback) override {
            auto state = std::make_shared<io::RequestHandle::State>();
            const bool ok = ping_urls_.count(req.url) > 0;
            loop_.post([state, ok, cb = std::move(callback)]() mutable {
                if (state->cancelled.load()) {
                    return;
                }
                io::HttpResponse resp{};
                if (ok) {
                    resp.status_code = 200;
                    resp.error = io::IoError::Ok();
                } else {
                    resp.status_code = 404;
                    resp.error = io::IoError::Make(io::IoErrorCode::kConnectFailed, "not found");
                }
                if (cb) {
                    cb(std::move(resp));
                }
            });
            return io::RequestHandle(std::move(state));
        }

    private:
        io::MockEventLoop& loop_;
        std::set<std::string> ping_urls_;
    };

    class MockWsClient final : public io::WebSocketClient {
    public:
        explicit MockWsClient(io::MockEventLoop& loop) : loop_(loop) {}

        void add_relay(const RelayUrl& url) {
            auto srv = std::make_shared<RelaySrv>();
            srv->relay_urls = relay::RelayUrls::create(std::span<const RelayUrl>(&url, 1)).value();
            auto ws_url = relay::relay_ws_url(url).value();
            relays_[ws_url] = std::move(srv);
        }

        std::shared_ptr<io::WebSocketConnection> connect(io::WsConnectOptions options,
                                                         io::WsCallbacks callbacks) override {
            auto conn = std::make_shared<Conn>(loop_, std::move(callbacks));
            const size_t q = options.url.find('?');
            const std::string base = options.url.substr(0, q);
            auto it = relays_.find(base);
            if (it == relays_.end()) {
                loop_.post([conn]() { conn->fail("undialable relay"); });
                return conn;
            }
            conn->server = it->second;
            loop_.post([conn]() { conn->open(); });
            return conn;
        }

    private:
        struct Conn;
        struct RelaySrv {
            std::optional<relay::RelayUrls> relay_urls;
            relay::KeyCache key_cache{128};
            std::map<EndpointId, std::weak_ptr<Conn>> peers;
        };

        struct Conn final : public io::WebSocketConnection,
                            public std::enable_shared_from_this<Conn> {
            Conn(io::MockEventLoop& l, io::WsCallbacks cbs) : loop(l), callbacks(std::move(cbs)) {}

            void open() {
                if (closed || !server) return;
                is_open_flag = true;
                hs.emplace(server->relay_urls);
                auto cb = callbacks.on_open;
                if (cb) cb("iroh-relay-v3");
                if (closed) return;
                auto start = hs->start();
                if (start.is_ok() && start.value().outgoing_frame.has_value()) {
                    deliver(*start.value().outgoing_frame);
                }
            }

            void fail(std::string msg) {
                if (closed) return;
                closed = true;
                is_open_flag = false;
                auto cb = callbacks.on_error;
                callbacks = {};
                if (cb) cb(msg);
            }

            void deliver(std::vector<uint8_t> data) {
                std::weak_ptr<Conn> weak = weak_from_this();
                loop.post([weak, bytes = std::move(data)]() {
                    auto self = weak.lock();
                    if (!self || self->closed || !self->is_open_flag) return;
                    auto cb = self->callbacks.on_binary;
                    if (cb) cb(bytes);
                });
            }

            bool send_binary(std::span<const uint8_t> data) override {
                if (closed || !is_open_flag || !server) return false;
                std::vector<uint8_t> copy(data.begin(), data.end());
                std::weak_ptr<Conn> weak = weak_from_this();
                loop.post([weak, bytes = std::move(copy)]() {
                    if (auto self = weak.lock()) {
                        self->on_client_bytes(bytes);
                    }
                });
                return true;
            }

            void close(uint16_t, std::string_view) override {
                if (closed) return;
                closed = true;
                is_open_flag = false;
                if (server && peer_id.has_value()) {
                    auto it = server->peers.find(*peer_id);
                    if (it != server->peers.end() && it->second.lock().get() == this) {
                        server->peers.erase(it);
                    }
                }
                callbacks = {};
            }

            bool is_open() const override { return is_open_flag && !closed; }

            void on_client_bytes(std::span<const uint8_t> bytes) {
                if (closed || !is_open_flag || !server) return;
                if (!authed) {
                    std::optional<std::vector<uint8_t>> denial;
                    auto res = hs->on_client_frame(bytes, denial);
                    if (res.is_err()) {
                        if (denial.has_value()) deliver(*denial);
                        return;
                    }
                    auto authz = hs->authorize(relay::AccessDecision::allow_access());
                    if (authz.is_ok()) {
                        authed = true;
                        peer_id = res.value().client_key;
                        server->peers[*peer_id] = weak_from_this();
                        deliver(authz.value().outgoing_frame);
                    }
                    return;
                }
                auto frame_res = relay::ClientToRelayFrame::decode(bytes, server->key_cache);
                if (frame_res.is_err()) {
                    close(1002, "bad frame");
                    return;
                }
                const auto& f = frame_res.value();
                if (const auto* ping = std::get_if<relay::ClientToRelayFrame::PingMsg>(&f.body)) {
                    deliver(relay::RelayToClientFrame::make_pong(ping->payload).encode());
                } else if (const auto* dg =
                               std::get_if<relay::ClientToRelayFrame::DatagramsMsg>(&f.body)) {
                    auto it = server->peers.find(dg->dst_endpoint_id);
                    if (it != server->peers.end()) {
                        if (auto dst = it->second.lock(); dst && dst->is_open()) {
                            dst->deliver(
                                relay::RelayToClientFrame::make_datagrams(*peer_id, dg->datagrams)
                                    .encode());
                        }
                    }
                }
            }

            io::MockEventLoop& loop;
            io::WsCallbacks callbacks;
            std::shared_ptr<RelaySrv> server;
            std::optional<relay::ServerHandshake> hs;
            std::optional<EndpointId> peer_id;
            bool is_open_flag = false;
            bool closed = false;
            bool authed = false;
        };

        io::MockEventLoop& loop_;
        std::map<std::string, std::shared_ptr<RelaySrv>> relays_;
    };

    io::MockEventLoop& loop_;
    MockHttpClient http_;
    MockWsClient ws_;
};

/// Standard Echo ProtocolHandler (matching `struct Echo` in `iroh/src/protocol.rs`).
class EchoHandler final : public ProtocolHandler {
public:
    void accept(Connection connection) override {
        connection.accept_bi(
            [connection](Result<std::pair<SendStream, RecvStream>, quic::StreamError> bi) mutable {
                if (bi.is_err()) {
                    return;
                }
                auto [send, recv] = std::move(bi.value());
                recv.read_to_end(
                    65536,
                    [connection, send = std::move(send)](
                        Result<std::vector<uint8_t>, quic::StreamError> data) mutable {
                        if (data.is_err()) {
                            return;
                        }
                        send.write_all(
                            std::move(data.value()),
                            [connection, send](Result<void, quic::StreamError> w) mutable {
                                if (w.is_ok()) {
                                    (void)send.finish();
                                }
                            });
                    });
            });
    }
};

struct DirectPair {
    net::TestNetwork network;
    Router router;
    Endpoint client;
    EndpointAddr server_addr;
};

std::unique_ptr<DirectPair> make_direct_pair(io::MockEventLoop& loop,
                                             ProtocolTestNetwork& net_io,
                                             uint8_t key_base,
                                             IncomingFilter filter = nullptr) {
    auto pair = std::make_unique<DirectPair>();
    const SecretKey k1 = make_key(key_base);
    const SecretKey k2 = make_key(static_cast<uint8_t>(key_base + 1));
    auto t1 = pair->network.create_transport(k1.public_key()).value();
    auto t2 = pair->network.create_transport(k2.public_key()).value();

    auto e1 = Endpoint::builder(Preset::Minimal)
                  .secret_key(k1)
                  .add_custom_transport(std::move(t1))
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();
    auto builder = Router::builder(e1).accept(kEchoAlpn, std::make_shared<EchoHandler>());
    if (filter) {
        builder.incoming_filter(std::move(filter));
    }
    pair->router = builder.spawn();
    pair->server_addr = pair->router.endpoint().addr();

    pair->client = Endpoint::builder(Preset::Minimal)
                       .secret_key(k2)
                       .add_custom_transport(std::move(t2))
                       .bind(loop, net_io.http(), net_io.ws())
                       .value();
    return pair;
}

struct RelayPair {
    Router router;
    Endpoint client;
    EndpointAddr server_addr;
};

RelayPair make_relay_pair(io::MockEventLoop& loop,
                          ProtocolTestNetwork& net_io,
                          const RelayUrl& relay_url,
                          uint8_t key_base,
                          IncomingFilter filter = nullptr) {
    net_io.add_relay(relay_url);
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    auto e1 = Endpoint::builder(Preset::Minimal)
                  .secret_key(make_key(key_base))
                  .relay_mode(RelayMode::custom(relay_map))
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();
    auto builder = Router::builder(e1).accept(kEchoAlpn, std::make_shared<EchoHandler>());
    if (filter) {
        builder.incoming_filter(std::move(filter));
    }
    Router router = builder.spawn();

    bool s_online = false;
    e1.online([&]() { s_online = true; });
    EXPECT_TRUE(net_io.drive_until([&]() { return s_online; }));

    auto e2 = Endpoint::builder(Preset::Minimal)
                  .secret_key(make_key(static_cast<uint8_t>(key_base + 1)))
                  .relay_mode(RelayMode::custom(relay_map))
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();
    bool c_online = false;
    e2.online([&]() { c_online = true; });
    EXPECT_TRUE(net_io.drive_until([&]() { return c_online; }));

    EndpointAddr addr(e1.id());
    addr.with_relay_url(relay_url);
    return RelayPair{std::move(router), std::move(e2), std::move(addr)};
}

// -----------------------------------------------------------------------------
// All 12 upstream iroh/src/protocol.rs tests + multi-ALPN & umbrella checks
// -----------------------------------------------------------------------------

TEST(RouterTest, TestShutdown) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);

    auto ep = Endpoint::builder(Preset::Minimal)
                  .secret_key(make_key(1))
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();
    Router router = Router::builder(ep).spawn();

    EXPECT_FALSE(router.is_shutdown());
    EXPECT_FALSE(ep.is_closed());

    bool done = false;
    router.shutdown([&]() { done = true; });
    ASSERT_TRUE(net_io.drive_until([&]() { return done; }));

    EXPECT_TRUE(router.is_shutdown());
    EXPECT_TRUE(ep.is_closed());

    // Calling shutdown a second time is idempotent.
    bool done2 = false;
    router.shutdown([&]() { done2 = true; });
    EXPECT_TRUE(done2);
}

TEST(RouterTest, TestLimiterHook) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    net::TestNetwork test_net;

    const SecretKey k1 = make_key(2);
    const SecretKey k2 = make_key(3);
    auto e1 = Endpoint::builder(Preset::Minimal)
                  .secret_key(k1)
                  .add_custom_transport(test_net.create_transport(k1.public_key()).value())
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();
    Router r1 = Router::builder(e1).accept(kEchoAlpn, std::make_shared<EchoHandler>()).spawn();

    class LimitHook final : public EndpointHooks {
    public:
        BeforeConnectOutcome before_connect(const EndpointAddr&,
                                            std::span<const uint8_t> alpn) override {
            EXPECT_EQ(to_str(alpn), kEchoAlpn);
            return BeforeConnectOutcome::Reject;
        }
    };

    auto e2 = Endpoint::builder(Preset::Minimal)
                  .secret_key(k2)
                  .add_custom_transport(test_net.create_transport(k2.public_key()).value())
                  .hooks(std::make_shared<LimitHook>())
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();

    std::optional<Result<Connection, ConnectError>> res;
    e2.connect(r1.endpoint().addr(), kEchoAlpn,
               [&](Result<Connection, ConnectError> r) { res = std::move(r); });
    ASSERT_TRUE(net_io.drive_until([&]() { return res.has_value(); }));
    ASSERT_TRUE(res->is_err());
    EXPECT_EQ(res->error().kind, ConnectErrorKind::HookRejected);

    bool shut_done = false;
    r1.shutdown([&]() { shut_done = true; });
    e2.close();
    ASSERT_TRUE(net_io.drive_until([&]() { return shut_done; }));
}

TEST(RouterTest, TestAcceptingRemoteAddr) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    net::TestNetwork test_net;

    const SecretKey k1 = make_key(4);
    const SecretKey k2 = make_key(5);
    auto t1 = test_net.create_transport(k1.public_key()).value();
    auto t2 = test_net.create_transport(k2.public_key()).value();
    const auto client_custom_addr = t2->local_addr();

    auto e1 = Endpoint::builder(Preset::Minimal)
                  .secret_key(k1)
                  .add_custom_transport(std::move(t1))
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();
    auto e2 = Endpoint::builder(Preset::Minimal)
                  .secret_key(k2)
                  .add_custom_transport(std::move(t2))
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();

    std::optional<base::TransportAddr> incoming_remote;
    std::optional<base::TransportAddr> accepted_remote;
    bool handler_called = false;

    auto handler = make_protocol_handler(
        [&](Connection conn) {
            handler_called = true;
            const auto paths = conn.paths();
            ASSERT_FALSE(paths.empty());
            accepted_remote = paths[0].transport_addr;
        },
        nullptr,
        [&](Incoming inc, std::function<void(Result<Connection, ConnectError>)> cb) {
            incoming_remote = inc.remote_addr();
            inc.accept(std::move(cb));
        });

    Router router = Router::builder(e1).accept(kEchoAlpn, std::move(handler)).spawn();

    bool client_ok = false;
    e2.connect(router.endpoint().addr(), kEchoAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok()) << r.error().message;
        client_ok = true;
    });

    ASSERT_TRUE(net_io.drive_until([&]() { return handler_called && client_ok; }));
    ASSERT_TRUE(incoming_remote.has_value());
    EXPECT_TRUE(incoming_remote->is_custom());
    EXPECT_EQ(incoming_remote->as_custom(), client_custom_addr);
    ASSERT_TRUE(accepted_remote.has_value());
    EXPECT_EQ(*incoming_remote, *accepted_remote);

    router.shutdown();
    e2.close();
    loop.drain_ready();
}

TEST(RouterTest, AddrRetry) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    auto pair = make_direct_pair(loop, net_io, 10, [](const quic::IncomingInitialInfo& info) {
        return info.remote_addr_validated ? IncomingFilterOutcome::Accept
                                          : IncomingFilterOutcome::Retry;
    });

    std::optional<Result<Connection, ConnectError>> res;
    pair->client.connect(pair->server_addr, kEchoAlpn,
                         [&](Result<Connection, ConnectError> r) { res = std::move(r); });
    ASSERT_TRUE(net_io.drive_until([&]() { return res.has_value(); }));
    EXPECT_TRUE(res->is_ok()) << res->error().message;

    pair->router.shutdown();
    pair->client.close();
    loop.drain_ready();
}

TEST(RouterTest, AddrReject) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    auto pair = make_direct_pair(loop, net_io, 12, [](const quic::IncomingInitialInfo&) {
        return IncomingFilterOutcome::Reject;
    });

    std::optional<Result<Connection, ConnectError>> res;
    pair->client.connect(pair->server_addr, kEchoAlpn,
                         [&](Result<Connection, ConnectError> r) { res = std::move(r); });
    ASSERT_TRUE(net_io.drive_until([&]() { return res.has_value(); }));
    EXPECT_TRUE(res->is_err());

    pair->router.shutdown();
    pair->client.close();
    loop.drain_ready();
}

TEST(RouterTest, AddrIgnore) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    auto pair = make_direct_pair(loop, net_io, 14, [](const quic::IncomingInitialInfo&) {
        return IncomingFilterOutcome::Ignore;
    });

    bool completed = false;
    pair->client.connect(pair->server_addr, kEchoAlpn,
                         [&](Result<Connection, ConnectError>) { completed = true; });
    // No response at all for 500ms -> stays pending (timed out in Rust test).
    EXPECT_FALSE(net_io.drive_until([&]() { return completed; }, /*max_ms=*/500));

    pair->router.shutdown();
    pair->client.close();
    loop.drain_ready();
}

TEST(RouterTest, AddrRetryThenValidated) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    bool saw_unvalidated = false;
    bool saw_validated = false;

    auto pair = make_direct_pair(loop, net_io, 16, [&](const quic::IncomingInitialInfo& info) {
        if (info.remote_addr_validated) {
            saw_validated = true;
            return IncomingFilterOutcome::Accept;
        }
        saw_unvalidated = true;
        return IncomingFilterOutcome::Retry;
    });

    std::string echoed;
    pair->client.connect(pair->server_addr, kEchoAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok()) << r.error().message;
        auto conn = r.value();
        auto [send, recv] = conn.open_bi().value();
        send.write_all("validated-direct",
                       [&, conn, send, recv](Result<void, quic::StreamError> w) mutable {
                           ASSERT_TRUE(w.is_ok());
                           ASSERT_TRUE(send.finish().is_ok());
                           recv.read_to_end(1024, [&](Result<std::vector<uint8_t>, quic::StreamError> d) {
                               ASSERT_TRUE(d.is_ok());
                               echoed = to_str(d.value());
                           });
                       });
    });

    ASSERT_TRUE(net_io.drive_until([&]() { return !echoed.empty(); }));
    EXPECT_EQ(echoed, "validated-direct");
    EXPECT_TRUE(saw_unvalidated);
    EXPECT_TRUE(saw_validated);

    pair->router.shutdown();
    pair->client.close();
    loop.drain_ready();
}

TEST(RouterTest, RelayReject) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    const auto relay_url = RelayUrl::parse("https://relay-rej.example.test/").value();
    auto pair = make_relay_pair(loop, net_io, relay_url, 20, [](const quic::IncomingInitialInfo&) {
        return IncomingFilterOutcome::Reject;
    });

    std::optional<Result<Connection, ConnectError>> res;
    pair.client.connect(pair.server_addr, kEchoAlpn,
                        [&](Result<Connection, ConnectError> r) { res = std::move(r); });
    ASSERT_TRUE(net_io.drive_until([&]() { return res.has_value(); }));
    EXPECT_TRUE(res->is_err());

    pair.router.shutdown();
    pair.client.close();
    loop.drain_ready();
}

TEST(RouterTest, RelayIgnore) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    const auto relay_url = RelayUrl::parse("https://relay-ign.example.test/").value();
    auto pair = make_relay_pair(loop, net_io, relay_url, 22, [](const quic::IncomingInitialInfo&) {
        return IncomingFilterOutcome::Ignore;
    });

    bool completed = false;
    pair.client.connect(pair.server_addr, kEchoAlpn,
                        [&](Result<Connection, ConnectError>) { completed = true; });
    EXPECT_FALSE(net_io.drive_until([&]() { return completed; }, /*max_ms=*/500));

    pair.router.shutdown();
    pair.client.close();
    loop.drain_ready();
}

TEST(RouterTest, RelayRetryThenValidated) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    const auto relay_url = RelayUrl::parse("https://relay-retry.example.test/").value();
    bool saw_unvalidated = false;
    bool saw_validated = false;

    auto pair = make_relay_pair(loop, net_io, relay_url, 24,
                                [&](const quic::IncomingInitialInfo& info) {
                                    if (info.remote_addr_validated) {
                                        saw_validated = true;
                                        return IncomingFilterOutcome::Accept;
                                    }
                                    saw_unvalidated = true;
                                    return IncomingFilterOutcome::Retry;
                                });

    std::string echoed;
    pair.client.connect(pair.server_addr, kEchoAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok()) << r.error().message;
        auto conn = r.value();
        auto [send, recv] = conn.open_bi().value();
        send.write_all("validated-relay",
                       [&, conn, send, recv](Result<void, quic::StreamError> w) mutable {
                           ASSERT_TRUE(w.is_ok());
                           ASSERT_TRUE(send.finish().is_ok());
                           recv.read_to_end(1024, [&](Result<std::vector<uint8_t>, quic::StreamError> d) {
                               ASSERT_TRUE(d.is_ok());
                               echoed = to_str(d.value());
                           });
                       });
    });

    ASSERT_TRUE(net_io.drive_until([&]() { return !echoed.empty(); }));
    EXPECT_EQ(echoed, "validated-relay");
    EXPECT_TRUE(saw_unvalidated);
    EXPECT_TRUE(saw_validated);

    pair.router.shutdown();
    pair.client.close();
    loop.drain_ready();
}

TEST(RouterTest, TestGracefulShutdown) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    net::TestNetwork test_net;

    class GracefulProtocol final : public ProtocolHandler {
    public:
        explicit GracefulProtocol(io::MockEventLoop& l) : loop_(l) {}

        void accept(Connection connection) override {
            connections_.push_back(std::move(connection));
        }

        void shutdown(std::function<void()> on_done) override {
            loop_.schedule_after(100, [this, cb = std::move(on_done)]() mutable {
                auto conns = std::move(connections_);
                connections_.clear();
                for (auto& conn : conns) {
                    conn.close(42, "shutdown");
                }
                if (cb) cb();
            });
        }

    private:
        io::MockEventLoop& loop_;
        std::vector<Connection> connections_;
    };

    constexpr std::string_view kTestAlpn = "/iroh/test/1";
    auto handler = std::make_shared<GracefulProtocol>(loop);

    const SecretKey k1 = make_key(30);
    const SecretKey k2 = make_key(31);
    auto ep1 = Endpoint::builder(Preset::Minimal)
                   .secret_key(k1)
                   .add_custom_transport(test_net.create_transport(k1.public_key()).value())
                   .bind(loop, net_io.http(), net_io.ws())
                   .value();
    Router router = Router::builder(ep1).accept(kTestAlpn, handler).spawn();

    auto ep2 = Endpoint::builder(Preset::Minimal)
                   .secret_key(k2)
                   .add_custom_transport(test_net.create_transport(k2.public_key()).value())
                   .bind(loop, net_io.http(), net_io.ws())
                   .value();

    std::optional<Connection> client_conn;
    ep2.connect(router.endpoint().addr(), kTestAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok()) << r.error().message;
        client_conn = r.value();
    });
    ASSERT_TRUE(net_io.drive_until([&]() { return client_conn.has_value(); }));

    std::optional<quic::CloseReason> closed_reason;
    client_conn->on_closed([&](const quic::CloseReason& reason) { closed_reason = reason; });

    bool router_done = false;
    router.shutdown([&]() { router_done = true; });
    ASSERT_TRUE(net_io.drive_until([&]() { return router_done && closed_reason.has_value(); }));

    EXPECT_EQ(closed_reason->kind, quic::CloseKind::Application);
    EXPECT_EQ(closed_reason->error_code, 42u);
    EXPECT_EQ(closed_reason->reason, "shutdown");

    ep2.close();
    loop.drain_ready();
}

TEST(RouterTest, ProtocolNegotiation) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    net::TestNetwork test_net;

    constexpr std::string_view kAlpn1 = "myproto/1";
    constexpr std::string_view kAlpn2 = "myproto/2";

    int h1_count = 0;
    int h2_count = 0;

    const SecretKey k1 = make_key(40);
    const SecretKey k2 = make_key(41);
    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(k1)
                      .add_custom_transport(test_net.create_transport(k1.public_key()).value())
                      .bind(loop, net_io.http(), net_io.ws())
                      .value();
    // Server preference order: kAlpn2 registered BEFORE kAlpn1.
    Router router = Router::builder(server)
                        .accept(kAlpn2, [&](Connection) { ++h2_count; })
                        .accept(kAlpn1, [&](Connection) { ++h1_count; })
                        .spawn();
    const auto server_addr = router.endpoint().addr();

    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(k2)
                      .add_custom_transport(test_net.create_transport(k2.public_key()).value())
                      .bind(loop, net_io.http(), net_io.ws())
                      .value();

    // Client offers [kAlpn1, kAlpn2] -> server preference chooses kAlpn2.
    std::optional<std::string> neg1;
    client.connect_with_opts(
        server_addr, to_bytes(kAlpn1),
        ConnectOptions{}.with_additional_alpns({to_bytes(kAlpn2)}),
        [&](Result<Connection, ConnectError> r) {
            ASSERT_TRUE(r.is_ok()) << r.error().message;
            neg1 = to_str(r.value().alpn());
        });
    ASSERT_TRUE(net_io.drive_until([&]() { return neg1.has_value() && h2_count == 1; }));
    EXPECT_EQ(*neg1, kAlpn2);

    // Client offers [kAlpn2, kAlpn1] -> still negotiates kAlpn2.
    std::optional<std::string> neg2;
    client.connect_with_opts(
        server_addr, to_bytes(kAlpn2),
        ConnectOptions{}.with_additional_alpns({to_bytes(kAlpn1)}),
        [&](Result<Connection, ConnectError> r) {
            ASSERT_TRUE(r.is_ok()) << r.error().message;
            neg2 = to_str(r.value().alpn());
        });
    ASSERT_TRUE(net_io.drive_until([&]() { return neg2.has_value() && h2_count == 2; }));
    EXPECT_EQ(*neg2, kAlpn2);
    EXPECT_EQ(h1_count, 0);

    router.shutdown();
    client.close();
    loop.drain_ready();
}

TEST(RouterTest, MultiAlpnDispatchUnknownAlpnRefusalAndOnConnecting) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    net::TestNetwork test_net;

    constexpr std::string_view kRevAlpn = "/iroh/rev/1";
    constexpr std::string_view kDenyAlpn = "/iroh/deny/1";

    auto rev_handler = make_protocol_handler([](Connection conn) {
        conn.accept_bi([conn](Result<std::pair<SendStream, RecvStream>, quic::StreamError> bi) mutable {
            if (bi.is_err()) return;
            auto [send, recv] = std::move(bi.value());
            recv.read_to_end(1024, [conn, send = std::move(send)](
                                       Result<std::vector<uint8_t>, quic::StreamError> d) mutable {
                if (d.is_err()) return;
                auto bytes = std::move(d.value());
                std::reverse(bytes.begin(), bytes.end());
                send.write_all(std::move(bytes), [conn, send](Result<void, quic::StreamError> w) mutable {
                    if (w.is_ok()) (void)send.finish();
                });
            });
        });
    });

    bool deny_accept_called = false;
    auto deny_handler = make_protocol_handler(
        [&](Connection) { deny_accept_called = true; },
        nullptr,
        [](Incoming inc, std::function<void(Result<Connection, ConnectError>)> cb) {
            inc.refuse(99, "denied by on_connecting");
            cb(Result<Connection, ConnectError>::err(ConnectError{
                ConnectErrorKind::ConnectionFailed, "denied", std::nullopt}));
        });

    const SecretKey k1 = make_key(50);
    const SecretKey k2 = make_key(51);
    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(k1)
                      .add_custom_transport(test_net.create_transport(k1.public_key()).value())
                      .bind(loop, net_io.http(), net_io.ws())
                      .value();
    Router router = Router::builder(server)
                        .accept(kEchoAlpn, std::make_shared<EchoHandler>())
                        .accept(kRevAlpn, rev_handler)
                        .accept(kDenyAlpn, deny_handler)
                        .spawn();
    const auto server_addr = router.endpoint().addr();

    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(k2)
                      .add_custom_transport(test_net.create_transport(k2.public_key()).value())
                      .bind(loop, net_io.http(), net_io.ws())
                      .value();

    // 1. Echo ALPN.
    std::string echo_out;
    client.connect(server_addr, kEchoAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok());
        auto conn = r.value();
        auto [send, recv] = conn.open_bi().value();
        send.write_all("hello", [&, conn, send, recv](Result<void, quic::StreamError>) mutable {
            (void)send.finish();
            recv.read_to_end(64, [&](Result<std::vector<uint8_t>, quic::StreamError> d) {
                ASSERT_TRUE(d.is_ok());
                echo_out = to_str(d.value());
            });
        });
    });

    // 2. Reverse ALPN.
    std::string rev_out;
    client.connect(server_addr, kRevAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok());
        auto conn = r.value();
        auto [send, recv] = conn.open_bi().value();
        send.write_all("abcdef", [&, conn, send, recv](Result<void, quic::StreamError>) mutable {
            (void)send.finish();
            recv.read_to_end(64, [&](Result<std::vector<uint8_t>, quic::StreamError> d) {
                ASSERT_TRUE(d.is_ok());
                rev_out = to_str(d.value());
            });
        });
    });

    ASSERT_TRUE(net_io.drive_until([&]() { return !echo_out.empty() && !rev_out.empty(); }));
    EXPECT_EQ(echo_out, "hello");
    EXPECT_EQ(rev_out, "fedcba");

    // 3. Unknown ALPN refused cleanly by TLS ALPN negotiation.
    std::optional<Result<Connection, ConnectError>> unknown_res;
    client.connect(server_addr, "/iroh/unknown/99",
                   [&](Result<Connection, ConnectError> r) { unknown_res = std::move(r); });
    ASSERT_TRUE(net_io.drive_until([&]() { return unknown_res.has_value(); }));
    EXPECT_TRUE(unknown_res->is_err());

    // 4. Handler on_connecting refusal closes connection with code 99 and skips accept().
    std::optional<quic::CloseReason> deny_reason;
    client.connect(server_addr, kDenyAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok());
        auto conn = r.value();
        conn.on_closed([&](const quic::CloseReason& reason) { deny_reason = reason; });
    });
    ASSERT_TRUE(net_io.drive_until([&]() { return deny_reason.has_value(); }));
    EXPECT_EQ(deny_reason->kind, quic::CloseKind::Application);
    EXPECT_EQ(deny_reason->error_code, 99u);
    EXPECT_EQ(deny_reason->reason, "denied by on_connecting");
    EXPECT_FALSE(deny_accept_called);

    // 5. Handler on_connecting returning Err without calling refuse() still closes connection.
    {
        constexpr std::string_view kErrOnlyAlpn = "/iroh/err-only/1";
        auto e_srv = Endpoint::builder(Preset::Minimal)
                         .secret_key(make_key(52))
                         .add_custom_transport(test_net.create_transport(make_key(52).public_key()).value())
                         .bind(loop, net_io.http(), net_io.ws())
                         .value();
        bool err_accept_called = false;
        auto err_handler = make_protocol_handler(
            [&](Connection) { err_accept_called = true; },
            nullptr,
            [](Incoming, std::function<void(Result<Connection, ConnectError>)> cb) {
                cb(Result<Connection, ConnectError>::err(ConnectError{
                    ConnectErrorKind::HookRejected, "rejected without refuse", std::nullopt}));
            });
        Router r_err = Router::builder(e_srv).accept(kErrOnlyAlpn, std::move(err_handler)).spawn();

        std::optional<quic::CloseReason> err_closed;
        client.connect(r_err.endpoint().addr(), kErrOnlyAlpn,
                       [&](Result<Connection, ConnectError> r) {
                           ASSERT_TRUE(r.is_ok());
                           r.value().on_closed(
                               [&](const quic::CloseReason& reason) { err_closed = reason; });
                       });
        ASSERT_TRUE(net_io.drive_until([&]() { return err_closed.has_value(); }));
        EXPECT_EQ(err_closed->kind, quic::CloseKind::Application);
        EXPECT_FALSE(err_accept_called);
        r_err.shutdown();
    }

    router.shutdown();
    client.close();
    loop.drain_ready();
}

// Regression test for RT-1: oversized ALPN (>255B) surfaces init_error, fails closed, and clears
// any pre-existing stale ALPNs on the Endpoint.
TEST(RouterTest, OversizedAlpnFailsClosedAndClearsStaleAlpns) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    net::TestNetwork test_net;

    const SecretKey k1 = make_key(60);
    const SecretKey k2 = make_key(61);
    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(k1)
                      .alpns({to_bytes(kEchoAlpn)})
                      .add_custom_transport(test_net.create_transport(k1.public_key()).value())
                      .bind(loop, net_io.http(), net_io.ws())
                      .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(k2)
                      .add_custom_transport(test_net.create_transport(k2.public_key()).value())
                      .bind(loop, net_io.http(), net_io.ws())
                      .value();

    const std::string oversized_alpn(256, 'a');
    bool echo_called = false;
    Router router = Router::builder(server)
                        .accept(kEchoAlpn, [&](Connection) { echo_called = true; })
                        .accept(oversized_alpn, [&](Connection) {})
                        .spawn();

    EXPECT_TRUE(router.init_error().has_value());
    EXPECT_TRUE(router.is_shutdown());

    // Pre-existing kEchoAlpn must NOT accept connections after Router failed closed.
    bool completed = false;
    client.connect(server.addr(), kEchoAlpn,
                   [&](Result<Connection, ConnectError>) { completed = true; });
    EXPECT_FALSE(net_io.drive_until([&]() { return completed; }, /*max_ms=*/300));
    EXPECT_FALSE(echo_called);

    server.close();
    client.close();
    loop.drain_ready();
}

// Regression test for RT-1: max_pending_handshakes rejects excess concurrent handshakes and
// recovers once pending slots drain.
TEST(RouterTest, MaxPendingHandshakesBoundsConcurrency) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    net::TestNetwork test_net;

    const SecretKey k_srv = make_key(62);
    const SecretKey k_c1 = make_key(63);
    const SecretKey k_c2 = make_key(64);
    const SecretKey k_c3 = make_key(65);

    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_srv)
                      .add_custom_transport(test_net.create_transport(k_srv.public_key()).value())
                      .bind(loop, net_io.http(), net_io.ws())
                      .value();
    auto c1 = Endpoint::builder(Preset::Minimal)
                  .secret_key(k_c1)
                  .add_custom_transport(test_net.create_transport(k_c1.public_key()).value())
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();
    auto c2 = Endpoint::builder(Preset::Minimal)
                  .secret_key(k_c2)
                  .add_custom_transport(test_net.create_transport(k_c2.public_key()).value())
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();
    auto c3 = Endpoint::builder(Preset::Minimal)
                  .secret_key(k_c3)
                  .add_custom_transport(test_net.create_transport(k_c3.public_key()).value())
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();

    // Hold the first connection inside on_connecting to occupy the single pending slot.
    std::function<void()> release_first;
    int accepted_count = 0;
    auto gated_handler = make_protocol_handler(
        [&](Connection) { ++accepted_count; },
        nullptr,
        [&](Incoming inc, std::function<void(Result<Connection, ConnectError>)> cb) {
            if (!release_first) {
                release_first = [inc = std::move(inc), cb = std::move(cb)]() mutable {
                    inc.accept(std::move(cb));
                };
                return;
            }
            inc.accept(std::move(cb));
        });

    Router router = Router::builder(server)
                        .accept(kEchoAlpn, std::move(gated_handler))
                        .max_pending_handshakes(1)
                        .spawn();
    ASSERT_FALSE(router.init_error().has_value());

    bool c1_connected = false;
    c1.connect(server.addr(), kEchoAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok()) << r.error().message;
        c1_connected = true;
    });
    ASSERT_TRUE(net_io.drive_until([&]() { return c1_connected && static_cast<bool>(release_first); }));
    EXPECT_EQ(accepted_count, 0);

    // While c1 occupies the pending slot, c2 must be rejected.
    std::optional<Result<Connection, ConnectError>> c2_res;
    c2.connect(server.addr(), kEchoAlpn,
               [&](Result<Connection, ConnectError> r) { c2_res = std::move(r); });
    ASSERT_TRUE(net_io.drive_until([&]() { return c2_res.has_value(); }));
    EXPECT_TRUE(c2_res->is_err());

    // Release c1 -> slot frees up -> c3 succeeds.
    release_first();
    ASSERT_TRUE(net_io.drive_until([&]() { return accepted_count == 1; }));

    std::optional<Result<Connection, ConnectError>> c3_res;
    c3.connect(server.addr(), kEchoAlpn,
               [&](Result<Connection, ConnectError> r) { c3_res = std::move(r); });
    ASSERT_TRUE(net_io.drive_until([&]() { return c3_res.has_value() && accepted_count == 2; }));
    EXPECT_TRUE(c3_res->is_ok());

    router.shutdown();
    c1.close();
    c2.close();
    c3.close();
    loop.drain_ready();
}

// Regression test for RT-1: even when no user incoming_filter is configured, Router::shutdown()
// immediately blocks new QUIC Initials during async ProtocolHandler::shutdown().
TEST(RouterTest, ShutdownBlocksNewInitialsWithoutUserFilter) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    net::TestNetwork test_net;

    class SlowShutdownHandler final : public ProtocolHandler {
    public:
        explicit SlowShutdownHandler(io::MockEventLoop& l) : loop_(l) {}

        void accept(Connection) override { ++accepted_count; }

        void shutdown(std::function<void()> on_done) override {
            loop_.schedule_after(400, [cb = std::move(on_done)]() mutable {
                if (cb) cb();
            });
        }

        int accepted_count = 0;

    private:
        io::MockEventLoop& loop_;
    };

    const SecretKey k_srv = make_key(66);
    const SecretKey k_c1 = make_key(67);
    const SecretKey k_c2 = make_key(68);
    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_srv)
                      .add_custom_transport(test_net.create_transport(k_srv.public_key()).value())
                      .bind(loop, net_io.http(), net_io.ws())
                      .value();
    auto c1 = Endpoint::builder(Preset::Minimal)
                  .secret_key(k_c1)
                  .add_custom_transport(test_net.create_transport(k_c1.public_key()).value())
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();
    auto c2 = Endpoint::builder(Preset::Minimal)
                  .secret_key(k_c2)
                  .add_custom_transport(test_net.create_transport(k_c2.public_key()).value())
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();

    auto handler = std::make_shared<SlowShutdownHandler>(loop);
    Router router = Router::builder(server).accept(kEchoAlpn, handler).spawn();

    bool shut_done = false;
    router.shutdown([&]() { shut_done = true; });
    EXPECT_TRUE(router.is_shutdown());
    EXPECT_FALSE(server.is_closed());

    // Two new clients attempting to connect during the 400ms async handler shutdown must both
    // fail to complete handshake (Initial packets ignored immediately).
    bool c1_ok = false;
    bool c2_ok = false;
    c1.connect(server.addr(), kEchoAlpn, [&](Result<Connection, ConnectError> r) {
        if (r.is_ok()) c1_ok = true;
    });
    c2.connect(server.addr(), kEchoAlpn, [&](Result<Connection, ConnectError> r) {
        if (r.is_ok()) c2_ok = true;
    });

    ASSERT_TRUE(net_io.drive_until([&]() { return shut_done; }, /*max_ms=*/1500));
    EXPECT_FALSE(c1_ok);
    EXPECT_FALSE(c2_ok);
    EXPECT_EQ(handler->accepted_count, 0);
    EXPECT_EQ(server.metrics().connections_accepted, 0u);

    c1.close();
    c2.close();
    loop.drain_ready();
}

// ASTRA63-QUIC-1 & ASTRA63-EP-1: >65535-byte aggregate ALPN wire list fails closed AND
// Router::shutdown(on_done) still closes the Endpoint and fires on_done after init_error.
TEST(RouterTest, OversizedAlpnWireListFailsClosedAndShutdownCompletes) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    net::TestNetwork test_net;

    const SecretKey k_srv = make_key(70);
    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_srv)
                      .add_custom_transport(test_net.create_transport(k_srv.public_key()).value())
                      .bind(loop, net_io.http(), net_io.ws())
                      .value();

    RouterBuilder builder(server);
    // 258 distinct 255-byte ALPNs => 258 * 256 = 66048 > 65535 wire bytes.
    for (int i = 0; i < 258; ++i) {
        std::string alpn(255, 'a');
        alpn[0] = static_cast<char>('a' + (i % 26));
        alpn[1] = static_cast<char>('a' + ((i / 26) % 26));
        builder.accept(alpn, [](Connection) {});
    }
    Router router = builder.spawn();
    EXPECT_TRUE(router.init_error().has_value());
    EXPECT_TRUE(router.is_shutdown());

    bool shut_done = false;
    router.shutdown([&]() { shut_done = true; });
    ASSERT_TRUE(net_io.drive_until([&]() { return shut_done; }));
    EXPECT_TRUE(server.is_closed());
    loop.drain_ready();
}

// ASTRA63-EP-11: RouterBuilder::spawn() fails closed on invalid or closed Endpoint.
TEST(RouterTest, SpawnOnClosedAndInvalidEndpointFailsClosed) {
    // 1. Default-constructed invalid endpoint.
    {
        Endpoint invalid;
        Router router = Router::builder(invalid).accept(kEchoAlpn, [](Connection) {}).spawn();
        EXPECT_TRUE(router.init_error().has_value());
        EXPECT_TRUE(router.is_shutdown());
        bool done = false;
        router.shutdown([&]() { done = true; });
        EXPECT_TRUE(done);
    }

    // 2. Closed endpoint.
    {
        io::MockEventLoop loop;
        ProtocolTestNetwork net_io(loop);
        auto ep = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_key(71))
                      .bind(loop, net_io.http(), net_io.ws())
                      .value();
        bool ep_closed = false;
        ep.close([&]() { ep_closed = true; });
        ASSERT_TRUE(net_io.drive_until([&]() { return ep_closed; }));

        Router router = Router::builder(ep).accept(kEchoAlpn, [](Connection) {}).spawn();
        EXPECT_TRUE(router.init_error().has_value());
        EXPECT_TRUE(router.is_shutdown());
        bool done = false;
        router.shutdown([&]() { done = true; });
        ASSERT_TRUE(net_io.drive_until([&]() { return done; }));
    }
}

// VERIFY-EP-2: Single-turn burst of Initials is bounded by max_pending_handshakes via
// Endpoint::pending_incoming_count() in Router's incoming_filter.
TEST(RouterTest, MaxPendingHandshakesCapsSingleTurnBurst) {
    io::MockEventLoop loop;
    ProtocolTestNetwork net_io(loop);
    net::TestNetwork test_net;

    const SecretKey k_srv = make_key(72);
    const SecretKey k_c1 = make_key(73);
    const SecretKey k_c2 = make_key(74);
    const SecretKey k_c3 = make_key(75);
    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_srv)
                      .add_custom_transport(test_net.create_transport(k_srv.public_key()).value())
                      .bind(loop, net_io.http(), net_io.ws())
                      .value();
    auto c1 = Endpoint::builder(Preset::Minimal)
                  .secret_key(k_c1)
                  .add_custom_transport(test_net.create_transport(k_c1.public_key()).value())
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();
    auto c2 = Endpoint::builder(Preset::Minimal)
                  .secret_key(k_c2)
                  .add_custom_transport(test_net.create_transport(k_c2.public_key()).value())
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();
    auto c3 = Endpoint::builder(Preset::Minimal)
                  .secret_key(k_c3)
                  .add_custom_transport(test_net.create_transport(k_c3.public_key()).value())
                  .bind(loop, net_io.http(), net_io.ws())
                  .value();

    int accepted_count = 0;
    auto handler = make_protocol_handler(
        [&](Connection) { ++accepted_count; },
        nullptr,
        [&](Incoming inc, std::function<void(Result<Connection, ConnectError>)> cb) {
            // Keep slot occupied so burst cannot drain during the test.
            (void)inc;
            (void)cb;
        });

    Router router = Router::builder(server)
                        .accept(kEchoAlpn, std::move(handler))
                        .max_pending_handshakes(1)
                        .spawn();
    ASSERT_FALSE(router.init_error().has_value());

    int errs = 0;
    auto on_res = [&](Result<Connection, ConnectError> r) {
        if (r.is_err()) ++errs;
    };
    c1.connect(server.addr(), kEchoAlpn, on_res);
    c2.connect(server.addr(), kEchoAlpn, on_res);
    c3.connect(server.addr(), kEchoAlpn, on_res);

    ASSERT_TRUE(net_io.drive_until([&]() { return errs >= 2; }, /*max_ms=*/1000));
    EXPECT_EQ(server.metrics().connections_accepted, 1u);
    EXPECT_EQ(accepted_count, 0);

    router.shutdown();
    c1.close();
    c2.close();
    c3.close();
    loop.drain_ready();
}

}  // namespace
}  // namespace iroh::protocol
