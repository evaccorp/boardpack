#include "iroh/endpoint/endpoint.hpp"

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
#include "iroh/io/event_loop.hpp"
#include "iroh/net/routing/biased_rtt_path_selector.hpp"
#include "iroh/net/routing/test_transport.hpp"
#include "iroh/relay/relay_map.hpp"
#include "tests/endpoint/mock_infra.hpp"

namespace iroh::endpoint {
namespace {

using testing::MockNetworkInfra;
using testing::MockRelayConfig;
using testing::make_test_key;
using testing::parse_relay_url;

constexpr std::string_view kEchoAlpn = "test/echo";

std::vector<uint8_t> to_bytes(std::string_view s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}

std::string to_str(std::span<const uint8_t> bytes) {
    return std::string(bytes.begin(), bytes.end());
}

base::EndpointAddr custom_only_addr(const base::EndpointId& id) {
    base::EndpointAddr addr(id);
    addr.with_custom_addr(net::to_test_custom_addr(id));
    return addr;
}

bool is_custom_selected(const Connection& conn) {
    for (const auto& p : conn.paths()) {
        if (p.is_selected && p.transport_addr.has_value() && p.transport_addr->is_custom() &&
            p.transport_addr->as_custom().id() == net::kTestTransportId) {
            return true;
        }
    }
    return false;
}

bool is_relay_selected(const Connection& conn) {
    for (const auto& p : conn.paths()) {
        if (p.is_selected && p.is_relay()) {
            return true;
        }
    }
    return false;
}

void install_echo_accept_loop(Endpoint server) {
    auto loop_fn = std::make_shared<std::function<void()>>();
    *loop_fn = [server, loop_fn]() mutable {
        server.accept([server, loop_fn](std::optional<Incoming> inc) mutable {
            if (!inc.has_value()) {
                return;
            }
            inc->accept([](Result<Connection, ConnectError> c_res) {
                if (c_res.is_err()) {
                    return;
                }
                auto conn = c_res.value();
                conn.accept_bi(
                    [conn](Result<std::pair<SendStream, RecvStream>, quic::StreamError> bi) mutable {
                        if (bi.is_err()) {
                            return;
                        }
                        auto [send, recv] = std::move(bi.value());
                        recv.read_to_end(
                            4096,
                            [send](Result<std::vector<uint8_t>, quic::StreamError> data) mutable {
                                if (data.is_err()) {
                                    return;
                                }
                                send.write_all(
                                    std::move(data.value()),
                                    [send](Result<void, quic::StreamError> w) mutable {
                                        if (w.is_ok()) {
                                            (void)send.finish();
                                        }
                                    });
                            });
                    });
            });
            (*loop_fn)();
        });
    };
    (*loop_fn)();
}

bool verify_echo(MockNetworkInfra& infra, Connection conn, std::string_view msg) {
    auto bi = conn.open_bi();
    if (bi.is_err()) {
        return false;
    }
    auto [send, recv] = std::move(bi.value());
    std::optional<std::string> reply;
    send.write_all(msg, [send, recv, &reply](Result<void, quic::StreamError> w) mutable {
        ASSERT_TRUE(w.is_ok()) << w.error().message;
        ASSERT_TRUE(send.finish().is_ok());
        recv.read_to_end(1024, [&reply](Result<std::vector<uint8_t>, quic::StreamError> r) {
            ASSERT_TRUE(r.is_ok()) << r.error().message;
            reply = to_str(r.value());
        });
    });
    if (!infra.drive_until([&]() { return reply.has_value(); })) {
        return false;
    }
    EXPECT_EQ(*reply, msg);
    return *reply == msg;
}

// --- 1. Port of test_transport.rs::test_custom_transport_only ---

TEST(TestTransportEndpointTest, TestCustomTransportOnly) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork network;

    const auto s1 = make_test_key(200);
    const auto s2 = make_test_key(201);
    auto t1 = network.create_transport(s1.public_key()).value();
    auto t2 = network.create_transport(s2.public_key()).value();

