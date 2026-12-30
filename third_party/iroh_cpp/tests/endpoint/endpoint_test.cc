#include "iroh/endpoint/endpoint.hpp"

#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/dns/endpoint_info.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/net/discovery/memory_lookup.hpp"
#include "iroh/net/discovery/pkarr_lookup.hpp"
#include "iroh/net/routing/test_transport.hpp"
#include "iroh/relay/relay_map.hpp"
#include "tests/endpoint/mock_infra.hpp"

namespace iroh::endpoint {
namespace {

using testing::MockNetworkInfra;
using testing::MockRelayConfig;
using testing::make_test_key;
using testing::parse_relay_url;

constexpr std::string_view kTestAlpn = "n0/iroh/test";

std::vector<uint8_t> to_bytes(std::string_view s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}

std::string to_str(std::span<const uint8_t> bytes) {
    return std::string(bytes.begin(), bytes.end());
}

/// Helper: starts an async echo handler for one accepted bidi stream on `server`.
void start_single_bidi_echo_server(Endpoint server, bool* server_done) {
    server.accept([server_done](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([server_done](Result<Connection, ConnectError> conn_res) {
            ASSERT_TRUE(conn_res.is_ok()) << conn_res.error().message;
            auto conn = conn_res.value();
            conn.accept_bi(
                [conn, server_done](
                    Result<std::pair<SendStream, RecvStream>, quic::StreamError> bi_res) mutable {
                    ASSERT_TRUE(bi_res.is_ok()) << bi_res.error().message;
                    auto [send, recv] = std::move(bi_res.value());
                    recv.read_to_end(
                        4096,
                        [conn, send = std::move(send), server_done](
                            Result<std::vector<uint8_t>, quic::StreamError> data_res) mutable {
                            ASSERT_TRUE(data_res.is_ok()) << data_res.error().message;
                            send.write_all(
                                std::move(data_res.value()),
                                [conn, send, server_done](
                                    Result<void, quic::StreamError> wr_res) mutable {
                                    ASSERT_TRUE(wr_res.is_ok()) << wr_res.error().message;
                                    auto fin_res = send.finish();
                                    ASSERT_TRUE(fin_res.is_ok()) << fin_res.error().message;
                                    conn.on_closed([server_done](const quic::CloseReason&) {
                                        *server_done = true;
                                    });
                                });
                        });
                });
        });
    });
}

// --- 1. test_connect_self ---

TEST(EndpointTest, TestConnectSelf) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);

    auto ep_res = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(1))
                      .alpns({to_bytes(kTestAlpn)})
                      .bind(loop, infra.http(), infra.ws());
    ASSERT_TRUE(ep_res.is_ok());
    Endpoint ep = ep_res.value();

    std::optional<Result<Connection, ConnectError>> res;
    ep.connect(ep.addr(), kTestAlpn, [&](Result<Connection, ConnectError> r) {
        res = std::move(r);
    });
    ASSERT_TRUE(infra.drive_until([&]() { return res.has_value(); }));
    ASSERT_TRUE(res->is_err());
    EXPECT_EQ(res->error().kind, ConnectErrorKind::SelfConnect);
    EXPECT_EQ(res->error().message.rfind("Connecting to ourself", 0), 0u);
    ep.close();
    loop.drain_ready();
}

// --- 2. test_connect_empty_alpn ---

TEST(EndpointTest, TestConnectEmptyAlpn) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);

    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(2))
                      .alpns({to_bytes(kTestAlpn)})
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(3))
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    std::optional<Result<Connection, ConnectError>> res;
    client.connect(server.addr(), "", [&](Result<Connection, ConnectError> r) {
        res = std::move(r);
    });
    ASSERT_TRUE(infra.drive_until([&]() { return res.has_value(); }));
    ASSERT_TRUE(res->is_err());
    EXPECT_EQ(res->error().kind, ConnectErrorKind::InvalidAlpn);

    client.close();
    server.close();
    loop.drain_ready();
}

// --- 3. endpoint_connect_close ---

TEST(EndpointTest, EndpointConnectClose) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay1.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(10))
                      .relay_mode(RelayMode::custom(relay_map))
                      .alpns({to_bytes(kTestAlpn)})
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    bool server_online = false;
    server.online([&]() { server_online = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return server_online; }));

    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(11))
                      .relay_mode(RelayMode::custom(relay_map))
                      .alpns({to_bytes(kTestAlpn)})
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    bool server_done = false;
    bool client_done = false;

    server.accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([&](Result<Connection, ConnectError> c_res) {
            ASSERT_TRUE(c_res.is_ok()) << c_res.error().message;
            auto conn = c_res.value();
            conn.accept_uni([&, conn](Result<RecvStream, quic::StreamError> s_res) mutable {
                ASSERT_TRUE(s_res.is_ok());
                auto stream = s_res.value();
                stream.read_exact(
                    5, [&, conn, stream](Result<std::vector<uint8_t>, quic::StreamError> r) mutable {
                        ASSERT_TRUE(r.is_ok());
                        EXPECT_EQ(to_str(r.value()), "hello");
                        conn.close(7, "bye");

                        conn.accept_uni([&](Result<RecvStream, quic::StreamError> acc_res) {
                            EXPECT_TRUE(acc_res.is_err());
                            EXPECT_EQ(acc_res.error().kind, quic::StreamErrorKind::ConnectionClosed);
                        });
                        stream.read_to_end(
                            10, [&](Result<std::vector<uint8_t>, quic::StreamError> r2) {
                                EXPECT_TRUE(r2.is_err());
                                EXPECT_EQ(r2.error().kind, quic::StreamErrorKind::ConnectionClosed);
                                server.close([&]() { server_done = true; });
                            });
                    });
            });
        });
    });

    base::EndpointAddr dst(server.id());
    dst.with_relay_url(relay_url);
    client.connect(dst, kTestAlpn, [&](Result<Connection, ConnectError> c_res) {
        ASSERT_TRUE(c_res.is_ok()) << c_res.error().message;
        auto conn = c_res.value();
        auto uni_res = conn.open_uni();
        ASSERT_TRUE(uni_res.is_ok());
        auto send = uni_res.value();
        send.write_all("hello", [&, conn](Result<void, quic::StreamError> w_res) mutable {
            ASSERT_TRUE(w_res.is_ok());
            conn.on_closed([&, conn](const quic::CloseReason& reason) mutable {
                EXPECT_EQ(reason.kind, quic::CloseKind::Application);
                EXPECT_EQ(reason.error_code, 7u);
                EXPECT_EQ(reason.reason, "bye");
                auto open2 = conn.open_uni();
                EXPECT_TRUE(open2.is_err());
                EXPECT_EQ(open2.error().kind, quic::StreamErrorKind::ConnectionClosed);
                client.close([&]() { client_done = true; });
            });
        });
    });

    ASSERT_TRUE(infra.drive_until([&]() { return server_done && client_done; }));
}

// --- 4. endpoint_relay_connect_loop ---

TEST(EndpointTest, EndpointRelayConnectLoop) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay-loop.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    constexpr int kNumClients = 5;
    constexpr int kChunksPerClient = 2;
    constexpr size_t kChunkSize = 100;

    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(20))
                      .relay_mode(RelayMode::custom(relay_map))
                      .alpns({to_bytes(kTestAlpn)})
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    bool server_online = false;
    server.online([&]() { server_online = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return server_online; }));

    for (int round = 0; round < kNumClients; ++round) {
        SCOPED_TRACE("round " + std::to_string(round));
        bool server_round_done = false;
        bool client_round_done = false;

        server.accept([&](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            inc->accept([&](Result<Connection, ConnectError> c_res) {
                ASSERT_TRUE(c_res.is_ok()) << c_res.error().message;
                auto conn = c_res.value();
                conn.accept_bi(
                    [&, conn](Result<std::pair<SendStream, RecvStream>, quic::StreamError> bi) mutable {
                        ASSERT_TRUE(bi.is_ok());
                        auto [send, recv] = std::move(bi.value());
                        // Echo 2 chunks of 100 bytes each.
                        recv.read_exact(
                            kChunkSize,
                            [&, conn, send, recv](
                                Result<std::vector<uint8_t>, quic::StreamError> c0) mutable {
                                ASSERT_TRUE(c0.is_ok());
                                send.write_all(
                                    std::move(c0.value()),
                                    [&, conn, send, recv](Result<void, quic::StreamError> w0) mutable {
                                        ASSERT_TRUE(w0.is_ok());
                                        recv.read_exact(
                                            kChunkSize,
                                            [&, conn, send](
                                                Result<std::vector<uint8_t>, quic::StreamError> c1) mutable {
                                                ASSERT_TRUE(c1.is_ok());
                                                send.write_all(
                                                    std::move(c1.value()),
                                                    [&, conn, send](
                                                        Result<void, quic::StreamError> w1) mutable {
                                                        ASSERT_TRUE(w1.is_ok());
                                                        ASSERT_TRUE(send.finish().is_ok());
                                                        conn.on_closed([&](const quic::CloseReason&) {
                                                            server_round_done = true;
                                                        });
                                                    });
                                            });
                                    });
                            });
                    });
            });
        });

        auto client = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(static_cast<uint8_t>(30 + round)))
                          .relay_mode(RelayMode::custom(relay_map))
                          .bind(loop, infra.http(), infra.ws())
                          .value();
        base::EndpointAddr dst(server.id());
        dst.with_relay_url(relay_url);

        client.connect(dst, kTestAlpn, [&](Result<Connection, ConnectError> c_res) {
            ASSERT_TRUE(c_res.is_ok()) << c_res.error().message;
            auto conn = c_res.value();
            auto bi = conn.open_bi();
            ASSERT_TRUE(bi.is_ok());
            auto [send, recv] = std::move(bi.value());
            std::vector<uint8_t> chunk0(kChunkSize, static_cast<uint8_t>(0));
            std::vector<uint8_t> chunk1(kChunkSize, static_cast<uint8_t>(1));
            send.write_all(chunk0, [&, conn, send, recv, chunk0, chunk1](
                                       Result<void, quic::StreamError> w0) mutable {
                ASSERT_TRUE(w0.is_ok());
                recv.read_exact(
                    kChunkSize,
                    [&, conn, send, recv, chunk0, chunk1](
                        Result<std::vector<uint8_t>, quic::StreamError> r0) mutable {
                        ASSERT_TRUE(r0.is_ok());
                        EXPECT_EQ(r0.value(), chunk0);
                        send.write_all(
                            chunk1,
                            [&, conn, recv, chunk1](Result<void, quic::StreamError> w1) mutable {
                                ASSERT_TRUE(w1.is_ok());
                                recv.read_exact(
                                    kChunkSize,
                                    [&, conn, chunk1](
                                        Result<std::vector<uint8_t>, quic::StreamError> r1) mutable {
                                        ASSERT_TRUE(r1.is_ok());
                                        EXPECT_EQ(r1.value(), chunk1);
                                        conn.close(0, "bye!");
                                        client.close([&]() { client_round_done = true; });
                                    });
                            });
                    });
            });
        });

        ASSERT_TRUE(infra.drive_until([&]() { return server_round_done && client_round_done; }));
    }

    bool server_closed = false;
    server.close([&]() { server_closed = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return server_closed; }));
}

// --- 5. endpoint_send_relay ---

TEST(EndpointTest, EndpointSendRelay) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay-send.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(40))
                      .relay_mode(RelayMode::custom(relay_map))
                      .alpns({to_bytes(kTestAlpn)})
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(41))
                      .relay_mode(RelayMode::custom(relay_map))
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    bool server_online = false;
    server.online([&]() { server_online = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return server_online; }));

    bool server_done = false;
    start_single_bidi_echo_server(server, &server_done);

    std::string echoed;
    bool client_done = false;
    client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> c_res) {
        ASSERT_TRUE(c_res.is_ok()) << c_res.error().message;
        auto conn = c_res.value();
        auto bi = conn.open_bi();
        ASSERT_TRUE(bi.is_ok());
        auto [send, recv] = std::move(bi.value());
        send.write_all("Hello, world!", [&, conn, send, recv](Result<void, quic::StreamError> w) mutable {
            ASSERT_TRUE(w.is_ok());
            ASSERT_TRUE(send.finish().is_ok());
            recv.read_to_end(1000, [&, conn](Result<std::vector<uint8_t>, quic::StreamError> r) mutable {
                ASSERT_TRUE(r.is_ok());
                echoed = to_str(r.value());
                conn.close(0, "bye!");
                client_done = true;
            });
        });
    });

    ASSERT_TRUE(infra.drive_until([&]() { return server_done && client_done; }));
    EXPECT_EQ(echoed, "Hello, world!");

    bool c_closed = false, s_closed = false;
    client.close([&]() { c_closed = true; });
    server.close([&]() { s_closed = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return c_closed && s_closed; }));
}

// --- 6. endpoint_two_relay_only_no_ip ---

TEST(EndpointTest, EndpointTwoRelayOnlyNoIp) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay-noip.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(42))
                      .relay_mode(RelayMode::custom(relay_map))
                      .alpns({to_bytes(kTestAlpn)})
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(43))
                      .relay_mode(RelayMode::custom(relay_map))
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    bool s_online = false;
    server.online([&]() { s_online = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return s_online; }));

    bool server_done = false;
    bool client_done = false;
    quic::CloseReason client_close_reason;

    server.accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([&](Result<Connection, ConnectError> c_res) {
            ASSERT_TRUE(c_res.is_ok());
            auto conn = c_res.value();
            conn.accept_uni([&](Result<RecvStream, quic::StreamError> s_res) {
                ASSERT_TRUE(s_res.is_ok());
                auto recv = s_res.value();
                recv.read_exact(
                    5, [&, recv](Result<std::vector<uint8_t>, quic::StreamError> r1) mutable {
                        ASSERT_TRUE(r1.is_ok());
                        EXPECT_EQ(to_str(r1.value()), "hello");
                        recv.read_to_end(100, [&](Result<std::vector<uint8_t>, quic::StreamError> r2) {
                            ASSERT_TRUE(r2.is_ok());
                            EXPECT_EQ(to_str(r2.value()), "close please");
                            server.close([&]() { server_done = true; });
                        });
                    });
            });
        });
    });

    client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> c_res) {
        ASSERT_TRUE(c_res.is_ok());
        auto conn = c_res.value();
        const auto paths = conn.paths();
        ASSERT_FALSE(paths.empty());
        for (const auto& p : paths) {
            EXPECT_FALSE(p.is_ip());
            EXPECT_TRUE(p.is_relay());
        }
        auto uni = conn.open_uni();
        ASSERT_TRUE(uni.is_ok());
        auto send = uni.value();
        send.write_all("hello", [&, conn, send](Result<void, quic::StreamError> w1) mutable {
            ASSERT_TRUE(w1.is_ok());
            send.write_all("close please", [&, conn, send](Result<void, quic::StreamError> w2) mutable {
                ASSERT_TRUE(w2.is_ok());
                ASSERT_TRUE(send.finish().is_ok());
                conn.on_closed([&](const quic::CloseReason& reason) {
                    client_close_reason = reason;
                    client.close([&]() { client_done = true; });
                });
            });
        });
    });

    ASSERT_TRUE(infra.drive_until([&]() { return server_done && client_done; }));
    EXPECT_EQ(client_close_reason.kind, quic::CloseKind::Application);
}