    auto ep1 = Endpoint::builder(Preset::Minimal)
                   .secret_key(s1)
                   .relay_mode(RelayMode::disabled())
                   .add_custom_transport(t1)
                   .bind(loop, infra.http(), infra.ws())
                   .value();
    auto ep2 = Endpoint::builder(Preset::Minimal)
                   .secret_key(s2)
                   .relay_mode(RelayMode::disabled())
                   .alpns({to_bytes(kEchoAlpn)})
                   .add_custom_transport(t2)
                   .bind(loop, infra.http(), infra.ws())
                   .value();

    install_echo_accept_loop(ep2);

    std::optional<Connection> client_conn;
    ep1.connect(custom_only_addr(s2.public_key()), kEchoAlpn,
                [&](Result<Connection, ConnectError> c_res) {
                    ASSERT_TRUE(c_res.is_ok()) << c_res.error().message;
                    client_conn = c_res.value();
                });

    ASSERT_TRUE(infra.drive_until([&]() { return client_conn.has_value(); }));
    const auto paths = client_conn->paths();
    ASSERT_EQ(paths.size(), 1u);
    EXPECT_TRUE(is_custom_selected(*client_conn));
    EXPECT_TRUE(verify_echo(infra, *client_conn, "custom only"));

    client_conn->close(0, "done");
    ep1.close();
    ep2.close();
    loop.drain_ready();
}

// --- 2. Port of test_transport.rs::test_custom_transport_local_addr ---

TEST(TestTransportEndpointTest, TestCustomTransportLocalAddr) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork network;

    const auto s1 = make_test_key(202);
    const auto s2 = make_test_key(203);
    auto t1 = network.create_transport(s1.public_key()).value();
    auto t2 = network.create_transport(s2.public_key()).value();

    auto ep1 = Endpoint::builder(Preset::Minimal)
                   .secret_key(s1)
                   .relay_mode(RelayMode::disabled())
                   .add_custom_transport(t1)
                   .bind(loop, infra.http(), infra.ws())
                   .value();
    auto ep2 = Endpoint::builder(Preset::Minimal)
                   .secret_key(s2)
                   .relay_mode(RelayMode::disabled())
                   .alpns({to_bytes(kEchoAlpn)})
                   .add_custom_transport(t2)
                   .bind(loop, infra.http(), infra.ws())
                   .value();

    std::optional<LocalTransportAddr> observed_local;
    bool server_ok = false, client_ok = false;

    ep2.accept([&](std::optional<Incoming> inc) {
        ASSERT_TRUE(inc.has_value());
        observed_local = inc->local_addr();
        inc->accept([&](Result<Connection, ConnectError> r) {
            ASSERT_TRUE(r.is_ok());
            server_ok = true;
        });
    });

    ep1.connect(custom_only_addr(s2.public_key()), kEchoAlpn,
                [&](Result<Connection, ConnectError> r) {
                    ASSERT_TRUE(r.is_ok()) << r.error().message;
                    client_ok = true;
                });

    ASSERT_TRUE(infra.drive_until([&]() { return server_ok && client_ok; }));
    ASSERT_TRUE(observed_local.has_value());
    EXPECT_EQ(*observed_local, LocalTransportAddr::custom(net::to_test_custom_addr(s2.public_key())));

    ep1.close();
    ep2.close();
    loop.drain_ready();
}

// --- 3. Port of test_transport.rs::test_custom_transport_wins_over_relay ---