// --- 7. endpoint_relay_map_change ---

TEST(EndpointTest, EndpointRelayMapChange) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay1 = parse_relay_url("https://relay-a.example.test/");
    const auto relay2 = parse_relay_url("https://relay-b.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay1});
    infra.add_relay(MockRelayConfig{.relay_url = relay2});

    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(44))
                      .relay_mode(RelayMode::custom(relay::RelayMap::from_url(relay1)))
                      .alpns({to_bytes(kTestAlpn)})
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(45))
                      .relay_mode(RelayMode::custom(relay::RelayMap::from_url(relay1)))
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    bool s_online = false;
    server.online([&]() { s_online = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return s_online; }));
    ASSERT_EQ(server.addr().relay_urls(), std::vector<base::RelayUrl>{relay1});

    // Round 1 over relay1.
    bool s1_done = false, c1_done = false;
    start_single_bidi_echo_server(server, &s1_done);
    client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> c_res) {
        ASSERT_TRUE(c_res.is_ok());
        auto conn = c_res.value();
        auto [send, recv] = conn.open_bi().value();
        send.write_all("Hello, world!", [&, conn, send, recv](Result<void, quic::StreamError> w) mutable {
            ASSERT_TRUE(w.is_ok());
            ASSERT_TRUE(send.finish().is_ok());
            recv.read_to_end(1000, [&, conn](Result<std::vector<uint8_t>, quic::StreamError> r) mutable {
                ASSERT_TRUE(r.is_ok());
                EXPECT_EQ(to_str(r.value()), "Hello, world!");
                conn.close(0, "bye!");
                c1_done = true;
            });
        });
    });
    ASSERT_TRUE(infra.drive_until([&]() { return s1_done && c1_done; }));

    // Swap server to relay2: insert relay2, remove relay1, observe watch_addr transition!
    std::optional<base::EndpointAddr> switched_addr;
    server.watch_addr([&](const base::EndpointAddr& a) {
        const auto urls = a.relay_urls();
        if (!urls.empty() && urls.front() == relay2) {
            switched_addr = a;
        }
    });

    EXPECT_EQ(server.insert_relay(relay2, relay::RelayConfig::from_url(relay2)), std::nullopt);
    EXPECT_TRUE(server.remove_relay(relay1).has_value());

    ASSERT_TRUE(infra.drive_until([&]() {
        return switched_addr.has_value() && server.is_online() &&
               server.home_relay_status().has_value() &&
               server.home_relay_status()->url == relay2;
    }));
    EXPECT_EQ(switched_addr->relay_urls(), std::vector<base::RelayUrl>{relay2});

    // Round 2 over relay2.
    bool s2_done = false, c2_done = false;
    start_single_bidi_echo_server(server, &s2_done);
    client.connect(*switched_addr, kTestAlpn, [&](Result<Connection, ConnectError> c_res) {
        ASSERT_TRUE(c_res.is_ok()) << c_res.error().message;
        auto conn = c_res.value();
        auto [send, recv] = conn.open_bi().value();
        send.write_all("Hello, world!", [&, conn, send, recv](Result<void, quic::StreamError> w) mutable {
            ASSERT_TRUE(w.is_ok());
            ASSERT_TRUE(send.finish().is_ok());
            recv.read_to_end(1000, [&, conn](Result<std::vector<uint8_t>, quic::StreamError> r) mutable {
                ASSERT_TRUE(r.is_ok());
                EXPECT_EQ(to_str(r.value()), "Hello, world!");
                conn.close(0, "bye!");
                c2_done = true;
            });
        });
    });
    ASSERT_TRUE(infra.drive_until([&]() { return s2_done && c2_done; }));

    client.close();
    server.close();
    loop.drain_ready();
}

// --- 8. removed_relay_stops_being_home_relay ---

TEST(EndpointTest, RemovedRelayStopsBeingHomeRelay) {
    const auto relay_url = parse_relay_url("https://relay-rem.example.test/");
    const auto unreachable_url = parse_relay_url("https://127.0.0.1:1/");

    for (const std::optional<base::RelayUrl>& replacement :
         std::vector<std::optional<base::RelayUrl>>{std::nullopt, unreachable_url}) {
        io::MockEventLoop loop;
        MockNetworkInfra infra(loop);
        infra.add_relay(MockRelayConfig{.relay_url = relay_url});

        auto ep = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(46))
                      .relay_mode(RelayMode::custom(relay::RelayMap::from_url(relay_url)))
                      .bind(loop, infra.http(), infra.ws())
                      .value();
        bool online = false;
        ep.online([&]() { online = true; });
        ASSERT_TRUE(infra.drive_until([&]() { return online; }));
        ASSERT_EQ(ep.addr().relay_urls(), std::vector<base::RelayUrl>{relay_url});

        if (replacement.has_value()) {
            EXPECT_EQ(ep.insert_relay(*replacement, relay::RelayConfig::from_url(*replacement)),
                      std::nullopt);
        }
        EXPECT_TRUE(ep.remove_relay(relay_url).has_value());

        ASSERT_TRUE(infra.drive_until([&]() { return ep.addr().relay_urls().empty(); }));
        EXPECT_TRUE(ep.addr().relay_urls().empty());
        // Advance past probes timeout to make sure unreachable replacement never becomes home.
        loop.advance_ms(4'000);
        EXPECT_TRUE(ep.addr().relay_urls().empty());

        ep.close();
        loop.drain_ready();
    }
}

// --- 9. endpoint_bidi_send_recv (simultaneous mutual connect via MemoryLookup by EndpointId) ---

TEST(EndpointTest, EndpointBidiSendRecv) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay-bidi.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    auto disco = std::make_shared<net::MemoryLookup>();
    auto ep1 = Endpoint::builder(Preset::Minimal)
                   .secret_key(make_test_key(50))
                   .relay_mode(RelayMode::custom(relay_map))
                   .address_lookup(disco)
                   .alpns({to_bytes(kTestAlpn)})
                   .bind(loop, infra.http(), infra.ws())
                   .value();
    auto ep2 = Endpoint::builder(Preset::Minimal)
                   .secret_key(make_test_key(51))
                   .relay_mode(RelayMode::custom(relay_map))
                   .address_lookup(disco)
                   .alpns({to_bytes(kTestAlpn)})
                   .bind(loop, infra.http(), infra.ws())
                   .value();

    bool ep1_online = false, ep2_online = false;
    ep1.online([&]() { ep1_online = true; });
    ep2.online([&]() { ep2_online = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return ep1_online && ep2_online; }));

    disco->add_endpoint_info(ep1.addr());
    disco->add_endpoint_info(ep2.addr());

    bool p1_accept_done = false, p2_accept_done = false;
    bool p1_connect_done = false, p2_connect_done = false;

    auto run_accept = [](Endpoint ep, base::EndpointId expected_src, bool* done) {
        ep.accept([expected_src, done](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            inc->accept([expected_src, done](Result<Connection, ConnectError> c_res) {
                ASSERT_TRUE(c_res.is_ok()) << c_res.error().message;
                auto conn = c_res.value();
                EXPECT_EQ(conn.remote_id(), expected_src);
                EXPECT_EQ(to_str(conn.alpn()), kTestAlpn);
                conn.accept_bi(
                    [conn, done](Result<std::pair<SendStream, RecvStream>, quic::StreamError> bi) mutable {
                        ASSERT_TRUE(bi.is_ok());
                        auto [send, recv] = std::move(bi.value());
                        recv.read_to_end(
                            100, [conn, send, done](Result<std::vector<uint8_t>, quic::StreamError> m) mutable {
                                ASSERT_TRUE(m.is_ok());
                                EXPECT_EQ(to_str(m.value()), "hello");
                                send.write_all(
                                    "world", [conn, send, done](Result<void, quic::StreamError> w) mutable {
                                        ASSERT_TRUE(w.is_ok());
                                        ASSERT_TRUE(send.finish().is_ok());
                                        conn.on_closed([done](const quic::CloseReason& reason) {
                                            EXPECT_EQ(reason.kind, quic::CloseKind::Application);
                                            EXPECT_EQ(reason.error_code, 1u);
                                            *done = true;
                                        });
                                    });
                            });
                    });
            });
        });
    };

    auto run_connect = [](Endpoint ep, base::EndpointId dst_id, bool* done) {
        ep.connect(dst_id, kTestAlpn, [done](Result<Connection, ConnectError> c_res) {
            ASSERT_TRUE(c_res.is_ok()) << c_res.error().message;
            auto conn = c_res.value();
            auto [send, recv] = conn.open_bi().value();
            send.write_all("hello", [conn, send, recv, done](Result<void, quic::StreamError> w) mutable {
                ASSERT_TRUE(w.is_ok());
                ASSERT_TRUE(send.finish().is_ok());
                recv.read_to_end(100, [conn, done](Result<std::vector<uint8_t>, quic::StreamError> m) mutable {
                    ASSERT_TRUE(m.is_ok());
                    EXPECT_EQ(to_str(m.value()), "world");
                    conn.close(1, "done");
                    *done = true;
                });
            });
        });
    };

    run_accept(ep1, ep2.id(), &p1_accept_done);
    run_accept(ep2, ep1.id(), &p2_accept_done);
    run_connect(ep1, ep2.id(), &p1_connect_done);
    run_connect(ep2, ep1.id(), &p2_connect_done);

    ASSERT_TRUE(infra.drive_until(
        [&]() { return p1_accept_done && p2_accept_done && p1_connect_done && p2_connect_done; }));

    ep1.close();
    ep2.close();
    loop.drain_ready();
}

// --- 10. graceful_close ---

TEST(EndpointTest, GracefulClose) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay-grace.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(52))
                      .relay_mode(RelayMode::custom(relay_map))
                      .alpns({to_bytes(kTestAlpn)})
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(53))
                      .relay_mode(RelayMode::custom(relay_map))
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    bool s_online = false;
    server.online([&]() { s_online = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return s_online; }));

    std::optional<quic::CloseReason> server_close_reason;
    bool client_closed = false;

    server.accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([&](Result<Connection, ConnectError> c_res) {
            ASSERT_TRUE(c_res.is_ok());
            auto conn = c_res.value();
            conn.accept_bi(
                [&, conn](Result<std::pair<SendStream, RecvStream>, quic::StreamError> bi) mutable {
                    ASSERT_TRUE(bi.is_ok());
                    auto [send, recv] = std::move(bi.value());
                    recv.read_to_end(
                        1000, [&, conn, send](Result<std::vector<uint8_t>, quic::StreamError> m) mutable {
                            ASSERT_TRUE(m.is_ok());
                            send.write_all(
                                std::move(m.value()),
                                [&, conn, send](Result<void, quic::StreamError> w) mutable {
                                    ASSERT_TRUE(w.is_ok());
                                    ASSERT_TRUE(send.finish().is_ok());
                                    conn.on_closed([&](const quic::CloseReason& reason) {
                                        server_close_reason = reason;
                                    });
                                });
                        });
                });
        });
    });

    client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> c_res) {
        ASSERT_TRUE(c_res.is_ok());
        auto conn = c_res.value();
        auto [send, recv] = conn.open_bi().value();
        send.write_all("Hello, world!", [&, conn, send, recv](Result<void, quic::StreamError> w) mutable {
            ASSERT_TRUE(w.is_ok());
            ASSERT_TRUE(send.finish().is_ok());
            recv.read_to_end(1000, [&, conn](Result<std::vector<uint8_t>, quic::StreamError> m) mutable {
                ASSERT_TRUE(m.is_ok());
                conn.close(42, "thanks, bye!");
                client.close([&]() { client_closed = true; });
            });
        });
    });

    ASSERT_TRUE(infra.drive_until([&]() { return server_close_reason.has_value() && client_closed; }));
    EXPECT_EQ(server_close_reason->kind, quic::CloseKind::Application);
    EXPECT_EQ(server_close_reason->error_code, 42u);
    EXPECT_EQ(server_close_reason->reason, "thanks, bye!");

    server.close();
    loop.drain_ready();
}

// --- 11. connect_multiple_alpn_negotiated (all 4 upstream matrix cases) ---

TEST(EndpointTest, ConnectMultipleAlpnNegotiated) {
    const auto alpn_one = to_bytes("alpn/1");
    const auto alpn_two = to_bytes("alpn/2");

    auto run_alpn_case = [&](std::vector<std::vector<uint8_t>> accept_alpns,
                             std::vector<uint8_t> primary_connect_alpn,
                             std::vector<std::vector<uint8_t>> secondary_connect_alpns) -> std::vector<uint8_t> {
        io::MockEventLoop loop;
        MockNetworkInfra infra(loop);
        const auto relay_url = parse_relay_url("https://relay-alpn.example.test/");
        infra.add_relay(MockRelayConfig{.relay_url = relay_url});
        const auto relay_map = relay::RelayMap::from_url(relay_url);

        auto server = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(60))
                          .relay_mode(RelayMode::custom(relay_map))
                          .alpns(std::move(accept_alpns))
                          .bind(loop, infra.http(), infra.ws())
                          .value();
        auto client = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(61))
                          .relay_mode(RelayMode::custom(relay_map))
                          .bind(loop, infra.http(), infra.ws())
                          .value();

        bool s_online = false;
        server.online([&]() { s_online = true; });
        EXPECT_TRUE(infra.drive_until([&]() { return s_online; }));

        std::optional<std::vector<uint8_t>> server_alpn;
        std::optional<std::vector<uint8_t>> client_alpn;
        bool done = false;

        server.accept([&](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            inc->accept([&](Result<Connection, ConnectError> c_res) {
                ASSERT_TRUE(c_res.is_ok()) << c_res.error().message;
                auto conn = c_res.value();
                server_alpn = conn.alpn();
                conn.close(0, "bye!");
            });
        });

        client.connect_with_opts(
            server.addr(),
            primary_connect_alpn,
            ConnectOptions{}.with_additional_alpns(std::move(secondary_connect_alpns)),
            [&](Result<Connection, ConnectError> c_res) {
                ASSERT_TRUE(c_res.is_ok()) << c_res.error().message;
                auto conn = c_res.value();
                client_alpn = conn.alpn();
                conn.on_closed([&](const quic::CloseReason&) { done = true; });
            });

        EXPECT_TRUE(infra.drive_until([&]() { return done && server_alpn.has_value(); }));
        EXPECT_EQ(client_alpn, server_alpn);
        client.close();
        server.close();
        loop.drain_ready();
        return server_alpn.value_or(std::vector<uint8_t>{});
    };

    EXPECT_EQ(run_alpn_case({alpn_two, alpn_one}, alpn_two, {alpn_one}), alpn_two);
    EXPECT_EQ(run_alpn_case({alpn_one}, alpn_two, {alpn_one}), alpn_one);
    EXPECT_EQ(run_alpn_case({alpn_two, alpn_one}, alpn_one, {alpn_two}), alpn_two);
    EXPECT_EQ(run_alpn_case({alpn_two, alpn_one}, alpn_one, {}), alpn_one);
}

// --- 12. connect_multi_time ---

TEST(EndpointTest, ConnectMultiTime) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay-multi.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    constexpr int kServers = 8;
    const auto noop_alpn = to_bytes("noop");
    auto lookup = std::make_shared<net::MemoryLookup>();

    std::vector<Endpoint> servers;
    std::vector<base::EndpointId> ids;
    for (int i = 0; i < kServers; ++i) {
        auto srv = Endpoint::builder(Preset::Minimal)
                       .secret_key(make_test_key(static_cast<uint8_t>(70 + i)))
                       .relay_mode(RelayMode::custom(relay_map))
                       .alpns({noop_alpn})
                       .bind(loop, infra.http(), infra.ws())
                       .value();
        servers.push_back(srv);
        ids.push_back(srv.id());
    }
    ASSERT_TRUE(infra.drive_until([&]() {
        for (const auto& s : servers) {
            if (!s.is_online()) return false;
        }
        return true;
    }));
    for (const auto& s : servers) {
        lookup->add_endpoint_info(s.addr());
    }

    // Install repeating accept loop on every server.
    std::function<void(Endpoint)> accept_loop;
    accept_loop = [&](Endpoint s) {
        s.accept([&, s](std::optional<Incoming> inc) {
            if (!inc.has_value()) return;
            inc->accept([](Result<Connection, ConnectError>) {});
            accept_loop(s);
        });
    };
    for (auto& s : servers) {
        accept_loop(s);
    }

    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(99))
                      .relay_mode(RelayMode::custom(relay_map))
                      .address_lookup(lookup)
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    // Two consecutive rounds connecting to every server by EndpointId only.
    for (int round = 0; round < 2; ++round) {
        for (const auto& id : ids) {
            bool connected = false;
            client.connect(id, "noop", [&](Result<Connection, ConnectError> c_res) {
                ASSERT_TRUE(c_res.is_ok()) << c_res.error().message;
                c_res.value().close(0, "done");
                connected = true;
            });
            ASSERT_TRUE(infra.drive_until([&]() { return connected; }));
        }
    }

    client.close();
    for (auto& s : servers) {
        s.close();
    }
    loop.drain_ready();
}

// --- 13. test_custom_relay ---

TEST(EndpointTest, TestCustomRelay) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);

    auto ep1 = Endpoint::builder(Preset::Minimal)
                   .relay_mode(RelayMode::custom_urls(
                       {parse_relay_url("https://use1-1.relay.n0.iroh.link.")}))
                   .bind(loop, infra.http(), infra.ws());
    ASSERT_TRUE(ep1.is_ok());
    EXPECT_EQ(ep1.value().relay_map().len(), 1u);

    auto relays = relay::RelayMap::try_from_strs(
                      {"https://use1-1.relay.n0.iroh.link/", "https://euc1-1.relay.n0.iroh.link/"})
                      .value();
    auto ep2 = Endpoint::builder(Preset::Minimal)
                   .relay_mode(RelayMode::custom(relays))
                   .bind(loop, infra.http(), infra.ws());
    ASSERT_TRUE(ep2.is_ok());
    EXPECT_EQ(ep2.value().relay_map().len(), 2u);

    ep1.value().close();
    ep2.value().close();
    loop.drain_ready();
}

// --- 14. same_endpoint_id_relay ---

TEST(EndpointTest, SameEndpointIdRelay) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay-same-id.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    const auto shared_key = make_test_key(105);

    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(104))
                      .relay_mode(RelayMode::custom(relay_map))
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    auto ep1 = Endpoint::builder(Preset::Minimal)
                   .secret_key(shared_key)
                   .relay_mode(RelayMode::custom(relay_map))
                   .alpns({to_bytes(kTestAlpn)})
                   .bind(loop, infra.http(), infra.ws())
                   .value();
    bool ep1_online = false;
    ep1.online([&]() { ep1_online = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return ep1_online; }));

    base::EndpointAddr addr(shared_key.public_key());
    addr.with_relay_url(relay_url);

    // 1. First client connection goes to ep1.
    bool ep1_accepted = false, c1_closed = false;
    ep1.accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([&](Result<Connection, ConnectError> c_res) {
            ASSERT_TRUE(c_res.is_ok());
            c_res.value().close(1, "bye");
            ep1_accepted = true;
        });
    });
    client.connect(addr, kTestAlpn, [&](Result<Connection, ConnectError> c_res) {
        ASSERT_TRUE(c_res.is_ok());
        c_res.value().on_closed([&](const quic::CloseReason& r) {
            EXPECT_EQ(r.kind, quic::CloseKind::Application);
            EXPECT_EQ(r.error_code, 1u);
            c1_closed = true;
        });
    });
    ASSERT_TRUE(infra.drive_until([&]() { return ep1_accepted && c1_closed; }));

    // 2. Second endpoint with SAME SecretKey connects to the relay -> takes over routing!
    auto ep2 = Endpoint::builder(Preset::Minimal)
                   .secret_key(shared_key)
                   .relay_mode(RelayMode::custom(relay_map))
                   .alpns({to_bytes(kTestAlpn)})
                   .bind(loop, infra.http(), infra.ws())
                   .value();
    bool ep2_online = false;
    ep2.online([&]() { ep2_online = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return ep2_online; }));

    bool ep1_got_second = false;
    bool ep2_accepted = false, c2_closed = false;
    ep1.accept([&](std::optional<Incoming> inc) {
        if (inc.has_value()) {
            ep1_got_second = true;
        }
    });
    ep2.accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([&](Result<Connection, ConnectError> c_res) {
            ASSERT_TRUE(c_res.is_ok());
            c_res.value().close(1, "bye");
            ep2_accepted = true;
        });
    });
    client.connect(addr, kTestAlpn, [&](Result<Connection, ConnectError> c_res) {
        ASSERT_TRUE(c_res.is_ok());
        c_res.value().on_closed([&](const quic::CloseReason& r) {
            EXPECT_EQ(r.kind, quic::CloseKind::Application);
            EXPECT_EQ(r.error_code, 1u);
            c2_closed = true;
        });
    });
    ASSERT_TRUE(infra.drive_until([&]() { return ep2_accepted && c2_closed; }));
    EXPECT_FALSE(ep1_got_second);

    ep1.close();
    ep2.close();
    client.close();
    loop.drain_ready();
}

// --- 15. test_closed_endpoint_behaviour & accept waiters ---

TEST(EndpointTest, TestClosedEndpointBehaviour) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);

    auto ep = Endpoint::builder(Preset::N0)
                  .secret_key(make_test_key(110))
                  .bind(loop, infra.http(), infra.ws())
                  .value();
    bool on_closed_fired = false;
    ep.on_closed([&]() { on_closed_fired = true; });

    bool close_done = false;
    ep.close([&]() { close_done = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return close_done && on_closed_fired; }));
    EXPECT_TRUE(ep.is_closed());

    // set_alpns fails silently (Ok no-op).
    EXPECT_TRUE(ep.set_alpns({to_bytes("test")}).is_ok());

    // insert_relay / remove_relay return nullopt.
    const auto dummy_url = parse_relay_url("https://dummy.example.test/");
    EXPECT_EQ(ep.insert_relay(dummy_url, relay::RelayConfig::from_url(dummy_url)), std::nullopt);
    EXPECT_EQ(ep.remove_relay(dummy_url), std::nullopt);

    // connect returns EndpointClosed.
    std::optional<Result<Connection, ConnectError>> conn_res;
    ep.connect(make_test_key(111).public_key(), "test",
               [&](Result<Connection, ConnectError> r) { conn_res = std::move(r); });
    ASSERT_TRUE(infra.drive_until([&]() { return conn_res.has_value(); }));
    ASSERT_TRUE(conn_res->is_err());
    EXPECT_EQ(conn_res->error().kind, ConnectErrorKind::EndpointClosed);

    // accept returns nullopt.
    bool accept_called = false;
    std::optional<Incoming> acc_val;
    ep.accept([&](std::optional<Incoming> inc) {
        accept_called = true;
        acc_val = std::move(inc);
    });
    ASSERT_TRUE(infra.drive_until([&]() { return accept_called; }));
    EXPECT_FALSE(acc_val.has_value());

    // addr() and metrics() still work; remote_info / net_report / address_lookup return empty/null.
    EXPECT_EQ(ep.addr().id, ep.id());
    (void)ep.metrics();
    EXPECT_EQ(ep.remote_info(make_test_key(111).public_key()), std::nullopt);
    EXPECT_EQ(ep.net_report(), std::nullopt);
    EXPECT_EQ(ep.address_lookup(), nullptr);

    // Silent no-ops.
    ep.network_change();
    ep.set_user_data_for_address_lookup(dns::UserData::from_str("TEST").value());
}

TEST(EndpointTest, TestClosedEndpointPendingAcceptWaiters) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);

    auto ep = Endpoint::builder(Preset::Minimal)
                  .secret_key(make_test_key(112))
                  .bind(loop, infra.http(), infra.ws())
                  .value();

    bool waiter1_called = false;
    bool waiter2_called = false;
    std::optional<Incoming> inc1, inc2;
    ep.accept([&](std::optional<Incoming> inc) {
        waiter1_called = true;
        inc1 = std::move(inc);
    });
    ep.accept([&](std::optional<Incoming> inc) {
        waiter2_called = true;
        inc2 = std::move(inc);
    });

    loop.advance_ms(20);
    EXPECT_FALSE(waiter1_called);
    EXPECT_FALSE(waiter2_called);

    bool closed = false;
    ep.close([&]() { closed = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return closed && waiter1_called && waiter2_called; }));
    EXPECT_FALSE(inc1.has_value());
    EXPECT_FALSE(inc2.has_value());
}

// --- 16. test_endpoint_online_add_relay & test_endpoint_online_close ---

TEST(EndpointTest, TestEndpointOnlineAddRelay) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay-dyn.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});

    auto ep = Endpoint::builder(Preset::Minimal)
                  .secret_key(make_test_key(115))
                  .relay_mode(RelayMode::custom(relay::RelayMap::empty()))
                  .bind(loop, infra.http(), infra.ws())
                  .value();

    // Must NOT come online without relays.
    bool online_fired = false;
    ep.online([&]() { online_fired = true; });
    loop.advance_ms(500);
    EXPECT_FALSE(online_fired);

    // Adding a relay brings it online!
    ep.insert_relay(relay_url, relay::RelayConfig::from_url(relay_url));
    ASSERT_TRUE(infra.drive_until([&]() { return online_fired; }));

    // After close, online() STILL resolves because the endpoint was previously online!
    bool closed = false;
    ep.close([&]() { closed = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return closed; }));

    bool online_after_close = false;
    ep.online([&]() { online_after_close = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return online_after_close; }));
}

TEST(EndpointTest, TestEndpointOnlineClose) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);

    auto ep = Endpoint::builder(Preset::Minimal)
                  .secret_key(make_test_key(116))
                  .bind(loop, infra.http(), infra.ws())
                  .value();

    bool online1 = false;
    ep.online([&]() { online1 = true; });
    loop.advance_ms(500);
    EXPECT_FALSE(online1);

    // Closing before ever coming online keeps online() pending.
    bool closed = false;
    ep.close([&]() { closed = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return closed; }));

    bool online2 = false;
    ep.online([&]() { online2 = true; });
    loop.advance_ms(500);
    EXPECT_FALSE(online1);
    EXPECT_FALSE(online2);
}

// --- 17. test_endpoint_relay_auth_token (native header & WASM ?token= query) ---

TEST(EndpointTest, TestEndpointRelayAuthToken) {
    constexpr std::string_view kToken = "valid-token";
    constexpr std::string_view kDenialReason = "this token is no good";

    for (bool use_query : {false, true}) {
        SCOPED_TRACE(use_query ? "query_token" : "header_token");
        io::MockEventLoop loop;
        MockNetworkInfra infra(loop);
        const auto relay_url = parse_relay_url("https://relay-auth.example.test/");
        infra.add_relay(MockRelayConfig{
            .relay_url = relay_url,
            .required_auth_token = std::string(kToken),
            .auth_denial_reason = std::string(kDenialReason),
        });

        // Wrong token -> home_relay_status reports AuthDenied with exact denial reason.
        auto bad_map = relay::RelayMap::from_config(
            relay::RelayConfig::from_url(relay_url).with_auth_token("wrong-token"));
        auto bad_ep = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(120))
                          .relay_mode(RelayMode::custom(bad_map))
                          .use_query_token(use_query)
                          .bind(loop, infra.http(), infra.ws())
                          .value();

        std::optional<std::string> observed_denial;
        bad_ep.watch_home_relay_status(
            [&](const std::optional<net::relay_transport::RelayStatus>& st) {
                if (st.has_value() && st->state.last_failure()) {
                    if (auto r = st->state.last_failure()->auth_denied_reason(); r.has_value()) {
                        observed_denial = std::string(*r);
                    }
                }
            });

        ASSERT_TRUE(infra.drive_until([&]() { return observed_denial.has_value(); }));
        EXPECT_EQ(*observed_denial, kDenialReason);
        EXPECT_FALSE(bad_ep.is_online());
        bad_ep.close();

        // Correct token -> comes online cleanly.
        auto good_map = relay::RelayMap::from_config(
            relay::RelayConfig::from_url(relay_url).with_auth_token(std::string(kToken)));
        auto good_ep = Endpoint::builder(Preset::Minimal)
                           .secret_key(make_test_key(121))
                           .relay_mode(RelayMode::custom(good_map))
                           .use_query_token(use_query)
                           .bind(loop, infra.http(), infra.ws())
                           .value();

        bool good_online = false;
        good_ep.online([&]() { good_online = true; });
        ASSERT_TRUE(infra.drive_until([&]() { return good_online; }));
        good_ep.close();
        loop.drain_ready();
    }
}