TEST(TestTransportEndpointTest, TestCustomTransportWinsOverRelay) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork network;

    const auto relay_url = parse_relay_url("https://relay-custom.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    const auto s1 = make_test_key(204);
    const auto s2 = make_test_key(205);
    auto t1 = network.create_transport(s1.public_key()).value();
    auto t2 = network.create_transport(s2.public_key()).value();

    auto ep1 = Endpoint::builder(Preset::Minimal)
                   .secret_key(s1)
                   .relay_mode(RelayMode::custom(relay_map))
                   .add_custom_transport(t1)
                   .bind(loop, infra.http(), infra.ws())
                   .value();
    auto ep2 = Endpoint::builder(Preset::Minimal)
                   .secret_key(s2)
                   .relay_mode(RelayMode::custom(relay_map))
                   .alpns({to_bytes(kEchoAlpn)})
                   .add_custom_transport(t2)
                   .bind(loop, infra.http(), infra.ws())
                   .value();

    ASSERT_TRUE(infra.drive_until([&]() { return ep1.is_online() && ep2.is_online(); }));
    install_echo_accept_loop(ep2);

    const base::EndpointAddr ep2_addr = ep2.addr();
    ASSERT_FALSE(ep2_addr.relay_urls().empty());
    ASSERT_FALSE(ep2_addr.custom_addrs().empty());

    // Step 1: Connect with relay-only address -> relay path is selected and echoes.
    {
        base::EndpointAddr relay_only(s2.public_key());
        for (const auto& u : ep2_addr.relay_urls()) {
            relay_only.with_relay_url(u);
        }
        std::optional<Connection> conn;
        ep1.connect(relay_only, kEchoAlpn, [&](Result<Connection, ConnectError> r) {
            ASSERT_TRUE(r.is_ok()) << r.error().message;
            conn = r.value();
        });
        ASSERT_TRUE(infra.drive_until([&]() { return conn.has_value(); }));
        EXPECT_TRUE(is_relay_selected(*conn));
        EXPECT_TRUE(verify_echo(infra, *conn, "relay test"));
        conn->close(0, "done with relay test");
        loop.advance_ms(50);
    }

    // Step 2: Connect with BOTH relay + custom addresses -> custom (Primary) wins over relay (Backup)!
    {
        std::optional<Connection> conn;
        ep1.connect(ep2_addr, kEchoAlpn, [&](Result<Connection, ConnectError> r) {
            ASSERT_TRUE(r.is_ok()) << r.error().message;
            conn = r.value();
        });
        ASSERT_TRUE(infra.drive_until([&]() { return conn.has_value(); }));
        EXPECT_TRUE(is_custom_selected(*conn));
        EXPECT_TRUE(verify_echo(infra, *conn, "custom wins over relay"));
        conn->close(0, "done");
    }

    ep1.close();
    ep2.close();
    loop.drain_ready();
}

// --- 4. Custom path selector bias override (demote Custom to Backup -> Relay wins) ---

TEST(TestTransportEndpointTest, PathSelectorBiasOverridePrefersRelayWhenCustomDemoted) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork network;

    const auto relay_url = parse_relay_url("https://relay-bias.example.test/");
    infra.add_relay(MockRelayConfig{.relay_url = relay_url});
    const auto relay_map = relay::RelayMap::from_url(relay_url);

    const auto s1 = make_test_key(206);
    const auto s2 = make_test_key(207);
    auto t1 = network.create_transport(s1.public_key()).value();
    auto t2 = network.create_transport(s2.public_key()).value();

    // Configure custom path selector giving Relay Primary tier and Custom Backup tier with penalty.
    auto selector = net::BiasedRttPathSelector{}
                        .with_bias(net::AddrKind::relay(), net::TransportBias::primary())
                        .with_bias(net::AddrKind::custom(net::kTestTransportId),
                                   net::TransportBias::backup().with_rtt_disadvantage_us(10'000'000));

    auto ep1 = Endpoint::builder(Preset::Minimal)
                   .secret_key(s1)
                   .relay_mode(RelayMode::custom(relay_map))
                   .add_custom_transport(t1)
                   .path_selector(selector)
                   .bind(loop, infra.http(), infra.ws())
                   .value();
    auto ep2 = Endpoint::builder(Preset::Minimal)
                   .secret_key(s2)
                   .relay_mode(RelayMode::custom(relay_map))
                   .alpns({to_bytes(kEchoAlpn)})
                   .add_custom_transport(t2)
                   .bind(loop, infra.http(), infra.ws())
                   .value();

    ASSERT_TRUE(infra.drive_until([&]() { return ep1.is_online() && ep2.is_online(); }));
    install_echo_accept_loop(ep2);

    std::optional<Connection> conn;
    ep1.connect(ep2.addr(), kEchoAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok()) << r.error().message;
        conn = r.value();
    });
    ASSERT_TRUE(infra.drive_until([&]() { return conn.has_value(); }));
    EXPECT_TRUE(is_relay_selected(*conn));
    EXPECT_TRUE(verify_echo(infra, *conn, "relay bias wins"));

    conn->close(0, "done");
    ep1.close();
    ep2.close();
    loop.drain_ready();
}