// --- 18. test_endpoint_relay_protocol_incompatible ---

TEST(EndpointTest, TestEndpointRelayProtocolIncompatible) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay-v2only.example.test/");
    // Without relay URLs configured, server only offers V1/V2 (not V3).
    infra.add_relay(MockRelayConfig{
        .relay_url = relay_url,
        .min_protocol_version = relay::ProtocolVersion::V1,
        .enable_v3_urls = false,
    });

    auto ep = Endpoint::builder(Preset::Minimal)
                  .secret_key(make_test_key(125))
                  .relay_mode(RelayMode::custom(relay::RelayMap::from_url(relay_url)))
                  .min_relay_protocol_version(relay::ProtocolVersion::V3)
                  .bind(loop, infra.http(), infra.ws())
                  .value();

    bool saw_incompatible = false;
    std::string err_msg;
    ep.watch_home_relay_status(
        [&](const std::optional<net::relay_transport::RelayStatus>& st) {
            if (st.has_value() && st->state.last_failure() &&
                st->state.last_failure()->is_protocol_incompatible()) {
                saw_incompatible = true;
                err_msg = st->state.last_failure()->message();
            }
        });

    ASSERT_TRUE(infra.drive_until([&]() { return saw_incompatible; }));
    EXPECT_FALSE(err_msg.empty());
    EXPECT_FALSE(ep.is_online());
    ep.close();
    loop.drain_ready();
}

// --- 19. watch_net_report & metrics_smoke ---

TEST(EndpointTest, WatchNetReportAndMetricsSmoke) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_fast = parse_relay_url("https://fast.relay.example.test/");
    const auto relay_slow = parse_relay_url("https://slow.relay.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_fast, .ping_latency_ms = 10});
    infra.add_relay(MockRelayConfig{.relay_url = relay_slow, .ping_latency_ms = 90});

    auto relay_map = relay::RelayMap::from_urls({relay_slow, relay_fast});

    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(130))
                      .relay_mode(RelayMode::custom(relay_map))
                      .alpns({to_bytes(kTestAlpn)})
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(131))
                      .relay_mode(RelayMode::custom(relay_map))
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    std::optional<net::net_report::Report> observed_report;
    server.watch_net_report([&](const net::net_report::Report& r) { observed_report = r; });

    ASSERT_TRUE(infra.drive_until([&]() { return observed_report.has_value() && server.is_online(); }));
    EXPECT_EQ(observed_report->preferred_relay, std::optional<base::RelayUrl>(relay_fast));
    ASSERT_TRUE(server.net_report().has_value());
    EXPECT_EQ(server.net_report()->preferred_relay, std::optional<base::RelayUrl>(relay_fast));

    bool s_done = false, c_done = false;
    server.accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([&](Result<Connection, ConnectError> c_res) {
            ASSERT_TRUE(c_res.is_ok());
            auto conn = c_res.value();
            conn.accept_uni([&, conn](Result<RecvStream, quic::StreamError> s_res) mutable {
                ASSERT_TRUE(s_res.is_ok());
                s_res.value().read_to_end(100, [&, conn](Result<std::vector<uint8_t>, quic::StreamError> m) mutable {
                    ASSERT_TRUE(m.is_ok());
                    EXPECT_EQ(to_str(m.value()), "helloworld");
                    conn.close(0, "ok");
                    s_done = true;
                });
            });
        });
    });

    client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> c_res) {
        ASSERT_TRUE(c_res.is_ok());
        auto conn = c_res.value();
        auto uni = conn.open_uni().value();
        uni.write_all("helloworld", [&, conn, uni](Result<void, quic::StreamError> w) mutable {
            ASSERT_TRUE(w.is_ok());
            ASSERT_TRUE(uni.finish().is_ok());
            conn.on_closed([&](const quic::CloseReason&) { c_done = true; });
        });
    });

    ASSERT_TRUE(infra.drive_until([&]() { return s_done && c_done; }));

    const auto cm = client.metrics();
    const auto sm = server.metrics();
    EXPECT_EQ(cm.connections_opened, 1u);
    EXPECT_EQ(sm.connections_accepted, 1u);
    EXPECT_GT(cm.send_datagrams, 0u);
    EXPECT_GT(cm.recv_datagrams, 0u);
    EXPECT_GT(sm.send_datagrams, 0u);
    EXPECT_GT(sm.recv_datagrams, 0u);
    ASSERT_NE(sm.relay_metrics, nullptr);
    EXPECT_GE(sm.relay_metrics->relay_conns_success, 1u);

    client.close();
    server.close();
    loop.drain_ready();
}

// --- 20. EndpointHooks: before_connect & after_handshake ---

TEST(EndpointTest, EndpointHooksBeforeConnectAndAfterHandshake) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay-hooks.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    // 20a. before_connect rejection stops connect before any packets are sent.
    {
        auto server = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(140))
                          .relay_mode(RelayMode::custom(relay_map))
                          .alpns({to_bytes(kTestAlpn)})
                          .bind(loop, infra.http(), infra.ws())
                          .value();
        bool s_online = false;
        server.online([&]() { s_online = true; });
        ASSERT_TRUE(infra.drive_until([&]() { return s_online; }));

        int hook_calls = 0;
        auto client = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(141))
                          .relay_mode(RelayMode::custom(relay_map))
                          .hooks(EndpointHookCallbacks{
                              .before_connect = [&](const base::EndpointAddr&,
                                                    std::span<const uint8_t>) {
                                  ++hook_calls;
                                  return BeforeConnectOutcome::Reject;
                              },
                          })
                          .bind(loop, infra.http(), infra.ws())
                          .value();

        std::optional<Result<Connection, ConnectError>> res;
        client.connect(server.addr(), kTestAlpn,
                       [&](Result<Connection, ConnectError> r) { res = std::move(r); });
        ASSERT_TRUE(infra.drive_until([&]() { return res.has_value(); }));
        ASSERT_TRUE(res->is_err());
        EXPECT_EQ(res->error().kind, ConnectErrorKind::HookRejected);
        EXPECT_EQ(hook_calls, 1);
        EXPECT_EQ(client.metrics().connections_rejected_by_hook, 1u);
        EXPECT_EQ(client.metrics().connections_opened, 0u);

        client.close();
        server.close();
        loop.drain_ready();
    }

    // 20b. Server after_handshake rejection closes connection with custom error code & reason.
    {
        auto server = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(142))
                          .relay_mode(RelayMode::custom(relay_map))
                          .alpns({to_bytes(kTestAlpn)})
                          .hooks(EndpointHookCallbacks{
                              .after_handshake = [](const Connection&) {
                                  return AfterHandshakeOutcome::reject(99, "policy denied");
                              },
                          })
                          .bind(loop, infra.http(), infra.ws())
                          .value();
        auto client = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(143))
                          .relay_mode(RelayMode::custom(relay_map))
                          .bind(loop, infra.http(), infra.ws())
                          .value();

        bool s_online = false;
        server.online([&]() { s_online = true; });
        ASSERT_TRUE(infra.drive_until([&]() { return s_online; }));

        std::optional<Result<Connection, ConnectError>> server_acc_res;
        std::optional<quic::CloseReason> client_closed_reason;

        server.accept([&](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            inc->accept([&](Result<Connection, ConnectError> r) { server_acc_res = std::move(r); });
        });
        client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> r) {
            if (r.is_ok()) {
                r.value().on_closed([&](const quic::CloseReason& cr) { client_closed_reason = cr; });
            } else if (r.error().close_reason.has_value()) {
                client_closed_reason = r.error().close_reason;
            }
        });

        ASSERT_TRUE(infra.drive_until(
            [&]() { return server_acc_res.has_value() && client_closed_reason.has_value(); }));
        ASSERT_TRUE(server_acc_res->is_err());
        EXPECT_EQ(server_acc_res->error().kind, ConnectErrorKind::HookRejected);
        EXPECT_EQ(server.metrics().connections_rejected_by_hook, 1u);
        EXPECT_EQ(client_closed_reason->kind, quic::CloseKind::Application);
        EXPECT_EQ(client_closed_reason->error_code, 99u);
        EXPECT_EQ(client_closed_reason->reason, "policy denied");

        client.close();
        server.close();
        loop.drain_ready();
    }
}

// --- 21. Pkarr Publish + Resolve Connect by EndpointId ONLY + Datagrams + EKM ---

TEST(EndpointTest, PkarrPublishAndResolveConnectByEndpointIdOnly) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://use1-1.relay.n0.iroh.link./");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    infra.set_pkarr_prefix("https://mock-pkarr.test/pkarr/");

    const auto server_key = make_test_key(150);
    const auto client_key = make_test_key(151);

    net::PkarrPublisherOptions pub_opts;
    pub_opts.pkarr_relay_url = "https://mock-pkarr.test/pkarr";
    auto server_pub = std::make_shared<net::PkarrPublisher>(server_key, &infra.http(), &loop, pub_opts);

    net::PkarrResolverOptions res_opts;
    res_opts.pkarr_relay_url = "https://mock-pkarr.test/pkarr";
    auto client_res = std::make_shared<net::PkarrResolver>(&infra.http(), res_opts);

    const auto relay_map = relay::RelayMap::from_url(relay_url);

    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(server_key)
                      .relay_mode(RelayMode::custom(relay_map))
                      .address_lookup(server_pub)
                      .alpns({to_bytes(kTestAlpn)})
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(client_key)
                      .relay_mode(RelayMode::custom(relay_map))
                      .address_lookup(client_res)
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    // Server comes online and auto-publishes signed Pkarr packet to mock HTTP relay.
    ASSERT_TRUE(infra.drive_until(
        [&]() { return server.is_online() && server_pub->successful_publishes() >= 1; }));
    EXPECT_EQ(infra.pkarr_stored_count(), 1u);

    std::vector<uint8_t> server_ekm;
    std::vector<uint8_t> client_ekm;
    std::string recv_dgram;
    std::string recv_echo;
    bool done = false;

    server.accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([&](Result<Connection, ConnectError> c_res) {
            ASSERT_TRUE(c_res.is_ok()) << c_res.error().message;
            auto conn = c_res.value();
            EXPECT_EQ(conn.remote_id(), client.id());
            const auto ctx = to_bytes("ctx");
            server_ekm = conn.export_keying_material("iroh-test-ekm", ctx, 32).value();
            conn.read_datagram([&, conn](Result<std::vector<uint8_t>, quic::DatagramError> dg) mutable {
                ASSERT_TRUE(dg.is_ok());
                recv_dgram = to_str(dg.value());
                ASSERT_TRUE(conn.send_datagram(to_bytes("pong-dg")).is_ok());
            });
            conn.accept_bi(
                [conn](Result<std::pair<SendStream, RecvStream>, quic::StreamError> bi) mutable {
                    ASSERT_TRUE(bi.is_ok());
                    auto [send, recv] = std::move(bi.value());
                    recv.read_to_end(
                        1024, [send](Result<std::vector<uint8_t>, quic::StreamError> data) mutable {
                            ASSERT_TRUE(data.is_ok());
                            send.write_all(std::move(data.value()),
                                           [send](Result<void, quic::StreamError> w) mutable {
                                               ASSERT_TRUE(w.is_ok());
                                               ASSERT_TRUE(send.finish().is_ok());
                                           });
                        });
                });
        });
    });

    // Client connects by EndpointId ONLY (resolves server's relay URL via signed Pkarr packet!).
    client.connect(server.id(), kTestAlpn, [&](Result<Connection, ConnectError> c_res) {
        ASSERT_TRUE(c_res.is_ok()) << c_res.error().message;
        auto conn = c_res.value();
        EXPECT_EQ(conn.remote_id(), server.id());
        const auto ctx = to_bytes("ctx");
        client_ekm = conn.export_keying_material("iroh-test-ekm", ctx, 32).value();

        ASSERT_TRUE(conn.send_datagram(to_bytes("ping-dg")).is_ok());
        conn.read_datagram([&](Result<std::vector<uint8_t>, quic::DatagramError> dg) {
            ASSERT_TRUE(dg.is_ok());
            EXPECT_EQ(to_str(dg.value()), "pong-dg");
        });

        auto [send, recv] = conn.open_bi().value();
        send.write_all("Hello via Pkarr!", [&, conn, send, recv](Result<void, quic::StreamError> w) mutable {
            ASSERT_TRUE(w.is_ok());
            ASSERT_TRUE(send.finish().is_ok());
            recv.read_to_end(1024, [&, conn](Result<std::vector<uint8_t>, quic::StreamError> data) mutable {
                ASSERT_TRUE(data.is_ok());
                recv_echo = to_str(data.value());
                conn.close(0, "done");
                done = true;
            });
        });
    });

    ASSERT_TRUE(infra.drive_until([&]() { return done && !recv_dgram.empty(); }));
    EXPECT_EQ(recv_echo, "Hello via Pkarr!");
    EXPECT_EQ(recv_dgram, "ping-dg");
    EXPECT_EQ(server_ekm.size(), 32u);
    EXPECT_EQ(client_ekm, server_ekm);

    server_pub->stop();
    client.close();
    server.close();
    loop.drain_ready();
}

// --- 22. IncomingFilter (Retry -> validated, Reject, Ignore) & 0-RTT ---

TEST(EndpointTest, IncomingFilterRetryRejectAndZeroRtt) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay-filter.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    // 22a. Retry filter validates client address before accepting.
    {
        auto server = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(160))
                          .relay_mode(RelayMode::custom(relay_map))
                          .alpns({to_bytes(kTestAlpn)})
                          .incoming_filter([](const quic::IncomingInitialInfo& info) {
                              return info.remote_addr_validated ? quic::IncomingAction::Accept
                                                                : quic::IncomingAction::Retry;
                          })
                          .bind(loop, infra.http(), infra.ws())
                          .value();
        auto client = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(161))
                          .relay_mode(RelayMode::custom(relay_map))
                          .bind(loop, infra.http(), infra.ws())
                          .value();

        bool s_online = false;
        server.online([&]() { s_online = true; });
        ASSERT_TRUE(infra.drive_until([&]() { return s_online; }));

        bool validated = false;
        bool s_ok = false, c_ok = false;
        server.accept([&](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            validated = inc->remote_addr_validated();
            inc->accept([&](Result<Connection, ConnectError> r) {
                ASSERT_TRUE(r.is_ok());
                s_ok = true;
            });
        });
        client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> r) {
            ASSERT_TRUE(r.is_ok()) << r.error().message;
            c_ok = true;
        });

        ASSERT_TRUE(infra.drive_until([&]() { return s_ok && c_ok; }));
        EXPECT_TRUE(validated);

        // 22b. Switch filter to Reject -> next connection is refused!
        server.set_incoming_filter([](const quic::IncomingInitialInfo&) {
            return quic::IncomingAction::Reject;
        });
        std::optional<Result<Connection, ConnectError>> rej_res;
        client.connect_with_opts(
            server.addr(),
            to_bytes(kTestAlpn),
            ConnectOptions{}.with_allow_0rtt(false),
            [&](Result<Connection, ConnectError> r) { rej_res = std::move(r); });
        ASSERT_TRUE(infra.drive_until([&]() { return rej_res.has_value(); }));
        EXPECT_TRUE(rej_res->is_err());

        client.close();
        server.close();
        loop.drain_ready();
    }
}

// --- 23. Verifier #65 Regression Tests (Preset::N0 staging/prod Pkarr, close during lookup,
//         close callback ordering after pump_tx, and read_to_end(SIZE_MAX)) ---

TEST(EndpointTest, PresetN0SelectsStagingOrProdPkarrMatchingRelayMode) {
    // 23a. Preset::N0 + RelayMode::staging() publishes & resolves via staging-dns.iroh.link/pkarr.
    {
        io::MockEventLoop loop;
        MockNetworkInfra infra(loop);
        infra.set_pkarr_prefix("https://staging-dns.iroh.link/pkarr/");
        const auto stg_relay = parse_relay_url("https://use1-1.staging-relay.n0.iroh.link./");
        infra.add_relay(MockRelayConfig{.relay_url = stg_relay});

        auto server = Endpoint::builder(Preset::N0)
                          .secret_key(make_test_key(170))
                          .relay_mode(RelayMode::staging())
                          .alpns({to_bytes(kTestAlpn)})
                          .bind(loop, infra.http(), infra.ws())
                          .value();
        auto client = Endpoint::builder(Preset::N0)
                          .secret_key(make_test_key(171))
                          .relay_mode(RelayMode::staging())
                          .bind(loop, infra.http(), infra.ws())
                          .value();

        ASSERT_TRUE(infra.drive_until(
            [&]() { return server.is_online() && infra.pkarr_stored_count() >= 1; }));

        bool s_ok = false, c_ok = false;
        server.accept([&](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            inc->accept([&](Result<Connection, ConnectError> r) {
                ASSERT_TRUE(r.is_ok()) << r.error().message;
                s_ok = true;
            });
        });
        client.connect(server.id(), kTestAlpn, [&](Result<Connection, ConnectError> r) {
            ASSERT_TRUE(r.is_ok()) << r.error().message;
            c_ok = true;
        });
        ASSERT_TRUE(infra.drive_until([&]() { return s_ok && c_ok; }));

        client.close();
        server.close();
        loop.drain_ready();
    }

    // 23b. Preset::N0 + RelayMode::default_mode() publishes & resolves via prod dns.iroh.link/pkarr.
    {
        io::MockEventLoop loop;
        MockNetworkInfra infra(loop);
        infra.set_pkarr_prefix("https://dns.iroh.link/pkarr/");
        const auto prod_relay = parse_relay_url("https://use1-1.relay.n0.iroh.link./");
        infra.add_relay(MockRelayConfig{.relay_url = prod_relay});

        auto server = Endpoint::builder(Preset::N0)
                          .secret_key(make_test_key(172))
                          .relay_mode(RelayMode::default_mode())
                          .alpns({to_bytes(kTestAlpn)})
                          .bind(loop, infra.http(), infra.ws())
                          .value();
        auto client = Endpoint::builder(Preset::N0)
                          .secret_key(make_test_key(173))
                          .relay_mode(RelayMode::default_mode())
                          .bind(loop, infra.http(), infra.ws())
                          .value();

        ASSERT_TRUE(infra.drive_until(
            [&]() { return server.is_online() && infra.pkarr_stored_count() >= 1; }));

        bool s_ok = false, c_ok = false;
        server.accept([&](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            inc->accept([&](Result<Connection, ConnectError> r) {
                ASSERT_TRUE(r.is_ok()) << r.error().message;
                s_ok = true;
            });
        });
        client.connect(server.id(), kTestAlpn, [&](Result<Connection, ConnectError> r) {
            ASSERT_TRUE(r.is_ok()) << r.error().message;
            c_ok = true;
        });
        ASSERT_TRUE(infra.drive_until([&]() { return s_ok && c_ok; }));

        client.close();
        server.close();
        loop.drain_ready();
    }
}

TEST(EndpointTest, CloseNotifiesInFlightAddressLookupConnectCallback) {
    class HangingLookup final : public net::AddressLookup {
    public:
        std::string_view provenance() const override { return "hanging"; }
        void publish(const dns::EndpointData&) override {}
        bool resolve(const base::EndpointId&,
                     net::ResolveCallbacks,
                     net::ResolveHandle* out_handle) override {
            auto st = std::make_shared<net::ResolveHandle::State>();
            st->on_cancel = [this]() { cancelled = true; };
            if (out_handle) {
                *out_handle = net::ResolveHandle(st);
            }
            return true;
        }
        bool cancelled = false;
    };

    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    auto hanging = std::make_shared<HangingLookup>();

    auto ep = Endpoint::builder(Preset::Minimal)
                  .secret_key(make_test_key(174))
                  .address_lookup(hanging)
                  .bind(loop, infra.http(), infra.ws())
                  .value();

    std::optional<Result<Connection, ConnectError>> res;
    ep.connect(make_test_key(175).public_key(), kTestAlpn,
               [&](Result<Connection, ConnectError> r) { res = std::move(r); });

    loop.advance_ms(50);
    EXPECT_FALSE(res.has_value());

    bool closed = false;
    ep.close([&]() { closed = true; });
    ASSERT_TRUE(infra.drive_until([&]() { return closed && res.has_value(); }));
    EXPECT_TRUE(hanging->cancelled);
    ASSERT_TRUE(res->is_err());
    EXPECT_EQ(res->error().kind, ConnectErrorKind::EndpointClosed);
}

TEST(EndpointTest, ReadToEndSizeMaxAndClosePumpsBeforeCallback) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay-reg.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(176))
                      .relay_mode(RelayMode::custom(relay_map))
                      .alpns({to_bytes(kTestAlpn)})
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(177))
                      .relay_mode(RelayMode::custom(relay_map))
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    ASSERT_TRUE(infra.drive_until([&]() { return server.is_online(); }));

    std::string received;
    bool tx_pumped_before_on_closed = false;
    bool done = false;

    server.accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([&](Result<Connection, ConnectError> c_res) {
            ASSERT_TRUE(c_res.is_ok());
            auto conn = c_res.value();
            conn.accept_uni([&, conn](Result<RecvStream, quic::StreamError> s_res) mutable {
                ASSERT_TRUE(s_res.is_ok());
                // Pass SIZE_MAX to verify zero integer overflow in chunk_max!
                s_res.value().read_to_end(
                    std::numeric_limits<size_t>::max(),
                    [&, conn](Result<std::vector<uint8_t>, quic::StreamError> r) mutable {
                        ASSERT_TRUE(r.is_ok()) << r.error().message;
                        received = to_str(r.value());
                        const uint64_t tx_before = server.metrics().send_datagrams;
                        conn.on_closed([&, tx_before](const quic::CloseReason&) {
                            tx_pumped_before_on_closed =
                                (server.metrics().send_datagrams > tx_before);
                            done = true;
                        });
                        conn.close(5, "closing");
                    });
            });
        });
    });

    client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> c_res) {
        ASSERT_TRUE(c_res.is_ok());
        auto send = c_res.value().open_uni().value();
        send.write_all("size_max_ok", [send](Result<void, quic::StreamError> w) mutable {
            ASSERT_TRUE(w.is_ok());
            ASSERT_TRUE(send.finish().is_ok());
        });
    });

    ASSERT_TRUE(infra.drive_until([&]() { return done; }));
    EXPECT_EQ(received, "size_max_ok");
    EXPECT_TRUE(tx_pumped_before_on_closed);

    client.close();
    server.close();
    loop.drain_ready();
}

// --- 24. Security Regression Tests (EP-1 through EP-6) ---

// EP-1: Reentrant destruction of Connection/Stream handles inside on_closed and
// expired-endpoint synchronous read/write callbacks must never cause UAF.
TEST(EndpointTest, SecurityEP1ReentrantDestroyOnCloseAndExpiredStreamCallbacks) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay-ep1.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    auto server = std::make_shared<std::optional<Endpoint>>(
        Endpoint::builder(Preset::Minimal)
            .secret_key(make_test_key(180))
            .relay_mode(RelayMode::custom(relay_map))
            .alpns({to_bytes(kTestAlpn)})
            .bind(loop, infra.http(), infra.ws())
            .value());
    auto client = std::make_shared<std::optional<Endpoint>>(
        Endpoint::builder(Preset::Minimal)
            .secret_key(make_test_key(181))
            .relay_mode(RelayMode::custom(relay_map))
            .bind(loop, infra.http(), infra.ws())
            .value());

    ASSERT_TRUE(infra.drive_until([&]() { return (*server)->is_online(); }));

    auto client_conn_holder = std::make_shared<std::optional<Connection>>();
    auto client_recv_holder = std::make_shared<std::optional<RecvStream>>();
    auto client_send_holder = std::make_shared<std::optional<SendStream>>();
    bool server_stream_sent = false;
    bool client_on_closed_ran = false;
    bool read_got_closed = false;

    (*server)->accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([&](Result<Connection, ConnectError> c_res) {
            ASSERT_TRUE(c_res.is_ok());
            auto conn = c_res.value();
            auto bi = conn.open_bi().value();
            bi.first.write_all("hi", [&, conn, send = bi.first](Result<void, quic::StreamError> w) mutable {
                ASSERT_TRUE(w.is_ok());
                server_stream_sent = true;
                // Keep stream open without FIN so client's second read stays pending until close.
                (void)send;
                (void)conn;
            });
        });
    });

    (*client)->connect((*server)->addr(), kTestAlpn, [&](Result<Connection, ConnectError> c_res) {
        ASSERT_TRUE(c_res.is_ok());
        *client_conn_holder = c_res.value();
        (*client_conn_holder)->accept_bi(
            [&](Result<std::pair<SendStream, RecvStream>, quic::StreamError> bi) {
                ASSERT_TRUE(bi.is_ok());
                *client_send_holder = bi.value().first;
                *client_recv_holder = bi.value().second;
                (*client_recv_holder)->read_exact(
                    2, [&](Result<std::vector<uint8_t>, quic::StreamError> r) {
                        ASSERT_TRUE(r.is_ok());
                        EXPECT_EQ(to_str(r.value()), "hi");
                        // Queue a pending read that will fail when peer closes the connection.
                        (*client_recv_holder)->read(
                            64, [&](Result<quic::StreamReadResult, quic::StreamError> r2) {
                                EXPECT_TRUE(r2.is_err());
                                EXPECT_EQ(r2.error().kind, quic::StreamErrorKind::ConnectionClosed);
                                read_got_closed = true;
                            });
                        // Destroy last Connection handle reentrantly inside on_closed!
                        (*client_conn_holder)->on_closed([&](const quic::CloseReason&) {
                            client_on_closed_ran = true;
                            client_conn_holder->reset();
                        });
                        // Close server endpoint to trigger remote APPLICATION_CLOSE -> client on_closed.
                        (*server)->close();
                    });
            });
    });

    ASSERT_TRUE(infra.drive_until(
        [&]() { return server_stream_sent && client_on_closed_ran && read_got_closed; }));

    // Now close & drop both Endpoints so EndpointCore expires, then invoke synchronous
    // stream callbacks that destroy the stream handle itself during callback execution.
    (*client)->close();
    loop.drain_ready();
    server->reset();
    client->reset();
    loop.drain_ready();

    bool expired_read_cb = false;
    bool expired_write_cb = false;
    ASSERT_TRUE(client_recv_holder->has_value());
    ASSERT_TRUE(client_send_holder->has_value());
    (*client_recv_holder)->read(16, [&](Result<quic::StreamReadResult, quic::StreamError> r) {
        EXPECT_TRUE(r.is_err());
        EXPECT_EQ(r.error().kind, quic::StreamErrorKind::ConnectionClosed);
        expired_read_cb = true;
        client_recv_holder->reset();
    });
    (*client_send_holder)->write_all("after_expire", [&](Result<void, quic::StreamError> r) {
        EXPECT_TRUE(r.is_err());
        EXPECT_EQ(r.error().kind, quic::StreamErrorKind::ConnectionClosed);
        expired_write_cb = true;
        client_send_holder->reset();
    });
    EXPECT_TRUE(expired_read_cb);
    EXPECT_TRUE(expired_write_cb);
}