// --- 5. Multi-endpoint custom transport resolution via TestNetwork::address_lookup ---

TEST(TestTransportEndpointTest, MultiEndpointDialByIdViaTestNetworkLookup) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork network;

    const auto s1 = make_test_key(210);
    const auto s2 = make_test_key(211);
    const auto s3 = make_test_key(212);
    auto t1 = network.create_transport(s1.public_key()).value();
    auto t2 = network.create_transport(s2.public_key()).value();
    auto t3 = network.create_transport(s3.public_key()).value();

    auto ep1 = Endpoint::builder(Preset::Minimal)
                   .secret_key(s1)
                   .add_custom_transport(t1)
                   .address_lookup(network.address_lookup())
                   .bind(loop, infra.http(), infra.ws())
                   .value();
    auto ep2 = Endpoint::builder(Preset::Minimal)
                   .secret_key(s2)
                   .alpns({to_bytes(kEchoAlpn)})
                   .add_custom_transport(t2)
                   .address_lookup(network.address_lookup())
                   .bind(loop, infra.http(), infra.ws())
                   .value();
    auto ep3 = Endpoint::builder(Preset::Minimal)
                   .secret_key(s3)
                   .alpns({to_bytes(kEchoAlpn)})
                   .add_custom_transport(t3)
                   .address_lookup(network.address_lookup())
                   .bind(loop, infra.http(), infra.ws())
                   .value();

    EXPECT_EQ(ep2.addr().custom_addrs(),
              std::vector<base::CustomAddr>{net::to_test_custom_addr(s2.public_key())});
    install_echo_accept_loop(ep2);
    install_echo_accept_loop(ep3);

    // Dial BOTH ep2 and ep3 by EndpointId ONLY via TestNetwork::address_lookup()!
    std::optional<Connection> c2, c3;
    ep1.connect(ep2.id(), kEchoAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok()) << r.error().message;
        c2 = r.value();
    });
    ep1.connect(ep3.id(), kEchoAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok()) << r.error().message;
        c3 = r.value();
    });

    ASSERT_TRUE(infra.drive_until([&]() { return c2.has_value() && c3.has_value(); }));
    EXPECT_TRUE(is_custom_selected(*c2));
    EXPECT_TRUE(is_custom_selected(*c3));
    EXPECT_TRUE(verify_echo(infra, *c2, "hello ep2"));
    EXPECT_TRUE(verify_echo(infra, *c3, "hello ep3"));
    EXPECT_GT(ep1.metrics().send_custom_datagrams, 0u);
    EXPECT_GT(ep1.metrics().recv_custom_datagrams, 0u);

    c2->close(0, "bye");
    c3->close(0, "bye");
    ep1.close();
    ep2.close();
    ep3.close();
    loop.drain_ready();
}

// --- 6. Post-auth RemoteMap, Inactive Fallback, and Garbage-while-active Pinning ---