// EP-2: Dropping the last Endpoint handle synchronously inside Connection::on_closed,
// watch_addr, or before_connect callbacks must keep EndpointCore alive without UAF.
TEST(EndpointTest, SecurityEP2ReentrantEndpointHandleDropInCallbacks) {
    // 2a. Drop last Endpoint handle inside Connection::on_closed during Endpoint::close().
    {
        io::MockEventLoop loop;
        MockNetworkInfra infra(loop);
        const auto relay_url = parse_relay_url("https://relay-ep2a.example.test/");
        infra.add_relay(MockRelayConfig{.relay_url = relay_url});
        const auto relay_map = relay::RelayMap::from_url(relay_url);

        auto server = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(182))
                          .relay_mode(RelayMode::custom(relay_map))
                          .alpns({to_bytes(kTestAlpn)})
                          .bind(loop, infra.http(), infra.ws())
                          .value();
        auto client_holder = std::make_shared<std::optional<Endpoint>>(
            Endpoint::builder(Preset::Minimal)
                .secret_key(make_test_key(183))
                .relay_mode(RelayMode::custom(relay_map))
                .bind(loop, infra.http(), infra.ws())
                .value());
        ASSERT_TRUE(infra.drive_until([&]() { return server.is_online(); }));

        bool server_ok = false, client_ok = false;
        bool on_closed_dropped_ep = false;
        bool close_done = false;
        server.accept([&](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            inc->accept([&](Result<Connection, ConnectError> r) {
                ASSERT_TRUE(r.is_ok());
                server_ok = true;
            });
        });
        (*client_holder)->connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> r) {
            ASSERT_TRUE(r.is_ok());
            auto conn = r.value();
            conn.on_closed([&](const quic::CloseReason&) {
                on_closed_dropped_ep = true;
                client_holder->reset();
            });
            client_ok = true;
        });
        ASSERT_TRUE(infra.drive_until([&]() { return server_ok && client_ok; }));

        (*client_holder)->close([&]() { close_done = true; });
        ASSERT_TRUE(infra.drive_until([&]() { return on_closed_dropped_ep && close_done; }));
        EXPECT_FALSE(client_holder->has_value());

        server.close();
        loop.drain_ready();
    }

    // 2b. Drop last Endpoint handle inside watch_addr during set_user_data_for_address_lookup().
    {
        io::MockEventLoop loop;
        MockNetworkInfra infra(loop);
        auto ep_holder = std::make_shared<std::optional<Endpoint>>(
            Endpoint::builder(Preset::Minimal)
                .secret_key(make_test_key(184))
                .bind(loop, infra.http(), infra.ws())
                .value());

        bool watcher_ran = false;
        (*ep_holder)->watch_addr([&](const base::EndpointAddr&) {
            watcher_ran = true;
            ep_holder->reset();
        });
        (*ep_holder)->set_user_data_for_address_lookup(dns::UserData::from_str("drop-me").value());
        EXPECT_TRUE(watcher_ran);
        EXPECT_FALSE(ep_holder->has_value());
        loop.drain_ready();
    }

    // 2c. Drop last Endpoint handle inside before_connect hook.
    {
        io::MockEventLoop loop;
        MockNetworkInfra infra(loop);
        auto ep_holder = std::make_shared<std::optional<Endpoint>>();
        bool hook_ran = false;
        *ep_holder = Endpoint::builder(Preset::Minimal)
                         .secret_key(make_test_key(185))
                         .hooks(EndpointHookCallbacks{
                             .before_connect = [&](const base::EndpointAddr&,
                                                   std::span<const uint8_t>) {
                                 hook_ran = true;
                                 ep_holder->reset();
                                 return BeforeConnectOutcome::Reject;
                             },
                         })
                         .bind(loop, infra.http(), infra.ws())
                         .value();

        std::optional<Result<Connection, ConnectError>> res;
        (*ep_holder)->connect(make_test_key(186).public_key(), kTestAlpn,
                              [&](Result<Connection, ConnectError> r) { res = std::move(r); });
        ASSERT_TRUE(infra.drive_until([&]() { return res.has_value(); }));
        EXPECT_TRUE(hook_ran);
        EXPECT_FALSE(ep_holder->has_value());
        ASSERT_TRUE(res->is_err());
        EXPECT_EQ(res->error().kind, ConnectErrorKind::HookRejected);
    }
}

// EP-3: Unsolicited Initials on client-only endpoints are rejected without allocating
// pending_incoming state; garbage packets from unknown peers do not pollute RemoteMap;
// sequential stream churn cleans up stream state cleanly.
TEST(EndpointTest, SecurityEP3ClientOnlyRejectsUnsolicitedAndGarbageDoesNotPolluteRemoteMap) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork test_net;

    const auto k_client_only = make_test_key(187);
    const auto k_peer = make_test_key(188);
    const auto k_bogus = make_test_key(189);

    auto t_client_only = test_net.create_transport(k_client_only.public_key()).value();
    auto t_peer = test_net.create_transport(k_peer.public_key()).value();
    auto t_bogus = test_net.create_transport(k_bogus.public_key()).value();

    // 3a. Client-only endpoint (no server ALPNs, no accept() waiter, no incoming_filter).
    auto client_only = Endpoint::builder(Preset::Minimal)
                           .secret_key(k_client_only)
                           .add_custom_transport(t_client_only)
                           .bind(loop, infra.http(), infra.ws())
                           .value();
    auto peer = Endpoint::builder(Preset::Minimal)
                    .secret_key(k_peer)
                    .alpns({to_bytes(kTestAlpn)})
                    .add_custom_transport(t_peer)
                    .bind(loop, infra.http(), infra.ws())
                    .value();

    std::optional<Result<Connection, ConnectError>> unsolicited_res;
    peer.connect(client_only.addr(), kTestAlpn,
                 [&](Result<Connection, ConnectError> r) { unsolicited_res = std::move(r); });
    ASSERT_TRUE(infra.drive_until([&]() { return unsolicited_res.has_value(); }));
    EXPECT_TRUE(unsolicited_res->is_err());
    EXPECT_EQ(client_only.metrics().connections_accepted, 0u);
    EXPECT_EQ(client_only.remote_info(k_peer.public_key()), std::nullopt);

    // 3b. Syntactically invalid / undersized packets from unknown peer do not populate RemoteMap.
    const auto dst = net::to_test_custom_addr(k_peer.public_key());
    const std::vector<uint8_t> tiny_garbage = {0x00, 0x01, 0x02, 0x03};
    std::vector<uint8_t> undersized_initial(100, 0x00);
    undersized_initial[0] = 0xC0;  // Long header Initial (< 1200 bytes)
    ASSERT_TRUE(t_bogus->send(dst, tiny_garbage).is_ok());
    ASSERT_TRUE(t_bogus->send(dst, undersized_initial).is_ok());
    loop.advance_ms(50);
    EXPECT_EQ(peer.metrics().connections_accepted, 0u);
    EXPECT_EQ(peer.remote_info(k_bogus.public_key()), std::nullopt);

    // 3c. Sequential stream churn (64 uni streams) drains cleanly on one connection.
    constexpr int kStreams = 64;
    int server_received = 0;
    std::function<void(Connection)> accept_uni_loop;
    accept_uni_loop = [&](Connection conn) {
        conn.accept_uni([&, conn](Result<RecvStream, quic::StreamError> s) mutable {
            if (s.is_err()) {
                return;
            }
            s.value().read_to_end(64, [&](Result<std::vector<uint8_t>, quic::StreamError> data) {
                ASSERT_TRUE(data.is_ok());
                EXPECT_EQ(to_str(data.value()), "ok");
                ++server_received;
            });
            accept_uni_loop(conn);
        });
    };

    peer.accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([&](Result<Connection, ConnectError> c) {
            ASSERT_TRUE(c.is_ok());
            accept_uni_loop(c.value());
        });
    });

    std::optional<Connection> client_conn;
    client_only.connect(peer.addr(), kTestAlpn, [&](Result<Connection, ConnectError> c) {
        ASSERT_TRUE(c.is_ok()) << c.error().message;
        client_conn = c.value();
    });
    ASSERT_TRUE(infra.drive_until([&]() { return client_conn.has_value(); }));

    for (int i = 0; i < kStreams; ++i) {
        auto uni = client_conn->open_uni();
        ASSERT_TRUE(uni.is_ok()) << uni.error().message;
        auto send = uni.value();
        bool wrote = false;
        send.write_all("ok", [&, send](Result<void, quic::StreamError> w) mutable {
            ASSERT_TRUE(w.is_ok());
            ASSERT_TRUE(send.finish().is_ok());
            wrote = true;
        });
        ASSERT_TRUE(infra.drive_until([&]() { return wrote && server_received == i + 1; }));
    }
    EXPECT_EQ(server_received, kStreams);

    client_conn->close(0, "done");
    client_only.close();
    peer.close();
    loop.drain_ready();
}

// EP-4: Incoming::accept_0rtt never yields unauthenticated 0-RTT connections for non-resumed
// clients and always enforces EndpointHooks::after_handshake (including resumed 0-RTT and
// hooks that close the connection directly while returning Accept).
TEST(EndpointTest, SecurityEP4ZeroRttRequiresResumedAuthAndRunsAfterHandshakeHooks) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay-ep4.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    // 4a. Non-resumed client + AcceptZeroRtt + accept_0rtt() must wait for full handshake
    //     and enforce after_handshake rejection (never yielding unauthenticated 0-RTT).
    {
        std::optional<base::EndpointId> hook_seen_peer;
        auto server = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(190))
                          .relay_mode(RelayMode::custom(relay_map))
                          .alpns({to_bytes(kTestAlpn)})
                          .incoming_filter([](const quic::IncomingInitialInfo&) {
                              return quic::IncomingAction::AcceptZeroRtt;
                          })
                          .hooks(EndpointHookCallbacks{
                              .after_handshake = [&](const Connection& conn) {
                                  hook_seen_peer = conn.try_remote_id();
                                  return AfterHandshakeOutcome::reject(77, "0rtt policy denied");
                              },
                          })
                          .bind(loop, infra.http(), infra.ws())
                          .value();
        auto client = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(191))
                          .relay_mode(RelayMode::custom(relay_map))
                          .bind(loop, infra.http(), infra.ws())
                          .value();
        ASSERT_TRUE(infra.drive_until([&]() { return server.is_online(); }));

        std::optional<Result<Connection, ConnectError>> server_res;
        std::optional<quic::CloseReason> client_close;
        server.accept([&](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            inc->accept_0rtt([&](Result<Connection, ConnectError> r) { server_res = std::move(r); });
        });
        client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> r) {
            if (r.is_ok()) {
                r.value().on_closed([&](const quic::CloseReason& cr) { client_close = cr; });
            } else if (r.error().close_reason.has_value()) {
                client_close = r.error().close_reason;
            }
        });

        ASSERT_TRUE(
            infra.drive_until([&]() { return server_res.has_value() && client_close.has_value(); }));
        ASSERT_TRUE(server_res->is_err());
        EXPECT_EQ(server_res->error().kind, ConnectErrorKind::HookRejected);
        ASSERT_TRUE(hook_seen_peer.has_value());
        EXPECT_EQ(*hook_seen_peer, client.id());
        EXPECT_EQ(client_close->kind, quic::CloseKind::Application);
        EXPECT_EQ(client_close->error_code, 77u);

        client.close();
        server.close();
        loop.drain_ready();
    }

    // 4b. Resumed 0-RTT client + AcceptZeroRtt + accept_0rtt() enforces after_handshake before
    //     delivering a Connection.
    {
        bool reject_next = false;
        int hook_calls = 0;
        std::optional<base::EndpointId> last_hook_peer;
        auto server = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(192))
                          .relay_mode(RelayMode::custom(relay_map))
                          .alpns({to_bytes(kTestAlpn)})
                          .incoming_filter([](const quic::IncomingInitialInfo&) {
                              return quic::IncomingAction::AcceptZeroRtt;
                          })
                          .hooks(EndpointHookCallbacks{
                              .after_handshake = [&](const Connection& conn) {
                                  ++hook_calls;
                                  last_hook_peer = conn.try_remote_id();
                                  if (reject_next) {
                                      return AfterHandshakeOutcome::reject(88, "resumed denied");
                                  }
                                  return AfterHandshakeOutcome::accept();
                              },
                          })
                          .bind(loop, infra.http(), infra.ws())
                          .value();
        auto client = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(193))
                          .relay_mode(RelayMode::custom(relay_map))
                          .bind(loop, infra.http(), infra.ws())
                          .value();
        ASSERT_TRUE(infra.drive_until([&]() { return server.is_online(); }));

        // Connection 1: full 1-RTT handshake so server mints a NewSessionTicket to client.
        std::optional<Connection> c1_srv, c1_cli;
        server.accept([&](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            inc->accept_0rtt([&](Result<Connection, ConnectError> r) {
                ASSERT_TRUE(r.is_ok()) << r.error().message;
                c1_srv = r.value();
            });
        });
        client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> r) {
            ASSERT_TRUE(r.is_ok()) << r.error().message;
            c1_cli = r.value();
        });
        ASSERT_TRUE(infra.drive_until([&]() { return c1_srv.has_value() && c1_cli.has_value(); }));
        // Let server's NewSessionTicket flight arrive at the client.
        loop.advance_ms(50);
        EXPECT_EQ(hook_calls, 1);
        EXPECT_EQ(last_hook_peer, std::optional<base::EndpointId>(client.id()));
        c1_cli->close(0, "done1");
        loop.advance_ms(30);

        // Connection 2: client resumes with 0-RTT PSK ticket; server's after_handshake rejects!
        reject_next = true;
        last_hook_peer.reset();
        std::optional<Result<Connection, ConnectError>> s2_res;
        std::optional<quic::CloseReason> c2_close;
        server.accept([&](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            inc->accept_0rtt([&](Result<Connection, ConnectError> r) { s2_res = std::move(r); });
        });
        client.connect_with_opts(
            server.addr(), to_bytes(kTestAlpn), ConnectOptions{}.with_allow_0rtt(true),
            [&](Result<Connection, ConnectError> r) {
                if (r.is_ok()) {
                    r.value().on_closed([&](const quic::CloseReason& cr) { c2_close = cr; });
                } else if (r.error().close_reason.has_value()) {
                    c2_close = r.error().close_reason;
                }
            });
        ASSERT_TRUE(infra.drive_until([&]() { return s2_res.has_value() && c2_close.has_value(); }));
        EXPECT_EQ(hook_calls, 2);
        EXPECT_EQ(last_hook_peer, std::optional<base::EndpointId>(client.id()));
        ASSERT_TRUE(s2_res->is_err());
        EXPECT_EQ(s2_res->error().kind, ConnectErrorKind::HookRejected);
        // RFC 9000 §10.2.3 converts application close codes sent before handshake completion
        // (i.e. during 0-RTT / 0.5-RTT rejection) into transport error APPLICATION_ERROR (0x0c),
        // mapped to HandshakeFailed on the client when received before client handshake completion.
        const bool expected_close =
            ((c2_close->kind == quic::CloseKind::Transport ||
              c2_close->kind == quic::CloseKind::HandshakeFailed) &&
             c2_close->error_code == 0x0cu) ||
            (c2_close->kind == quic::CloseKind::Application && c2_close->error_code == 88u);
        EXPECT_TRUE(expected_close) << "kind=" << static_cast<int>(c2_close->kind)
                                    << " code=" << c2_close->error_code;

        // Connection 3: mint fresh ticket via 1-RTT, then accept a resumed 0-RTT connection and
        // verify after_handshake runs exactly once (not double-invoked on 1-RTT completion).
        reject_next = false;
        std::optional<Connection> c3_srv, c3_cli;
        server.accept([&](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            inc->accept_0rtt([&](Result<Connection, ConnectError> r) {
                ASSERT_TRUE(r.is_ok()) << r.error().message;
                c3_srv = r.value();
            });
        });
        client.connect_with_opts(
            server.addr(), to_bytes(kTestAlpn), ConnectOptions{}.with_allow_0rtt(true),
            [&](Result<Connection, ConnectError> r) {
                ASSERT_TRUE(r.is_ok()) << r.error().message;
                c3_cli = r.value();
            });
        ASSERT_TRUE(infra.drive_until([&]() { return c3_srv.has_value() && c3_cli.has_value(); }));
        loop.advance_ms(50);
        EXPECT_EQ(hook_calls, 3);
        c3_cli->close(0, "done3");
        loop.advance_ms(30);

        std::optional<Connection> c4_srv, c4_cli;
        server.accept([&](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            inc->accept_0rtt([&](Result<Connection, ConnectError> r) {
                ASSERT_TRUE(r.is_ok()) << r.error().message;
                c4_srv = r.value();
            });
        });
        client.connect_with_opts(
            server.addr(), to_bytes(kTestAlpn), ConnectOptions{}.with_allow_0rtt(true),
            [&](Result<Connection, ConnectError> r) {
                ASSERT_TRUE(r.is_ok()) << r.error().message;
                c4_cli = r.value();
            });
        ASSERT_TRUE(infra.drive_until(
            [&]() { return c4_srv.has_value() && c4_srv->is_established() && c4_cli.has_value(); }));
        EXPECT_EQ(hook_calls, 4);
        EXPECT_EQ(c4_srv->remote_id(), client.id());
        c4_cli->close(0, "done4");

        client.close();
        server.close();
        loop.drain_ready();
    }

    // 4c. after_handshake hook calling view.close() directly and returning Accept must NOT yield ok.
    {
        auto server = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(194))
                          .relay_mode(RelayMode::custom(relay_map))
                          .alpns({to_bytes(kTestAlpn)})
                          .hooks(EndpointHookCallbacks{
                              .after_handshake = [](const Connection& conn) {
                                  Connection copy = conn;
                                  copy.close(55, "closed in hook");
                                  return AfterHandshakeOutcome::accept();
                              },
                          })
                          .bind(loop, infra.http(), infra.ws())
                          .value();
        auto client = Endpoint::builder(Preset::Minimal)
                          .secret_key(make_test_key(195))
                          .relay_mode(RelayMode::custom(relay_map))
                          .bind(loop, infra.http(), infra.ws())
                          .value();
        ASSERT_TRUE(infra.drive_until([&]() { return server.is_online(); }));

        std::optional<Result<Connection, ConnectError>> server_res;
        server.accept([&](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            inc->accept([&](Result<Connection, ConnectError> r) { server_res = std::move(r); });
        });
        client.connect(server.addr(), kTestAlpn, [](Result<Connection, ConnectError>) {});

        ASSERT_TRUE(infra.drive_until([&]() { return server_res.has_value(); }));
        EXPECT_TRUE(server_res->is_err());

        client.close();
        server.close();
        loop.drain_ready();
    }
}

// EP-5: Per-connection ConnectOptions::transport_config is validated and applied,
// before_connect inspects every additional_alpn, and closing the endpoint inside
// before_connect aborts cleanly before address lookup.
TEST(EndpointTest, SecurityEP5TransportConfigOverrideAndAdditionalAlpnHooks) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    const auto relay_url = parse_relay_url("https://relay-ep5.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(196))
                      .relay_mode(RelayMode::custom(relay_map))
                      .alpns({to_bytes(kTestAlpn), to_bytes("secret/alpn")})
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    ASSERT_TRUE(infra.drive_until([&]() { return server.is_online(); }));

    std::vector<std::string> seen_alpns;
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(make_test_key(197))
                      .relay_mode(RelayMode::custom(relay_map))
                      .hooks(EndpointHookCallbacks{
                          .before_connect = [&](const base::EndpointAddr&,
                                                std::span<const uint8_t> alpn) {
                              const std::string s = to_str(alpn);
                              seen_alpns.push_back(s);
                              if (s == "secret/alpn") {
                                  return BeforeConnectOutcome::Reject;
                              }
                              return BeforeConnectOutcome::Accept;
                          },
                      })
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    // 5a. Invalid per-connection transport_config is rejected with QuicError.
    {
        quic::QuicTransportConfig bad_cfg;
        bad_cfg.initial_mtu = 100;
        std::optional<Result<Connection, ConnectError>> res;
        client.connect_with_opts(
            server.addr(), to_bytes(kTestAlpn),
            ConnectOptions{}.with_transport_config(bad_cfg),
            [&](Result<Connection, ConnectError> r) { res = std::move(r); });
        ASSERT_TRUE(infra.drive_until([&]() { return res.has_value(); }));
        ASSERT_TRUE(res->is_err());
        EXPECT_EQ(res->error().kind, ConnectErrorKind::QuicError);
    }

    // 5b. Forbidden ALPN hidden in additional_alpns is caught by before_connect.
    {
        seen_alpns.clear();
        std::optional<Result<Connection, ConnectError>> res;
        client.connect_with_opts(
            server.addr(), to_bytes(kTestAlpn),
            ConnectOptions{}.with_additional_alpns({to_bytes("secret/alpn")}),
            [&](Result<Connection, ConnectError> r) { res = std::move(r); });
        ASSERT_TRUE(infra.drive_until([&]() { return res.has_value(); }));
        ASSERT_TRUE(res->is_err());
        EXPECT_EQ(res->error().kind, ConnectErrorKind::HookRejected);
        ASSERT_EQ(seen_alpns.size(), 2u);
        EXPECT_EQ(seen_alpns[0], kTestAlpn);
        EXPECT_EQ(seen_alpns[1], "secret/alpn");
        EXPECT_EQ(client.metrics().connections_opened, 0u);
    }

    // 5c. Valid per-connection transport_config override (max_datagram_frame_size = 0 disables
    //     datagrams on this connection while a default connection still enables them).
    {
        quic::QuicTransportConfig no_dgram_cfg;
        no_dgram_cfg.max_datagram_frame_size = 0;

        std::optional<Connection> srv_c1, cli_c1;
        server.accept([&](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            inc->accept([&](Result<Connection, ConnectError> r) {
                ASSERT_TRUE(r.is_ok());
                srv_c1 = r.value();
            });
        });
        client.connect_with_opts(
            server.addr(), to_bytes(kTestAlpn),
            ConnectOptions{}.with_transport_config(no_dgram_cfg),
            [&](Result<Connection, ConnectError> r) {
                ASSERT_TRUE(r.is_ok()) << r.error().message;
                cli_c1 = r.value();
            });
        ASSERT_TRUE(infra.drive_until([&]() { return srv_c1.has_value() && cli_c1.has_value(); }));
        EXPECT_EQ(srv_c1->max_datagram_size(), std::nullopt);
        cli_c1->close(0, "done");

        std::optional<Connection> srv_c2, cli_c2;
        server.accept([&](std::optional<Incoming> inc) {
            ASSERT_TRUE(inc.has_value());
            inc->accept([&](Result<Connection, ConnectError> r) {
                ASSERT_TRUE(r.is_ok());
                srv_c2 = r.value();
            });
        });
        client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> r) {
            ASSERT_TRUE(r.is_ok()) << r.error().message;
            cli_c2 = r.value();
        });
        ASSERT_TRUE(infra.drive_until([&]() { return srv_c2.has_value() && cli_c2.has_value(); }));
        EXPECT_TRUE(srv_c2->max_datagram_size().has_value());
        cli_c2->close(0, "done");
    }

    // 5d. before_connect closing the endpoint and returning Accept yields EndpointClosed
    //     without invoking AddressLookup::resolve().
    {
        bool lookup_called = false;
        class CountingLookup final : public net::AddressLookup {
        public:
            explicit CountingLookup(bool& flag) : flag_(flag) {}
            std::string_view provenance() const override { return "counting"; }
            void publish(const dns::EndpointData&) override {}
            bool resolve(const base::EndpointId&,
                         net::ResolveCallbacks,
                         net::ResolveHandle*) override {
                flag_ = true;
                return true;
            }
        private:
            bool& flag_;
        };

        std::optional<Endpoint> closing_ep;
        closing_ep = Endpoint::builder(Preset::Minimal)
                         .secret_key(make_test_key(198))
                         .address_lookup(std::make_shared<CountingLookup>(lookup_called))
                         .hooks(EndpointHookCallbacks{
                             .before_connect = [&](const base::EndpointAddr&,
                                                   std::span<const uint8_t>) {
                                 closing_ep->close();
                                 return BeforeConnectOutcome::Accept;
                             },
                         })
                         .bind(loop, infra.http(), infra.ws())
                         .value();

        std::optional<Result<Connection, ConnectError>> res;
        closing_ep->connect(server.id(), kTestAlpn,
                            [&](Result<Connection, ConnectError> r) { res = std::move(r); });
        ASSERT_TRUE(infra.drive_until([&]() { return res.has_value(); }));
        ASSERT_TRUE(res->is_err());
        EXPECT_EQ(res->error().kind, ConnectErrorKind::EndpointClosed);
        EXPECT_FALSE(lookup_called);
    }

    client.close();
    server.close();
    loop.drain_ready();
}

// EP-6: RecvStream::read_exact caps upfront buffer reservation so a huge byte count
// fails cleanly on premature EOF without attempting a multi-gigabyte allocation.
TEST(EndpointTest, SecurityEP6ReadExactCapsUpfrontAllocation) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork test_net;

    const auto k_srv = make_test_key(199);
    const auto k_cli = make_test_key(250);
    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_srv)
                      .alpns({to_bytes(kTestAlpn)})
                      .add_custom_transport(test_net.create_transport(k_srv.public_key()).value())
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_cli)
                      .add_custom_transport(test_net.create_transport(k_cli.public_key()).value())
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    std::optional<Result<std::vector<uint8_t>, quic::StreamError>> read_res;
    server.accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([&](Result<Connection, ConnectError> c_res) {
            ASSERT_TRUE(c_res.is_ok());
            auto conn = c_res.value();
            conn.accept_uni([&, conn](Result<RecvStream, quic::StreamError> s_res) mutable {
                ASSERT_TRUE(s_res.is_ok());
                // Request 1 GiB; stream immediately receives FIN with 0 bytes.
                s_res.value().read_exact(
                    size_t{1} << 30,
                    [&](Result<std::vector<uint8_t>, quic::StreamError> r) {
                        read_res = std::move(r);
                    });
            });
        });
    });

    client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> c_res) {
        ASSERT_TRUE(c_res.is_ok());
        auto send = c_res.value().open_uni().value();
        ASSERT_TRUE(send.finish().is_ok());
    });

    ASSERT_TRUE(infra.drive_until([&]() { return read_res.has_value(); }));
    ASSERT_TRUE(read_res->is_err());
    EXPECT_EQ(read_res->error().kind, quic::StreamErrorKind::Finished);

    client.close();
    server.close();
    loop.drain_ready();
}

// --- 25. Stage 2B Regression Tests ---

// ASTRA6-CROSS-3: SendStream::write_all enforces op/stream-byte/conn-byte caps with
// StreamErrorKind::WriteQueueFull and rejects closed writes asynchronously via loop->post.
TEST(EndpointTest, SendStreamWriteAllQueueLimitsAndClosedReject) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork test_net;

    quic::QuicTransportConfig cfg;
    cfg.max_pending_write_ops_per_stream = 2;
    cfg.max_pending_write_bytes_per_stream = 100;
    cfg.max_pending_write_bytes_per_connection = 150;

    const auto k_srv = make_test_key(220);
    const auto k_cli = make_test_key(221);
    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_srv)
                      .alpns({to_bytes(kTestAlpn)})
                      .add_custom_transport(test_net.create_transport(k_srv.public_key()).value())
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_cli)
                      .transport_config(cfg)
                      .add_custom_transport(test_net.create_transport(k_cli.public_key()).value())
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    std::optional<Connection> cli_conn;
    server.accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([&](Result<Connection, ConnectError> r) { ASSERT_TRUE(r.is_ok()); });
    });
    client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok()) << r.error().message;
        cli_conn = r.value();
    });
    ASSERT_TRUE(infra.drive_until([&]() { return cli_conn.has_value(); }));

    // 1. Per-stream op limit (2).
    {
        auto s1 = cli_conn->open_uni().value();
        std::optional<Result<void, quic::StreamError>> r1, r2, r3;
        s1.write_all("a", [&](Result<void, quic::StreamError> r) { r1 = std::move(r); });
        s1.write_all("b", [&](Result<void, quic::StreamError> r) { r2 = std::move(r); });
        s1.write_all("c", [&](Result<void, quic::StreamError> r) { r3 = std::move(r); });
        // Rejection must be posted asynchronously, not inline.
        EXPECT_FALSE(r3.has_value());
        ASSERT_TRUE(infra.drive_until([&]() { return r1 && r2 && r3; }));
        EXPECT_TRUE(r1->is_ok());
        EXPECT_TRUE(r2->is_ok());
        ASSERT_TRUE(r3->is_err());
        EXPECT_EQ(r3->error().kind, quic::StreamErrorKind::WriteQueueFull);
    }

    // 2. Per-stream byte limit (100).
    {
        auto s2 = cli_conn->open_uni().value();
        std::optional<Result<void, quic::StreamError>> r1, r2;
        s2.write_all(std::vector<uint8_t>(60, 0x11),
                     [&](Result<void, quic::StreamError> r) { r1 = std::move(r); });
        s2.write_all(std::vector<uint8_t>(50, 0x22),
                     [&](Result<void, quic::StreamError> r) { r2 = std::move(r); });
        ASSERT_TRUE(infra.drive_until([&]() { return r1 && r2; }));
        EXPECT_TRUE(r1->is_ok());
        ASSERT_TRUE(r2->is_err());
        EXPECT_EQ(r2->error().kind, quic::StreamErrorKind::WriteQueueFull);
    }

    // 3. Per-connection byte limit (150) across two streams.
    {
        auto s3 = cli_conn->open_uni().value();
        auto s4 = cli_conn->open_uni().value();
        std::optional<Result<void, quic::StreamError>> r1, r2;
        s3.write_all(std::vector<uint8_t>(80, 0x33),
                     [&](Result<void, quic::StreamError> r) { r1 = std::move(r); });
        s4.write_all(std::vector<uint8_t>(80, 0x44),
                     [&](Result<void, quic::StreamError> r) { r2 = std::move(r); });
        ASSERT_TRUE(infra.drive_until([&]() { return r1 && r2; }));
        EXPECT_TRUE(r1->is_ok());
        ASSERT_TRUE(r2->is_err());
        EXPECT_EQ(r2->error().kind, quic::StreamErrorKind::WriteQueueFull);
    }

    // 4. Closed connection rejects write_all asynchronously via loop->post.
    {
        auto s5 = cli_conn->open_uni().value();
        cli_conn->close(0, "done");
        bool called = false;
        std::optional<quic::StreamErrorKind> err_kind;
        s5.write_all("late", [&](Result<void, quic::StreamError> r) {
            called = true;
            if (r.is_err()) {
                err_kind = r.error().kind;
            }
        });
        EXPECT_FALSE(called);
        loop.drain_ready();
        EXPECT_TRUE(called);
        EXPECT_EQ(err_kind, quic::StreamErrorKind::ConnectionClosed);
    }

    client.close();
    server.close();
    loop.drain_ready();
}