TEST(TestTransportEndpointTest, CustomTransportPostAuthRemoteMapAndInactiveFallback) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork network;

    const auto s1 = make_test_key(213);
    const auto s2 = make_test_key(214);
    auto t1 = network.create_transport(s1.public_key()).value();
    auto t2 = network.create_transport(s2.public_key()).value();

    class EmptyCountingLookup final : public net::AddressLookup {
    public:
        std::string_view provenance() const override { return "empty_counting"; }
        void publish(const dns::EndpointData&) override {}
        bool resolve(const base::EndpointId&,
                     net::ResolveCallbacks cbs,
                     net::ResolveHandle*) override {
            ++resolve_calls;
            if (cbs.on_complete) {
                cbs.on_complete();
            }
            return true;
        }
        int resolve_calls = 0;
    };

    auto lookup = std::make_shared<EmptyCountingLookup>();
    auto ep1 = Endpoint::builder(Preset::Minimal)
                   .secret_key(s1)
                   .add_custom_transport(t1)
                   .address_lookup(lookup)
                   .bind(loop, infra.http(), infra.ws())
                   .value();
    auto ep2 = Endpoint::builder(Preset::Minimal)
                   .secret_key(s2)
                   .alpns({to_bytes(kEchoAlpn)})
                   .add_custom_transport(t2)
                   .bind(loop, infra.http(), infra.ws())
                   .value();

    install_echo_accept_loop(ep2);

    // 1. Connect with explicit addr -> no pre-auth RemoteMap entry before handshake completes.
    std::optional<Connection> c1;
    ep1.connect(ep2.addr(), kEchoAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok()) << r.error().message;
        c1 = r.value();
    });
    EXPECT_FALSE(ep1.remote_info(ep2.id()).has_value());

    ASSERT_TRUE(infra.drive_until([&]() { return c1.has_value(); }));
    auto info_active = ep1.remote_info(ep2.id());
    ASSERT_TRUE(info_active.has_value());
    ASSERT_FALSE(info_active->addrs.empty());
    EXPECT_EQ(info_active->addrs.front().usage, net::TransportAddrUsage::Active);

    // 2. Close connection -> path transitions to Inactive.
    c1->close(0, "done");
    loop.advance_ms(50);
    auto info_inactive = ep1.remote_info(ep2.id());
    ASSERT_TRUE(info_inactive.has_value());
    ASSERT_FALSE(info_inactive->addrs.empty());
    EXPECT_EQ(info_inactive->addrs.front().usage, net::TransportAddrUsage::Inactive);

    // 3. Connect by ID only: Inactive does NOT short-circuit lookup; after lookup returns
    //    no usable addresses, connect falls back to cached Inactive address and succeeds.
    std::optional<Connection> c2;
    ep1.connect(ep2.id(), kEchoAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok()) << r.error().message;
        c2 = r.value();
    });
    ASSERT_TRUE(infra.drive_until([&]() { return c2.has_value(); }));
    EXPECT_EQ(lookup->resolve_calls, 1);
    EXPECT_TRUE(verify_echo(infra, *c2, "fallback ok"));

    c2->close(0, "done");
    ep1.close();
    ep2.close();
    loop.drain_ready();
}

TEST(TestTransportEndpointTest, CustomTransportUnmappedGarbageWhileActiveConnectionExists) {
    io::MockEventLoop loop;
    MockNetworkInfra infra(loop);
    net::TestNetwork network;

    const auto s1 = make_test_key(215);
    const auto s2 = make_test_key(216);
    const auto s_bad = make_test_key(217);
    auto t1 = network.create_transport(s1.public_key()).value();
    auto t2 = network.create_transport(s2.public_key()).value();
    auto t_bad = network.create_transport(s_bad.public_key()).value();

    auto ep1 = Endpoint::builder(Preset::Minimal)
                   .secret_key(s1)
                   .add_custom_transport(t1)
                   .bind(loop, infra.http(), infra.ws())
                   .value();
    auto ep2 = Endpoint::builder(Preset::Minimal)
                   .secret_key(s2)
                   .alpns({to_bytes(kEchoAlpn)})
                   .add_custom_transport(t2)
                   .bind(loop, infra.http(), infra.ws())
                   .value();
    install_echo_accept_loop(ep2);

    std::optional<Connection> c1;
    ep1.connect(ep2.addr(), kEchoAlpn, [&](Result<Connection, ConnectError> r) {
        ASSERT_TRUE(r.is_ok()) << r.error().message;
        c1 = r.value();
    });
    ASSERT_TRUE(infra.drive_until([&]() { return c1.has_value(); }));

    // Send malformed / unknown-DCID packets from unmapped peer while c1 is active.
    std::vector<uint8_t> short_garbage(32, 0x41);
    std::vector<uint8_t> unknown_initial(1200, 0xC3);
    const auto dst = net::to_test_custom_addr(s2.public_key());
    EXPECT_TRUE(t_bad->send(dst, short_garbage).is_ok());
    EXPECT_TRUE(t_bad->send(dst, unknown_initial).is_ok());
    loop.advance_ms(30);

    // Active connection must remain completely healthy.
    EXPECT_TRUE(verify_echo(infra, *c1, "still alive"));
    EXPECT_EQ(ep2.metrics().connections_accepted, 1u);

    c1->close(0, "done");
    ep1.close();
    ep2.close();
    loop.drain_ready();
}

}  // namespace
}  // namespace iroh::endpoint