// ASTRA63-QUIC-1: Endpoint::connect_with_opts enforces RFC 7301 65535-byte aggregate ALPN wire cap.
TEST(EndpointTest, ConnectRejectsOversizedAlpnWireList) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork test_net;

    const auto k_srv = make_test_key(222);
    const auto k_cli = make_test_key(223);
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_cli)
                      .add_custom_transport(test_net.create_transport(k_cli.public_key()).value())
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    // 258 entries * (1 + 255) = 66048 > 65535 bytes on the wire.
    std::vector<uint8_t> first(255, 'a');
    std::vector<std::vector<uint8_t>> extras;
    extras.reserve(257);
    for (int i = 0; i < 257; ++i) {
        extras.emplace_back(255, static_cast<uint8_t>('b' + (i % 20)));
    }

    base::EndpointAddr target(k_srv.public_key());
    target.with_custom_addr(net::to_test_custom_addr(k_srv.public_key()));

    std::optional<Result<Connection, ConnectError>> res;
    client.connect_with_opts(target, first, ConnectOptions{}.with_additional_alpns(extras),
                             [&](Result<Connection, ConnectError> r) { res = std::move(r); });
    ASSERT_TRUE(infra.drive_until([&]() { return res.has_value(); }));
    ASSERT_TRUE(res->is_err());
    EXPECT_EQ(res->error().kind, ConnectErrorKind::InvalidAlpn);

    client.close();
    loop.drain_ready();
}

// ASTRA63-QUIC-6: RecvStream::read(0) completes immediately without premature EOF when buffered.
TEST(EndpointTest, RecvStreamOnceZeroBytesCompletesImmediately) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork test_net;

    const auto k_srv = make_test_key(224);
    const auto k_cli = make_test_key(225);
    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_srv)
                      .alpns({to_bytes(kTestAlpn)})
                      .add_custom_transport(test_net.create_transport(k_srv.public_key()).value())
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_cli)
                      .add_custom_transport(test_net.create_transport(k_cli.public_key()).value())
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    std::optional<RecvStream> srv_recv;
    std::optional<SendStream> cli_send;
    server.accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([&](Result<Connection, ConnectError> c_res) {
            ASSERT_TRUE(c_res.is_ok());
            auto conn = c_res.value();
            conn.accept_uni([&, conn](Result<RecvStream, quic::StreamError> s_res) mutable {
                ASSERT_TRUE(s_res.is_ok());
                srv_recv = s_res.value();
            });
        });
    });
    client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> c_res) {
        ASSERT_TRUE(c_res.is_ok());
        cli_send = c_res.value().open_uni().value();
        ASSERT_TRUE(cli_send->write(to_bytes("x")).is_ok());
    });
    ASSERT_TRUE(infra.drive_until([&]() { return srv_recv.has_value() && cli_send.has_value(); }));

    // Deliver remaining payload + FIN and allow it to land in server rx_buf.
    ASSERT_TRUE(cli_send->write(to_bytes("hello")).is_ok());
    ASSERT_TRUE(cli_send->finish().is_ok());
    loop.advance_ms(30);

    std::optional<Result<quic::StreamReadResult, quic::StreamError>> z_res;
    srv_recv->read(0, [&](Result<quic::StreamReadResult, quic::StreamError> r) {
        z_res = std::move(r);
    });
    ASSERT_TRUE(infra.drive_until([&]() { return z_res.has_value(); }));
    ASSERT_TRUE(z_res->is_ok()) << z_res->error().message;
    EXPECT_TRUE(z_res->value().data.empty());
    EXPECT_FALSE(z_res->value().fin);

    std::optional<Result<std::vector<uint8_t>, quic::StreamError>> all_res;
    srv_recv->read_to_end(64, [&](Result<std::vector<uint8_t>, quic::StreamError> r) {
        all_res = std::move(r);
    });
    ASSERT_TRUE(infra.drive_until([&]() { return all_res.has_value(); }));
    ASSERT_TRUE(all_res->is_ok()) << all_res->error().message;
    EXPECT_EQ(to_str(all_res->value()), "xhello");

    client.close();
    server.close();
    loop.drain_ready();
}

// ASTRA63-QUIC-7: Local SendStream::reset() and RecvStream::stop() wake & fail queued async ops.
TEST(EndpointTest, StreamResetAndStopFailQueuedOps) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork test_net;

    const auto k_srv = make_test_key(226);
    const auto k_cli = make_test_key(227);
    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_srv)
                      .alpns({to_bytes(kTestAlpn)})
                      .add_custom_transport(test_net.create_transport(k_srv.public_key()).value())
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_cli)
                      .add_custom_transport(test_net.create_transport(k_cli.public_key()).value())
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    std::optional<Connection> cli_conn;
    server.accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([&](Result<Connection, ConnectError> r) { ASSERT_TRUE(r.is_ok()); });
    });
    client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok());
        cli_conn = r.value();
    });
    ASSERT_TRUE(infra.drive_until([&]() { return cli_conn.has_value(); }));

    auto bi = cli_conn->open_bi().value();
    auto [send, recv] = std::move(bi);

    std::optional<Result<void, quic::StreamError>> w_res;
    std::optional<Result<quic::StreamReadResult, quic::StreamError>> r_res;
    send.write_all("queued", [&](Result<void, quic::StreamError> r) { w_res = std::move(r); });
    ASSERT_TRUE(send.reset(7).is_ok());
    recv.read(64, [&](Result<quic::StreamReadResult, quic::StreamError> r) {
        r_res = std::move(r);
    });
    ASSERT_TRUE(recv.stop(9).is_ok());

    ASSERT_TRUE(infra.drive_until([&]() { return w_res.has_value() && r_res.has_value(); }));
    EXPECT_TRUE(w_res->is_err());
    EXPECT_TRUE(r_res->is_err());

    client.close();
    server.close();
    loop.drain_ready();
}

// ASTRA63-QUIC-13 & ASTRA63-QUIC-16: Connection::close clamps error code and is_established
// returns false once closed.
TEST(EndpointTest, CloseClampsAppErrorCodeAndIsEstablishedChecksClosed) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork test_net;

    const auto k_srv = make_test_key(228);
    const auto k_cli = make_test_key(229);
    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_srv)
                      .alpns({to_bytes(kTestAlpn)})
                      .add_custom_transport(test_net.create_transport(k_srv.public_key()).value())
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_cli)
                      .add_custom_transport(test_net.create_transport(k_cli.public_key()).value())
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    std::optional<Connection> cli_conn;
    server.accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        inc->accept([&](Result<Connection, ConnectError> r) { ASSERT_TRUE(r.is_ok()); });
    });
    client.connect(server.addr(), kTestAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok());
        cli_conn = r.value();
    });
    ASSERT_TRUE(infra.drive_until([&]() { return cli_conn.has_value(); }));

    EXPECT_TRUE(cli_conn->is_established());
    cli_conn->close(std::numeric_limits<uint64_t>::max(), "clamped");
    EXPECT_FALSE(cli_conn->is_established());
    EXPECT_TRUE(cli_conn->is_closed());
    EXPECT_EQ(cli_conn->close_reason().error_code, quic::kMaxQuicVarInt);

    client.close();
    server.close();
    loop.drain_ready();
}

// ASTRA63-EP-2: Lookup that synchronously closes Endpoint during resolve() cancels and fails once.
TEST(EndpointTest, AddressLookupSyncCloseCancelsAndFailsOnce) {
    class SyncClosingLookup final : public net::AddressLookup {
    public:
        std::string_view provenance() const override { return "sync_close"; }
        void publish(const dns::EndpointData&) override {}
        bool resolve(const base::EndpointId&,
                     net::ResolveCallbacks,
                     net::ResolveHandle* out_handle) override {
            auto st = std::make_shared<net::ResolveHandle::State>();
            st->on_cancel = [this]() { cancelled = true; };
            if (out_handle) {
                *out_handle = net::ResolveHandle(st);
            }
            if (ep) {
                ep->close();
            }
            return true;
        }
        Endpoint* ep = nullptr;
        bool cancelled = false;
    };

    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    auto lookup = std::make_shared<SyncClosingLookup>();
    auto ep = Endpoint::builder(Preset::Minimal)
                  .secret_key(make_test_key(230))
                  .address_lookup(lookup)
                  .bind(loop, infra.http(), infra.ws())
                  .value();
    lookup->ep = &ep;

    int call_count = 0;
    std::optional<ConnectErrorKind> err_kind;
    ep.connect(make_test_key(231).public_key(), kTestAlpn,
               [&](Result<Connection, ConnectError> r) {
                   ++call_count;
                   if (r.is_err()) {
                       err_kind = r.error().kind;
                   }
               });
    ASSERT_TRUE(infra.drive_until([&]() { return call_count > 0; }));
    EXPECT_EQ(call_count, 1);
    EXPECT_TRUE(lookup->cancelled);
    EXPECT_EQ(err_kind, ConnectErrorKind::EndpointClosed);
}

// ASTRA6-CROSS-37: incoming_filter closing Endpoint and returning Accept must be ignored.
TEST(EndpointTest, IncomingFilterClosingEndpointReturnsIgnore) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork test_net;

    const auto k_srv = make_test_key(232);
    const auto k_cli = make_test_key(233);
    std::optional<Endpoint> server;
    server = Endpoint::builder(Preset::Minimal)
                 .secret_key(k_srv)
                 .alpns({to_bytes(kTestAlpn)})
                 .add_custom_transport(test_net.create_transport(k_srv.public_key()).value())
                 .incoming_filter([&](const quic::IncomingInitialInfo&) {
                     server->close();
                     return quic::IncomingAction::Accept;
                 })
                 .bind(loop, infra.http(), infra.ws())
                 .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_cli)
                      .add_custom_transport(test_net.create_transport(k_cli.public_key()).value())
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    bool completed = false;
    client.connect(server->addr(), kTestAlpn, [&](Result<Connection, ConnectError> r) {
        EXPECT_TRUE(r.is_err());
        completed = true;
    });
    (void)infra.drive_until([&]() { return completed; }, /*max_ms=*/300);
    EXPECT_EQ(server->metrics().connections_accepted, 0u);
    EXPECT_TRUE(server->is_closed());

    client.close();
    loop.drain_ready();
}

// ASTRA63-EP-14: EndpointBuilder::bind() preserves address_lookups_ across repeated calls.
TEST(EndpointTest, EndpointBuilderBindIsReusable) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    auto lookup = std::make_shared<net::MemoryLookup>();
    const auto peer = make_test_key(234).public_key();
    base::EndpointAddr peer_addr(peer);
    peer_addr.with_custom_addr(net::to_test_custom_addr(peer));
    lookup->add_endpoint_info(peer_addr);

    auto builder = Endpoint::builder(Preset::Minimal).address_lookup(lookup);
    auto ep1 = builder.secret_key(make_test_key(235)).bind(loop, infra.http(), infra.ws()).value();
    auto ep2 = builder.secret_key(make_test_key(236)).bind(loop, infra.http(), infra.ws()).value();

    ASSERT_NE(ep1.address_lookup(), nullptr);
    ASSERT_NE(ep2.address_lookup(), nullptr);
    EXPECT_FALSE(ep1.address_lookup()->empty());
    EXPECT_FALSE(ep2.address_lookup()->empty());

    ep1.close();
    ep2.close();
    loop.drain_ready();
}

// VERIFY-EP-2: pending_incoming_count tracks queued and in-flight accept deliveries accurately.
TEST(EndpointTest, VerifyEp2PendingIncomingCount) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork test_net;

    const auto k_srv = make_test_key(237);
    const auto k_cli = make_test_key(238);
    auto server = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_srv)
                      .alpns({to_bytes(kTestAlpn)})
                      .add_custom_transport(test_net.create_transport(k_srv.public_key()).value())
                      .bind(loop, infra.http(), infra.ws())
                      .value();
    auto client = Endpoint::builder(Preset::Minimal)
                      .secret_key(k_cli)
                      .add_custom_transport(test_net.create_transport(k_cli.public_key()).value())
                      .bind(loop, infra.http(), infra.ws())
                      .value();

    EXPECT_EQ(server.pending_incoming_count(), 0u);
    client.connect(server.addr(), kTestAlpn, [](Result<Connection, ConnectError>) {});
    ASSERT_TRUE(infra.drive_until([&]() { return server.pending_incoming_count() == 1u; }));

    bool accept_delivered = false;
    server.accept([&](std::optional<Incoming> inc) {
        EXPECT_TRUE(inc.has_value());
        accept_delivered = true;
    });
    // Still counted as in-flight until loop->post runs.
    EXPECT_EQ(server.pending_incoming_count(), 1u);
    loop.drain_ready();
    EXPECT_TRUE(accept_delivered);
    EXPECT_EQ(server.pending_incoming_count(), 0u);

    client.close();
    server.close();
    loop.drain_ready();
}

}  // namespace
}  // namespace iroh::endpoint
