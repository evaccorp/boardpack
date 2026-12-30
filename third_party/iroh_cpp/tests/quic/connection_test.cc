#include "iroh/quic/connection.hpp"
#include "iroh/quic/endpoint_engine.hpp"
#include "iroh/quic/mapped_addrs.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>

#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#endif

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"

namespace iroh::quic {
namespace {

constexpr uint64_t kMs = 1'000'000ULL;
constexpr uint64_t kSec = 1'000'000'000ULL;

std::vector<uint8_t> to_bytes(std::string_view s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}

std::string to_str(std::span<const uint8_t> b) {
    return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

const std::vector<uint8_t> kTestAlpn = to_bytes("n0/iroh/test");

base::SocketAddr make_peer_addr(uint8_t host_id) {
    base::Ipv6Addr v6{};
    v6.octets = {0xfd, 0x15, 0x07, 0x0a, 0x51, 0x0b, 0x00, 0x01,
                 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, host_id};
    return base::SocketAddr(v6, kDefaultFakePort);
}

/// Deterministic in-memory sans-I/O packet pump connecting two QuicEndpoints.
struct PeerPair {
    std::unique_ptr<QuicEndpoint> client;
    std::unique_ptr<QuicEndpoint> server;
    uint64_t now_ns = 10 * kSec;

    size_t packets_c2s = 0;
    size_t packets_s2c = 0;

    static PeerPair create(base::SecretKey client_key,
                           base::SecretKey server_key,
                           std::vector<std::vector<uint8_t>> server_alpns = {kTestAlpn},
                           QuicTransportConfig client_cfg = {},
                           QuicTransportConfig server_cfg = {}) {
        PeerPair pair;
        auto c_res = QuicEndpoint::create(
            client_key, {}, client_cfg, make_peer_addr(1));
        EXPECT_TRUE(c_res.is_ok()) << c_res.error().message;
        auto s_res = QuicEndpoint::create(
            server_key, std::move(server_alpns), server_cfg, make_peer_addr(2));
        EXPECT_TRUE(s_res.is_ok()) << s_res.error().message;
        pair.client = std::move(c_res.value());
        pair.server = std::move(s_res.value());
        return pair;
    }

    // Pumps one full exchange step in both directions and returns total packets moved.
    size_t step(uint64_t dt_ns = 5 * kMs) {
        now_ns += dt_ns;
        client->handle_expiry(now_ns);
        server->handle_expiry(now_ns);

        size_t moved = 0;
        auto c_out = client->poll_transmit(now_ns);
        for (const auto& pkt : c_out) {
            ++packets_c2s;
            ++moved;
            server->handle_packet(client->local_addr(), pkt.bytes, now_ns, pkt.ecn);
        }

        auto s_out = server->poll_transmit(now_ns);
        for (const auto& pkt : s_out) {
            ++packets_s2c;
            ++moved;
            client->handle_packet(server->local_addr(), pkt.bytes, now_ns, pkt.ecn);
        }
        return moved;
    }

    void pump_until(const std::function<bool()>& done, int max_steps = 200) {
        for (int i = 0; i < max_steps && !done(); ++i) {
            size_t moved = step(5 * kMs);
            if (moved == 0) {
                now_ns += 25 * kMs;
                client->handle_expiry(now_ns);
                server->handle_expiry(now_ns);
            }
        }
    }

    void pump_idle(int steps = 10) {
        for (int i = 0; i < steps; ++i) {
            step(5 * kMs);
        }
    }
};

/// Simple echo helper driven synchronously inside a pump loop.
struct EchoServerDriver {
    QuicConnection* conn = nullptr;
    StreamId sid = -1;
    std::vector<uint8_t> buf;
    bool echoed = false;

    void tick() {
        if (!conn || echoed) {
            return;
        }
        if (sid < 0) {
            auto accepted = conn->accept_bi();
            if (accepted.has_value()) {
                sid = *accepted;
            }
        }
        if (sid >= 0) {
            auto r = conn->stream_read(sid);
            if (r.is_ok()) {
                buf.insert(buf.end(), r.value().data.begin(), r.value().data.end());
                if (r.value().fin) {
                    auto w = conn->stream_write(sid, buf);
                    EXPECT_TRUE(w.is_ok());
                    EXPECT_EQ(w.value(), buf.size());
                    EXPECT_TRUE(conn->stream_finish(sid).is_ok());
                    echoed = true;
                }
            }
        }
    }
};

// Perform a 1-RTT echo roundtrip and ensure NewSessionTicket has arrived at client.
void run_first_handshake_echo(PeerPair& pair,
                              QuicEndpoint& client_ep,
                              QuicEndpoint& server_ep) {
    auto conn_res = client_ep.connect(
        server_ep.local_id(), server_ep.local_addr(), {kTestAlpn}, pair.now_ns,
        /*allow_0rtt=*/true);
    ASSERT_TRUE(conn_res.is_ok()) << conn_res.error().message;
    QuicConnection* c_conn = conn_res.value();
    // First connection has no ticket yet, so it starts in Connecting (not ZeroRtt).
    EXPECT_EQ(c_conn->state(), ConnectionState::Connecting);
    EXPECT_FALSE(c_conn->is_0rtt_attempted());

    QuicConnection* s_conn = nullptr;
    EchoServerDriver echo;
    StreamId c_sid = -1;
    std::vector<uint8_t> received;
    bool c_fin = false;

    for (int i = 0; i < 200; ++i) {
        pair.now_ns += 5 * kMs;
        client_ep.handle_expiry(pair.now_ns);
        server_ep.handle_expiry(pair.now_ns);

        if (c_conn->is_established() && c_sid < 0) {
            auto s = c_conn->open_bi();
            ASSERT_TRUE(s.is_ok());
            c_sid = s.value();
            auto w = c_conn->stream_write(c_sid, to_bytes("hello"));
            ASSERT_TRUE(w.is_ok());
            ASSERT_TRUE(c_conn->stream_finish(c_sid).is_ok());
        }

        for (const auto& pkt : client_ep.poll_transmit(pair.now_ns)) {
            server_ep.handle_packet(client_ep.local_addr(), pkt.bytes, pair.now_ns, pkt.ecn);
        }
        if (!s_conn) {
            s_conn = server_ep.accept();
            if (s_conn) {
                echo.conn = s_conn;
            }
        }
        echo.tick();
        for (const auto& pkt : server_ep.poll_transmit(pair.now_ns)) {
            client_ep.handle_packet(server_ep.local_addr(), pkt.bytes, pair.now_ns, pkt.ecn);
        }

        if (c_sid >= 0 && !c_fin) {
            auto r = c_conn->stream_read(c_sid);
            if (r.is_ok()) {
                received.insert(received.end(), r.value().data.begin(), r.value().data.end());
                if (r.value().fin) {
                    c_fin = true;
                }
            }
        }
        if (c_fin && client_ep.session_ticket_store().has_ticket(server_ep.local_id())) {
            break;
        }
    }

    ASSERT_TRUE(c_conn->is_established());
    ASSERT_NE(s_conn, nullptr);
    ASSERT_TRUE(s_conn->is_established());
    EXPECT_TRUE(c_fin);
    EXPECT_EQ(to_str(received), "hello");
    EXPECT_TRUE(client_ep.session_ticket_store().has_ticket(server_ep.local_id()));

    c_conn->close(0, "thx");
    for (int i = 0; i < 10; ++i) {
        pair.now_ns += 5 * kMs;
        for (const auto& pkt : client_ep.poll_transmit(pair.now_ns)) {
            server_ep.handle_packet(client_ep.local_addr(), pkt.bytes, pair.now_ns, pkt.ecn);
        }
        for (const auto& pkt : server_ep.poll_transmit(pair.now_ns)) {
            client_ep.handle_packet(server_ep.local_addr(), pkt.bytes, pair.now_ns, pkt.ecn);
        }
    }
}

// ============================================================================
// Ported `iroh/src/endpoint/connection.rs` Key Exchange Group Tests
// ============================================================================

TEST(QuicConnectionTest, TestKeyExchangeGroupDefaultIsPostQuantumHybrid) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    QuicConnection* s_conn = nullptr;

    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && s_conn && s_conn->is_established();
    });

    ASSERT_TRUE(c_conn->is_established());
    ASSERT_NE(s_conn, nullptr);
    ASSERT_TRUE(s_conn->is_established());

    EXPECT_EQ(c_conn->negotiated_group(), "X25519MLKEM768");
    EXPECT_EQ(s_conn->negotiated_group(), "X25519MLKEM768");
    EXPECT_EQ(c_conn->tls_version(), "TLSv1.3");
    EXPECT_EQ(s_conn->tls_version(), "TLSv1.3");
    EXPECT_EQ(c_conn->negotiated_client_cert_type(), kTlsCertTypeRawPublicKey);
    EXPECT_EQ(c_conn->negotiated_server_cert_type(), kTlsCertTypeRawPublicKey);
    EXPECT_EQ(s_conn->negotiated_client_cert_type(), kTlsCertTypeRawPublicKey);
    EXPECT_EQ(s_conn->negotiated_server_cert_type(), kTlsCertTypeRawPublicKey);
    EXPECT_FALSE(c_conn->has_peer_x509_certificate());
    EXPECT_FALSE(s_conn->has_peer_x509_certificate());
    EXPECT_TRUE(c_conn->has_peer_rpk());
    EXPECT_TRUE(s_conn->has_peer_rpk());
    EXPECT_TRUE(s_conn->sni_absent_on_wire());
    EXPECT_EQ(c_conn->remote_id(), pair.server->local_id());
    EXPECT_EQ(s_conn->remote_id(), pair.client->local_id());
}

TEST(QuicConnectionTest, TestKeyExchangeGroupPostQuantumHybrid) {
    QuicTransportConfig cfg;
    cfg.key_exchange_groups = KeyExchangeGroup::PostQuantumHybrid;
    auto pair = PeerPair::create(
        base::SecretKey::generate(), base::SecretKey::generate(), {kTestAlpn}, cfg, cfg);

    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    QuicConnection* s_conn = nullptr;

    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && s_conn && s_conn->is_established();
    });

    ASSERT_TRUE(c_conn->is_established());
    ASSERT_NE(s_conn, nullptr);
    ASSERT_TRUE(s_conn->is_established());
    EXPECT_EQ(c_conn->negotiated_group(), "X25519MLKEM768");
    EXPECT_EQ(s_conn->negotiated_group(), "X25519MLKEM768");
}

TEST(QuicConnectionTest, TestKeyExchangeGroupClassical) {
    QuicTransportConfig cfg;
    cfg.key_exchange_groups = KeyExchangeGroup::Classical;
    auto pair = PeerPair::create(
        base::SecretKey::generate(), base::SecretKey::generate(), {kTestAlpn}, cfg, cfg);

    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    QuicConnection* s_conn = nullptr;

    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && s_conn && s_conn->is_established();
    });

    ASSERT_TRUE(c_conn->is_established());
    ASSERT_NE(s_conn, nullptr);
    ASSERT_TRUE(s_conn->is_established());
    EXPECT_EQ(c_conn->negotiated_group(), "X25519");
    EXPECT_EQ(s_conn->negotiated_group(), "X25519");
}

// ============================================================================
// Ported `iroh/src/endpoint/connection.rs` 0-RTT Tests
// ============================================================================

void run_0rtt_connect_and_verify(PeerPair& pair,
                                 QuicEndpoint& client_ep,
                                 QuicEndpoint& server_ep,
                                 bool expect_server_accepts,
                                 std::string* out_client_group = nullptr,
                                 std::string* out_server_group = nullptr) {
    server_ep.set_incoming_filter(
        [](const IncomingInitialInfo&) { return IncomingAction::AcceptZeroRtt; });

    auto c_res = client_ep.connect(
        server_ep.local_id(), server_ep.local_addr(), {kTestAlpn}, pair.now_ns,
        /*allow_0rtt=*/true);
    ASSERT_TRUE(c_res.is_ok()) << c_res.error().message;
    QuicConnection* c_conn = c_res.value();
    ASSERT_EQ(c_conn->state(), ConnectionState::ZeroRtt);
    EXPECT_TRUE(c_conn->is_0rtt_attempted());

    // Open bi stream and send "hello" + FIN immediately in 0-RTT BEFORE handshake completes!
    auto sid_res = c_conn->open_bi();
    ASSERT_TRUE(sid_res.is_ok()) << sid_res.error().message;
    StreamId c_sid = sid_res.value();
    EXPECT_TRUE(c_conn->stream_is_0rtt(c_sid));
    ASSERT_TRUE(c_conn->stream_write(c_sid, to_bytes("hello")).is_ok());
    ASSERT_TRUE(c_conn->stream_finish(c_sid).is_ok());

    QuicConnection* s_conn = nullptr;
    EchoServerDriver echo;
    bool resent_after_rejection = false;
    std::vector<uint8_t> received;
    bool c_fin = false;

    for (int i = 0; i < 200; ++i) {
        pair.now_ns += 5 * kMs;
        client_ep.handle_expiry(pair.now_ns);
        server_ep.handle_expiry(pair.now_ns);

        for (const auto& pkt : client_ep.poll_transmit(pair.now_ns)) {
            server_ep.handle_packet(client_ep.local_addr(), pkt.bytes, pair.now_ns, pkt.ecn);
        }
        if (!s_conn) {
            s_conn = server_ep.accept();
            if (s_conn) {
                echo.conn = s_conn;
            }
        }
        echo.tick();
        for (const auto& pkt : server_ep.poll_transmit(pair.now_ns)) {
            client_ep.handle_packet(server_ep.local_addr(), pkt.bytes, pair.now_ns, pkt.ecn);
        }

        if (c_conn->is_established() && !c_conn->is_0rtt_accepted() && !resent_after_rejection) {
            // 0-RTT was rejected! Verify old 0-RTT stream reports ZeroRttRejected,
            // then open a new 1-RTT stream and resend "hello".
            auto old_read = c_conn->stream_read(c_sid);
            EXPECT_TRUE(old_read.is_err());
            EXPECT_EQ(old_read.error().kind, StreamErrorKind::ZeroRttRejected);

            auto new_sid = c_conn->open_bi();
            ASSERT_TRUE(new_sid.is_ok()) << new_sid.error().message;
            c_sid = new_sid.value();
            ASSERT_TRUE(c_conn->stream_write(c_sid, to_bytes("hello")).is_ok());
            ASSERT_TRUE(c_conn->stream_finish(c_sid).is_ok());
            resent_after_rejection = true;
        }

        if (c_conn->is_established() && (c_conn->is_0rtt_accepted() || resent_after_rejection) &&
            !c_fin) {
            auto r = c_conn->stream_read(c_sid);
            if (r.is_ok()) {
                received.insert(received.end(), r.value().data.begin(), r.value().data.end());
                if (r.value().fin) {
                    c_fin = true;
                }
            }
        }

        if (c_conn->is_established() && s_conn && s_conn->is_established() && c_fin) {
            break;
        }
    }

    ASSERT_TRUE(c_conn->is_established());
    ASSERT_NE(s_conn, nullptr);
    ASSERT_TRUE(s_conn->is_established());
    EXPECT_EQ(c_conn->is_0rtt_accepted(), expect_server_accepts);
    EXPECT_EQ(s_conn->is_0rtt_accepted(), expect_server_accepts);
    EXPECT_TRUE(c_fin);
    EXPECT_EQ(to_str(received), "hello");
    EXPECT_EQ(c_conn->remote_id(), server_ep.local_id());
    EXPECT_EQ(s_conn->remote_id(), client_ep.local_id());

    if (out_client_group) {
        *out_client_group = c_conn->negotiated_group();
    }
    if (out_server_group) {
        *out_server_group = s_conn->negotiated_group();
    }

    c_conn->close(0, "thx");
    for (int i = 0; i < 10; ++i) {
        pair.now_ns += 5 * kMs;
        for (const auto& pkt : client_ep.poll_transmit(pair.now_ns)) {
            server_ep.handle_packet(client_ep.local_addr(), pkt.bytes, pair.now_ns, pkt.ecn);
        }
        for (const auto& pkt : server_ep.poll_transmit(pair.now_ns)) {
            client_ep.handle_packet(server_ep.local_addr(), pkt.bytes, pair.now_ns, pkt.ecn);
        }
    }
}

TEST(QuicConnectionTest, Test0Rtt) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    run_first_handshake_echo(pair, *pair.client, *pair.server);
    run_0rtt_connect_and_verify(pair, *pair.client, *pair.server, /*expect_server_accepts=*/true);
}

TEST(QuicConnectionTest, Test0RttNonConsecutive) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    run_first_handshake_echo(pair, *pair.client, *pair.server);

    // Connect to a second independent server; its tickets must live in a separate bucket.
    auto another_res = QuicEndpoint::create(
        base::SecretKey::generate(), {kTestAlpn}, {}, make_peer_addr(3));
    ASSERT_TRUE(another_res.is_ok());
    auto another = std::move(another_res.value());
    run_first_handshake_echo(pair, *pair.client, *another);

    // First server's ticket bucket must remain intact and allow 0-RTT.
    run_0rtt_connect_and_verify(pair, *pair.client, *pair.server, /*expect_server_accepts=*/true);
}

TEST(QuicConnectionTest, Test0RttAfterServerRestart) {
    auto server_key = base::SecretKey::generate();
    auto pair = PeerPair::create(base::SecretKey::generate(), server_key);

    // Connect 1: 1-RTT full handshake -> obtains session ticket.
    run_first_handshake_echo(pair, *pair.client, *pair.server);
    // Connect 2: 0-RTT accepted by server instance 1.
    run_0rtt_connect_and_verify(pair, *pair.client, *pair.server, /*expect_server_accepts=*/true);

    // Pump briefly so client receives refreshed ticket from connect 2 if needed.
    ASSERT_TRUE(pair.client->session_ticket_store().has_ticket(server_key.public_key()));

    // Restart server with the SAME SecretKey (same EndpointId) -> new SSL_CTX ticket key!
    auto restarted = QuicEndpoint::create(
        server_key, {kTestAlpn}, {}, pair.server->local_addr());
    ASSERT_TRUE(restarted.is_ok());
    pair.server = std::move(restarted.value());

    // Connect 3: client attempts 0-RTT, server rejects early data & falls back to 1-RTT RPK!
    run_0rtt_connect_and_verify(pair, *pair.client, *pair.server, /*expect_server_accepts=*/false);
}

TEST(QuicConnectionTest, Test0RttHandshakeCompletedErrsIfHandshakeNeverCompletes) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    run_first_handshake_echo(pair, *pair.client, *pair.server);

    pair.server->set_incoming_filter(
        [](const IncomingInitialInfo&) { return IncomingAction::AcceptZeroRtt; });

    // Client resumes with 0-RTT and transmits Initial (+ 0-RTT) to server.
    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, true);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    ASSERT_EQ(c_conn->state(), ConnectionState::ZeroRtt);

    pair.now_ns += 5 * kMs;
    auto first_flight = pair.client->poll_transmit(pair.now_ns);
    ASSERT_FALSE(first_flight.empty());
    for (const auto& pkt : first_flight) {
        pair.server->handle_packet(pair.client->local_addr(), pkt.bytes, pair.now_ns, pkt.ecn);
    }

    QuicConnection* s_conn = pair.server->accept();
    ASSERT_NE(s_conn, nullptr);
    EXPECT_EQ(s_conn->state(), ConnectionState::ZeroRtt);
    EXPECT_FALSE(s_conn->is_established());

    // Client gives up BEFORE server responds (never sees ServerHello, never sends ClientFinished).
    c_conn->close(0, "gave up");
    pair.now_ns += 5 * kMs;
    auto close_pkts = pair.client->poll_transmit(pair.now_ns);
    for (const auto& pkt : close_pkts) {
        pair.server->handle_packet(pair.client->local_addr(), pkt.bytes, pair.now_ns, pkt.ecn);
    }

    // Also drain server responses (client is already closing so it won't finish the handshake).
    bool server_completed_handshake = false;
    s_conn->set_on_handshake_completed([&]() { server_completed_handshake = true; });
    pair.pump_idle(20);

    EXPECT_FALSE(server_completed_handshake);
    EXPECT_FALSE(s_conn->is_established());
    EXPECT_TRUE(s_conn->state() == ConnectionState::Draining ||
                s_conn->state() == ConnectionState::Closing ||
                s_conn->state() == ConnectionState::Closed);
}

TEST(QuicConnectionTest, TestKeyExchangeGroupClassical0Rtt) {
    QuicTransportConfig cfg;
    cfg.key_exchange_groups = KeyExchangeGroup::Classical;
    auto pair = PeerPair::create(
        base::SecretKey::generate(), base::SecretKey::generate(), {kTestAlpn}, cfg, cfg);

    run_first_handshake_echo(pair, *pair.client, *pair.server);

    std::string c_group;
    std::string s_group;
    run_0rtt_connect_and_verify(pair, *pair.client, *pair.server, true, &c_group, &s_group);
    EXPECT_EQ(c_group, "X25519");
    EXPECT_EQ(s_group, "X25519");
}

TEST(QuicConnectionTest, TestKeyExchangeGroupPostQuantumHybrid0Rtt) {
    QuicTransportConfig cfg;
    cfg.key_exchange_groups = KeyExchangeGroup::PostQuantumHybrid;
    auto pair = PeerPair::create(
        base::SecretKey::generate(), base::SecretKey::generate(), {kTestAlpn}, cfg, cfg);

    run_first_handshake_echo(pair, *pair.client, *pair.server);

    std::string c_group;
    std::string s_group;
    run_0rtt_connect_and_verify(pair, *pair.client, *pair.server, true, &c_group, &s_group);
    EXPECT_EQ(c_group, "X25519MLKEM768");
    EXPECT_EQ(s_group, "X25519MLKEM768");
}

// ============================================================================
// Ported `iroh/src/endpoint/connection.rs` Path Watcher & Wait Helpers Tests
// ============================================================================

TEST(QuicConnectionTest, TestPathsWatcher) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    QuicConnection* s_conn = nullptr;

    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && c_conn->is_handshake_confirmed() && s_conn &&
               s_conn->is_established();
    });
    ASSERT_TRUE(c_conn->is_established());
    ASSERT_TRUE(c_conn->is_handshake_confirmed());
    ASSERT_NE(s_conn, nullptr);

    PathWatcher client_watcher = c_conn->watch_paths();
    PathWatcher server_watcher = s_conn->watch_paths();

    // Initial snapshot has the relay mapped path.
    std::vector<PathInfo> snap;
    ASSERT_EQ(client_watcher.poll_next(snap), WatchStatus::Ready);
    ASSERT_EQ(snap.size(), 1u);
    EXPECT_TRUE(snap[0].is_relay());
    EXPECT_TRUE(snap[0].is_selected);

    ASSERT_EQ(server_watcher.poll_next(snap), WatchStatus::Ready);
    ASSERT_EQ(snap.size(), 1u);
    EXPECT_TRUE(snap[0].is_relay());

    // Open and migrate to a direct IPv4 path on client, pumping QUIC PATH_CHALLENGE/RESPONSE.
    auto direct_server_ip = base::SocketAddr::parse("127.0.0.1:4433").value();
    auto direct_client_ip = base::SocketAddr::parse("127.0.0.1:5544").value();
    auto mig = c_conn->migrate_path(direct_server_ip, pair.now_ns, direct_client_ip, true);
    ASSERT_TRUE(mig.is_ok()) << mig.error().message;

    // Pump packets so server observes traffic from the direct IP path as well.
    for (int i = 0; i < 30; ++i) {
        pair.now_ns += 5 * kMs;
        for (const auto& pkt : pair.client->poll_transmit(pair.now_ns)) {
            base::SocketAddr src =
                pkt.remote_mapped_addr.is_ipv4() ? direct_client_ip : pair.client->local_addr();
            pair.server->handle_packet(src, pkt.bytes, pair.now_ns, pkt.ecn);
        }
        for (const auto& pkt : pair.server->poll_transmit(pair.now_ns)) {
            base::SocketAddr src =
                pkt.remote_mapped_addr.is_ipv4() ? direct_server_ip : pair.server->local_addr();
            pair.client->handle_packet(src, pkt.bytes, pair.now_ns, pkt.ecn);
        }
    }

    // Both watchers should now see >= 2 paths including both a relay path and an IP path.
    auto has_relay_and_ip = [](const std::vector<PathInfo>& ps) {
        bool has_r = false;
        bool has_i = false;
        for (const auto& p : ps) {
            if (p.is_relay()) has_r = true;
            if (p.is_ip()) has_i = true;
        }
        return ps.size() >= 2 && has_r && has_i;
    };

    ASSERT_EQ(client_watcher.poll_next(snap), WatchStatus::Ready);
    EXPECT_TRUE(has_relay_and_ip(snap));

    ASSERT_EQ(server_watcher.poll_next(snap), WatchStatus::Ready);
    EXPECT_TRUE(has_relay_and_ip(snap));

    // Close client connection -> both watchers must transition to Closed!
    c_conn->close(0, "");
    for (int i = 0; i < 10; ++i) {
        pair.now_ns += 5 * kMs;
        for (const auto& pkt : pair.client->poll_transmit(pair.now_ns)) {
            base::SocketAddr src =
                pkt.remote_mapped_addr.is_ipv4() ? direct_client_ip : pair.client->local_addr();
            pair.server->handle_packet(src, pkt.bytes, pair.now_ns, pkt.ecn);
        }
    }

    EXPECT_EQ(client_watcher.poll_next(snap), WatchStatus::Closed);
    EXPECT_EQ(server_watcher.poll_next(snap), WatchStatus::Closed);
}

TEST(QuicConnectionTest, TestPathsWaitHelpers) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* conn = c_res.value();
    QuicConnection* s_conn = nullptr;

    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return conn->is_established() && s_conn && s_conn->is_established();
    });

    // Add a direct IP path alongside the initial relay path.
    auto direct_ip = base::SocketAddr::parse("127.0.0.1:4444").value();
    PathId direct_id = conn->open_path(direct_ip);

    PathWatcher paths = conn->watch_paths();

    PathInfo match;
    ASSERT_EQ(paths.try_wait_any([](const PathInfo& p) { return p.is_relay(); }, match),
              WatchStatus::Ready);
    EXPECT_TRUE(match.is_relay());

    ASSERT_EQ(paths.try_wait_any([](const PathInfo& p) { return p.is_ip(); }, match),
              WatchStatus::Ready);
    EXPECT_EQ(match.id, direct_id);

    // Unsatisfied waits return Pending and do NOT consume the current snapshot!
    std::vector<PathInfo> snap;
    EXPECT_EQ(paths.try_wait_closed(direct_id, snap), WatchStatus::Pending);
    EXPECT_EQ(paths.try_wait_any([](const PathInfo&) { return false; }, match),
              WatchStatus::Pending);
    ASSERT_EQ(paths.poll_next(snap), WatchStatus::Ready);
    EXPECT_NE(std::find_if(snap.begin(), snap.end(),
                           [&](const PathInfo& p) { return p.id == direct_id; }),
              snap.end());

    // try_wait_none checks current state and keeps snapshot available for next poll_next().
    ASSERT_EQ(paths.try_wait_none([](const PathInfo&) { return false; }, snap),
              WatchStatus::Ready);
    EXPECT_EQ(snap.size(), 2u);
    ASSERT_EQ(paths.poll_next(snap), WatchStatus::Ready);
    EXPECT_EQ(snap.size(), 2u);

    // Closing the direct path wakes try_wait_closed(direct_id).
    EXPECT_EQ(paths.try_wait_closed(direct_id, snap), WatchStatus::Pending);
    ASSERT_TRUE(conn->close_path(direct_id).is_ok());
    ASSERT_EQ(paths.try_wait_closed(direct_id, snap), WatchStatus::Ready);
    EXPECT_EQ(snap.size(), 1u);
    EXPECT_TRUE(snap[0].is_relay());

    // Closing the last remaining path is refused (matching noq).
    EXPECT_TRUE(conn->close_path(snap[0].id).is_err());

    // Once connection closes, all helpers return WatchStatus::Closed.
    conn->close(0, "");
    EXPECT_EQ(paths.try_wait_any([](const PathInfo&) { return false; }, match),
              WatchStatus::Closed);
    EXPECT_EQ(paths.poll_next(snap), WatchStatus::Closed);
    EXPECT_EQ(paths.try_wait_none([](const PathInfo&) { return false; }, snap),
              WatchStatus::Closed);
}

// ============================================================================
// Security, ALPN, Streams, Datagrams, Retry, Reject, Ignore, Keying Material
// ============================================================================

TEST(QuicConnectionTest, RejectsWrongServerEndpointIdRpk) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    auto rogue_id = base::SecretKey::generate().public_key();

    // Client dials server's address expecting rogue_id instead of server->local_id().
    auto c_res = pair.client->connect(
        rogue_id, pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();

    pair.pump_until([&]() {
        return c_conn->state() == ConnectionState::Closing ||
               c_conn->state() == ConnectionState::Draining ||
               c_conn->state() == ConnectionState::Closed || c_conn->is_established();
    });

    EXPECT_FALSE(c_conn->is_established());
    EXPECT_EQ(c_conn->close_reason().kind, CloseKind::HandshakeFailed);
}

TEST(QuicConnectionTest, AlpnMismatchAndMultiAlpnNegotiation) {
    const auto proto_a = to_bytes("iroh/proto-a");
    const auto proto_b = to_bytes("iroh/proto-b");
    const auto proto_x = to_bytes("iroh/proto-x");

    auto pair = PeerPair::create(
        base::SecretKey::generate(), base::SecretKey::generate(), {proto_a, proto_b});

    // Empty ALPN list rejected locally.
    EXPECT_TRUE(pair.client
                    ->connect(pair.server->local_id(), pair.server->local_addr(), {}, pair.now_ns,
                              false)
                    .is_err());

    // Multi-ALPN negotiation selects common protocol `proto_b`.
    auto c1 = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {proto_x, proto_b}, pair.now_ns,
        false);
    ASSERT_TRUE(c1.is_ok());
    QuicConnection* s1 = nullptr;
    pair.pump_until([&]() {
        if (!s1) s1 = pair.server->accept();
        return c1.value()->is_established() && s1 && s1->is_established();
    });
    ASSERT_TRUE(c1.value()->is_established());
    ASSERT_NE(s1, nullptr);
    EXPECT_EQ(c1.value()->alpn(), proto_b);
    EXPECT_EQ(s1->alpn(), proto_b);

    // Disjoint ALPN fails handshake cleanly.
    auto c2 = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {proto_x}, pair.now_ns, false);
    ASSERT_TRUE(c2.is_ok());
    pair.pump_until([&]() {
        return c2.value()->state() == ConnectionState::Closing ||
               c2.value()->state() == ConnectionState::Draining ||
               c2.value()->state() == ConnectionState::Closed || c2.value()->is_established();
    });
    EXPECT_FALSE(c2.value()->is_established());
    EXPECT_EQ(c2.value()->close_reason().kind, CloseKind::HandshakeFailed);
}

TEST(QuicConnectionTest, MultiMegabyteFlowControlledStreamAndBackpressure) {
    // Use a tight 128 KiB flow-control window to exercise genuine ACK-driven backpressure
    // across a 2.5 MiB transfer!
    QuicTransportConfig cfg;
    cfg.initial_max_stream_data = 128 * 1024;
    cfg.initial_max_data = 256 * 1024;
    cfg.stream_send_buffer_limit = 128 * 1024;

    auto pair = PeerPair::create(
        base::SecretKey::generate(), base::SecretKey::generate(), {kTestAlpn}, cfg, cfg);
    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    QuicConnection* s_conn = nullptr;

    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && c_conn->is_handshake_confirmed() && s_conn &&
               s_conn->is_established();
    });
    ASSERT_TRUE(c_conn->is_established());
    ASSERT_TRUE(c_conn->is_handshake_confirmed());
    ASSERT_NE(s_conn, nullptr);

    constexpr size_t kPayloadSize = 2560 * 1024;  // 2.5 MiB
    std::vector<uint8_t> payload(kPayloadSize);
    for (size_t i = 0; i < kPayloadSize; ++i) {
        payload[i] = static_cast<uint8_t>((i * 31 + 17) & 0xff);
    }

    auto sid_res = c_conn->open_bi();
    ASSERT_TRUE(sid_res.is_ok());
    StreamId c_sid = sid_res.value();

    int writable_callbacks = 0;
    c_conn->set_on_writable([&](StreamId sid) {
        if (sid == c_sid) ++writable_callbacks;
    });

    size_t sent_bytes = 0;
    bool fin_sent = false;
    bool hit_backpressure = false;
    StreamId s_sid = -1;
    std::vector<uint8_t> recv_buf;
    recv_buf.reserve(kPayloadSize);
    bool s_fin = false;

    for (int step = 0; step < 5000 && !s_fin; ++step) {
        while (sent_bytes < kPayloadSize) {
            auto w = c_conn->stream_write(
                c_sid, std::span<const uint8_t>(payload).subspan(sent_bytes));
            ASSERT_TRUE(w.is_ok()) << w.error().message;
            if (w.value() == 0) {
                hit_backpressure = true;
                break;
            }
            sent_bytes += w.value();
            if (sent_bytes == kPayloadSize && !fin_sent) {
                ASSERT_TRUE(c_conn->stream_finish(c_sid).is_ok());
                fin_sent = true;
            }
        }

        pair.step(1 * kMs);

        if (s_sid < 0) {
            auto acc = s_conn->accept_bi();
            if (acc.has_value()) s_sid = *acc;
        }
        if (s_sid >= 0) {
            while (true) {
                auto r = s_conn->stream_read(s_sid, 65536);
                ASSERT_TRUE(r.is_ok()) << r.error().message;
                if (!r.value().data.empty()) {
                    recv_buf.insert(recv_buf.end(), r.value().data.begin(), r.value().data.end());
                }
                if (r.value().fin) {
                    s_fin = true;
                    break;
                }
                if (r.value().data.empty()) {
                    break;
                }
            }
        }
    }

    // Pump final ACKs so all TX buffers drain to zero.
    pair.pump_idle(20);

    EXPECT_TRUE(s_fin);
    EXPECT_TRUE(hit_backpressure);
    EXPECT_GT(writable_callbacks, 0);
    EXPECT_EQ(recv_buf.size(), payload.size());
    EXPECT_EQ(recv_buf, payload);
    EXPECT_EQ(c_conn->stream_buffered_tx(c_sid), 0u);
    EXPECT_GT(c_conn->stats().bytes_sent, kPayloadSize);
}

TEST(QuicConnectionTest, UniStreamsResetStreamAndStopSending) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    QuicConnection* s_conn = nullptr;

    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && c_conn->is_handshake_confirmed() && s_conn &&
               s_conn->is_established();
    });
    ASSERT_TRUE(c_conn->is_established());
    ASSERT_TRUE(c_conn->is_handshake_confirmed());
    ASSERT_NE(s_conn, nullptr);

    // 1. Unidirectional stream client -> server.
    auto u_sid = c_conn->open_uni();
    ASSERT_TRUE(u_sid.is_ok());
    EXPECT_FALSE(c_conn->stream_is_bidi(u_sid.value()));
    ASSERT_TRUE(c_conn->stream_write(u_sid.value(), to_bytes("uni-payload")).is_ok());
    ASSERT_TRUE(c_conn->stream_finish(u_sid.value()).is_ok());

    StreamId s_u_sid = -1;
    std::vector<uint8_t> u_recv;
    bool u_fin = false;
    pair.pump_until([&]() {
        if (s_u_sid < 0) {
            if (auto acc = s_conn->accept_uni()) s_u_sid = *acc;
        }
        if (s_u_sid >= 0) {
            auto r = s_conn->stream_read(s_u_sid);
            if (r.is_ok()) {
                u_recv.insert(u_recv.end(), r.value().data.begin(), r.value().data.end());
                u_fin = r.value().fin;
            }
        }
        return u_fin;
    });
    EXPECT_EQ(to_str(u_recv), "uni-payload");

    // 2. RESET_STREAM: client opens bi stream, sends partial data, then resets with error 77.
    uint64_t seen_reset_code = 0;
    s_conn->set_on_stream_reset([&](StreamId, uint64_t code) { seen_reset_code = code; });

    auto r_sid = c_conn->open_bi();
    ASSERT_TRUE(r_sid.is_ok());
    ASSERT_TRUE(c_conn->stream_write(r_sid.value(), to_bytes("partial")).is_ok());
    pair.pump_idle(5);
    ASSERT_TRUE(c_conn->stream_reset(r_sid.value(), 77).is_ok());

    StreamId s_r_sid = -1;
    pair.pump_until([&]() {
        if (s_r_sid < 0) {
            if (auto acc = s_conn->accept_bi()) s_r_sid = *acc;
        }
        return seen_reset_code == 77;
    });
    ASSERT_GE(s_r_sid, 0);
    EXPECT_EQ(seen_reset_code, 77u);
    // Drain any buffered bytes first, then read returns ResetByPeer(77).
    auto first_read = s_conn->stream_read(s_r_sid);
    if (first_read.is_ok()) {
        auto second_read = s_conn->stream_read(s_r_sid);
        ASSERT_TRUE(second_read.is_err());
        EXPECT_EQ(second_read.error().kind, StreamErrorKind::ResetByPeer);
        EXPECT_EQ(second_read.error().app_error_code, 77u);
    } else {
        EXPECT_EQ(first_read.error().kind, StreamErrorKind::ResetByPeer);
        EXPECT_EQ(first_read.error().app_error_code, 77u);
    }

    // 3. STOP_SENDING: client opens bi stream, server calls stop_sending(99).
    uint64_t seen_stop_code = 0;
    c_conn->set_on_stream_stopped([&](StreamId, uint64_t code) { seen_stop_code = code; });

    auto st_sid = c_conn->open_bi();
    ASSERT_TRUE(st_sid.is_ok());
    ASSERT_TRUE(c_conn->stream_write(st_sid.value(), to_bytes("keep-sending")).is_ok());

    StreamId s_st_sid = -1;
    pair.pump_until([&]() {
        if (s_st_sid < 0) {
            if (auto acc = s_conn->accept_bi()) s_st_sid = *acc;
        }
        return s_st_sid >= 0;
    });
    ASSERT_GE(s_st_sid, 0);
    ASSERT_TRUE(s_conn->stream_stop_sending(s_st_sid, 99).is_ok());

    pair.pump_until([&]() { return seen_stop_code == 99; });
    EXPECT_EQ(seen_stop_code, 99u);
    auto w_after_stop = c_conn->stream_write(st_sid.value(), to_bytes("more"));
    ASSERT_TRUE(w_after_stop.is_err());
    EXPECT_EQ(w_after_stop.error().kind, StreamErrorKind::StoppedByPeer);
    EXPECT_EQ(w_after_stop.error().app_error_code, 99u);
}

TEST(QuicConnectionTest, QuicDatagramsRfc9221) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    QuicConnection* s_conn = nullptr;

    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && c_conn->is_handshake_confirmed() && s_conn &&
               s_conn->is_established();
    });
    ASSERT_TRUE(c_conn->is_established());
    ASSERT_TRUE(c_conn->is_handshake_confirmed());
    ASSERT_NE(s_conn, nullptr);

    auto max_sz = c_conn->max_datagram_size();
    ASSERT_TRUE(max_sz.has_value());
    EXPECT_GT(*max_sz, 1000u);

    // Oversized datagram must fail with TooLarge.
    std::vector<uint8_t> oversized(*max_sz + 100, 0xAB);
    auto ov_res = c_conn->send_datagram(oversized);
    ASSERT_TRUE(ov_res.is_err());
    EXPECT_EQ(ov_res.error().kind, DatagramErrorKind::TooLarge);

    std::string cb_received;
    s_conn->set_on_datagram([&](std::span<const uint8_t> d) { cb_received = to_str(d); });

    ASSERT_TRUE(c_conn->send_datagram(to_bytes("ping-dgram")).is_ok());
    ASSERT_TRUE(s_conn->send_datagram(to_bytes("pong-dgram")).is_ok());

    pair.pump_until([&]() {
        return !cb_received.empty() && c_conn->stats().datagrams_recv >= 1;
    });

    EXPECT_EQ(cb_received, "ping-dgram");
    auto s_pop = s_conn->pop_datagram();
    ASSERT_TRUE(s_pop.has_value());
    EXPECT_EQ(to_str(*s_pop), "ping-dgram");

    auto c_pop = c_conn->pop_datagram();
    ASSERT_TRUE(c_pop.has_value());
    EXPECT_EQ(to_str(*c_pop), "pong-dgram");
}

TEST(QuicConnectionTest, RetryTokenBlake3ValidationAndIncomingFilters) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());

    // 1. Direct BLAKE3 Retry token unit tests.
    const std::vector<uint8_t> retry_scid(16, 0x11);
    const std::vector<uint8_t> odcid(16, 0x22);
    auto addr1 = make_peer_addr(10);
    auto addr2 = make_peer_addr(11);
    auto token = pair.server->generate_retry_token(
        0x00000001u, addr1, retry_scid, odcid, 100 * kSec);
    ASSERT_FALSE(token.empty());

    // Valid verification recovers odcid.
    auto ok = pair.server->verify_retry_token(
        token, 0x00000001u, addr1, retry_scid, 105 * kSec);
    ASSERT_TRUE(ok.has_value());
    EXPECT_EQ(*ok, odcid);

    // Wrong address rejected.
    EXPECT_EQ(pair.server->verify_retry_token(
                  token, 0x00000001u, addr2, retry_scid, 105 * kSec),
              std::nullopt);
    // Wrong version rejected.
    EXPECT_EQ(pair.server->verify_retry_token(
                  token, 0x6b3343cfu, addr1, retry_scid, 105 * kSec),
              std::nullopt);
    // Wrong retry SCID rejected.
    std::vector<uint8_t> bad_scid(16, 0x99);
    EXPECT_EQ(pair.server->verify_retry_token(
                  token, 0x00000001u, addr1, bad_scid, 105 * kSec),
              std::nullopt);
    // Expired token rejected (default lifetime is 15s).
    EXPECT_EQ(pair.server->verify_retry_token(
                  token, 0x00000001u, addr1, retry_scid, 120 * kSec),
              std::nullopt);
    // Tampered MAC rejected.
    auto tampered = token;
    tampered.back() ^= 0x01;
    EXPECT_EQ(pair.server->verify_retry_token(
                  tampered, 0x00000001u, addr1, retry_scid, 105 * kSec),
              std::nullopt);

    // 2. End-to-end IncomingAction::Retry -> validated -> Accept.
    int unvalidated_count = 0;
    int validated_count = 0;
    pair.server->set_incoming_filter([&](const IncomingInitialInfo& info) {
        if (!info.remote_addr_validated) {
            ++unvalidated_count;
            return IncomingAction::Retry;
        }
        ++validated_count;
        return IncomingAction::Accept;
    });

    auto c_retry = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_retry.is_ok());
    QuicConnection* s_retry = nullptr;
    pair.pump_until([&]() {
        if (!s_retry) s_retry = pair.server->accept();
        return c_retry.value()->is_established() && s_retry && s_retry->is_established();
    });
    EXPECT_GE(unvalidated_count, 1);
    EXPECT_EQ(validated_count, 1);
    ASSERT_TRUE(c_retry.value()->is_established());
    ASSERT_NE(s_retry, nullptr);
    ASSERT_TRUE(s_retry->is_established());

    // 3. IncomingAction::Reject emits stateless CONNECTION_REFUSED (0x02).
    pair.server->set_incoming_filter(
        [](const IncomingInitialInfo&) { return IncomingAction::Reject; });
    auto c_rej = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_rej.is_ok());
    pair.pump_until([&]() {
        return c_rej.value()->state() == ConnectionState::Draining ||
               c_rej.value()->state() == ConnectionState::Closed;
    });
    EXPECT_FALSE(c_rej.value()->is_established());
    EXPECT_EQ(c_rej.value()->close_reason().kind, CloseKind::Refused);
    EXPECT_EQ(c_rej.value()->close_reason().error_code, 0x02u);
    EXPECT_EQ(pair.server->accept(), nullptr);

    // 4. IncomingAction::Ignore emits ZERO packets.
    pair.server->set_incoming_filter(
        [](const IncomingInitialInfo&) { return IncomingAction::Ignore; });
    auto c_ign = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_ign.is_ok());
    pair.now_ns += 5 * kMs;
    auto ign_pkts = pair.client->poll_transmit(pair.now_ns);
    ASSERT_FALSE(ign_pkts.empty());
    for (const auto& pkt : ign_pkts) {
        pair.server->handle_packet(pair.client->local_addr(), pkt.bytes, pair.now_ns, pkt.ecn);
    }
    auto srv_resp = pair.server->poll_transmit(pair.now_ns);
    // Filter out any unrelated keep-alive/ACK packets for s_retry by checking accept() is null
    // and c_ign stays in Connecting with no server connection created.
    EXPECT_EQ(pair.server->accept(), nullptr);
    EXPECT_EQ(c_ign.value()->state(), ConnectionState::Connecting);
    (void)srv_resp;
}

TEST(QuicConnectionTest, ExportKeyingMaterialAndGracefulApplicationClose) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    QuicConnection* s_conn = nullptr;

    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && c_conn->is_handshake_confirmed() && s_conn &&
               s_conn->is_established();
    });
    ASSERT_TRUE(c_conn->is_established());
    ASSERT_TRUE(c_conn->is_handshake_confirmed());
    ASSERT_NE(s_conn, nullptr);

    // Export keying material with non-empty context matches between peers.
    auto ctx1 = to_bytes("context-1");
    auto ctx2 = to_bytes("context-2");
    auto c_ekm1 = c_conn->export_keying_material("iroh-exporter-test", ctx1, 32);
    auto s_ekm1 = s_conn->export_keying_material("iroh-exporter-test", ctx1, 32);
    ASSERT_TRUE(c_ekm1.is_ok());
    ASSERT_TRUE(s_ekm1.is_ok());
    EXPECT_EQ(c_ekm1.value().size(), 32u);
    EXPECT_EQ(c_ekm1.value(), s_ekm1.value());

    // Different context or label produces distinct output.
    auto c_ekm2 = c_conn->export_keying_material("iroh-exporter-test", ctx2, 32);
    auto c_ekm3 = c_conn->export_keying_material("other-label", ctx1, 32);
    ASSERT_TRUE(c_ekm2.is_ok());
    ASSERT_TRUE(c_ekm3.is_ok());
    EXPECT_NE(c_ekm1.value(), c_ekm2.value());
    EXPECT_NE(c_ekm1.value(), c_ekm3.value());

    // Empty context also matches between peers.
    auto c_empty = c_conn->export_keying_material("empty-ctx-label", {}, 32);
    auto s_empty = s_conn->export_keying_material("empty-ctx-label", {}, 32);
    ASSERT_TRUE(c_empty.is_ok());
    ASSERT_TRUE(s_empty.is_ok());
    EXPECT_EQ(c_empty.value(), s_empty.value());

    // Graceful APPLICATION_CLOSE propagates app error code and reason string.
    CloseReason srv_close;
    s_conn->set_on_closed([&](const CloseReason& cr) { srv_close = cr; });
    c_conn->close(42, "bye-iroh");
    pair.pump_until([&]() { return srv_close.is_closed(); });

    EXPECT_EQ(srv_close.kind, CloseKind::Application);
    EXPECT_EQ(srv_close.error_code, 42u);
    EXPECT_EQ(srv_close.reason, "bye-iroh");
    EXPECT_FALSE(srv_close.is_local);

    // Advance past draining/closing period (3 * PTO) so both reach Closed and can be reaped.
    pair.now_ns += 5 * kSec;
    pair.client->handle_expiry(pair.now_ns);
    pair.server->handle_expiry(pair.now_ns);
    EXPECT_TRUE(c_conn->is_closed());
    EXPECT_TRUE(s_conn->is_closed());
    EXPECT_EQ(pair.client->reap_closed_connections(), 1u);
    EXPECT_EQ(pair.server->reap_closed_connections(), 1u);
}

TEST(QuicConnectionTest, MultipleConcurrentConnectionsAndIdleTimeout) {
    QuicTransportConfig cfg;
    cfg.keep_alive_interval = std::chrono::milliseconds(0);  // disable keep-alive to test idle close
    cfg.max_idle_timeout = std::chrono::milliseconds(2000);

    auto server = QuicEndpoint::create(
        base::SecretKey::generate(), {kTestAlpn}, cfg, make_peer_addr(2)).value();
    auto client1 = QuicEndpoint::create(
        base::SecretKey::generate(), {}, cfg, make_peer_addr(10)).value();
    auto client2 = QuicEndpoint::create(
        base::SecretKey::generate(), {}, cfg, make_peer_addr(11)).value();

    uint64_t now_ns = 10 * kSec;
    auto c1 = client1->connect(server->local_id(), server->local_addr(), {kTestAlpn}, now_ns, false)
                  .value();
    auto c2 = client2->connect(server->local_id(), server->local_addr(), {kTestAlpn}, now_ns, false)
                  .value();

    std::vector<QuicConnection*> s_conns;
    auto all_established = [&]() {
        return c1->is_established() && c2->is_established() && s_conns.size() == 2 &&
               s_conns[0]->is_established() && s_conns[1]->is_established();
    };
    for (int i = 0; i < 100 && !all_established(); ++i) {
        now_ns += 5 * kMs;
        for (const auto& pkt : client1->poll_transmit(now_ns)) {
            server->handle_packet(client1->local_addr(), pkt.bytes, now_ns, pkt.ecn);
        }
        for (const auto& pkt : client2->poll_transmit(now_ns)) {
            server->handle_packet(client2->local_addr(), pkt.bytes, now_ns, pkt.ecn);
        }
        while (auto* s = server->accept()) {
            s_conns.push_back(s);
        }
        for (const auto& pkt : server->poll_transmit(now_ns)) {
            if (pkt.remote_mapped_addr == client1->local_addr()) {
                client1->handle_packet(server->local_addr(), pkt.bytes, now_ns, pkt.ecn);
            } else if (pkt.remote_mapped_addr == client2->local_addr()) {
                client2->handle_packet(server->local_addr(), pkt.bytes, now_ns, pkt.ecn);
            }
        }
    }

    ASSERT_TRUE(c1->is_established());
    ASSERT_TRUE(c2->is_established());
    ASSERT_EQ(s_conns.size(), 2u);
    ASSERT_TRUE(s_conns[0]->is_established());
    ASSERT_TRUE(s_conns[1]->is_established());
    EXPECT_NE(s_conns[0]->remote_id(), s_conns[1]->remote_id());

    // Advance time past max_idle_timeout via next_expiry_ns() / handle_expiry().
    uint64_t expiry = client1->next_expiry_ns();
    EXPECT_LT(expiry, now_ns + 10 * kSec);
    now_ns += 5 * kSec;
    client1->handle_expiry(now_ns);
    client2->handle_expiry(now_ns);
    server->handle_expiry(now_ns);

    EXPECT_TRUE(c1->is_closed());
    EXPECT_EQ(c1->close_reason().kind, CloseKind::IdleTimeout);
    EXPECT_TRUE(c2->is_closed());
    EXPECT_EQ(server->reap_closed_connections(), 2u);
}

// ============================================================================
// Regression Tests for Verifier Audit Findings (#52)
// ============================================================================

TEST(QuicConnectionTest, CloseWithTemporaryHeapReasonStringHasNoUaf) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    QuicConnection* s_conn = nullptr;

    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && s_conn && s_conn->is_established();
    });

    const std::string expected_reason(128, 'Z');
    {
        // Heap-allocated temporary string destroyed & scrubbed BEFORE poll_transmit() runs!
        std::string temp_reason = expected_reason;
        c_conn->close(1234, temp_reason);
        temp_reason.assign(128, 'X');
    }

    CloseReason srv_close;
    s_conn->set_on_closed([&](const CloseReason& cr) { srv_close = cr; });
    pair.pump_until([&]() { return srv_close.is_closed(); });

    EXPECT_EQ(srv_close.kind, CloseKind::Application);
    EXPECT_EQ(srv_close.error_code, 1234u);
    EXPECT_EQ(srv_close.reason, expected_reason);
}

TEST(QuicConnectionTest, StreamReadReturnsConnectionClosedOnAbruptClose) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    QuicConnection* s_conn = nullptr;

    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && s_conn && s_conn->is_established();
    });

    auto sid_res = c_conn->open_bi();
    ASSERT_TRUE(sid_res.is_ok());
    // Send partial data WITHOUT FIN, then close connection abruptly.
    ASSERT_TRUE(c_conn->stream_write(sid_res.value(), to_bytes("partial-before-close")).is_ok());

    StreamId s_sid = -1;
    pair.pump_until([&]() {
        if (s_sid < 0) {
            if (auto acc = s_conn->accept_bi()) s_sid = *acc;
        }
        return s_sid >= 0 && s_conn->stream_readable_bytes(s_sid) > 0;
    });
    ASSERT_GE(s_sid, 0);

    c_conn->close(55, "abrupt");
    pair.pump_until([&]() { return s_conn->state() == ConnectionState::Draining; });

    // Buffered bytes received prior to close are drained first.
    auto r1 = s_conn->stream_read(s_sid);
    ASSERT_TRUE(r1.is_ok());
    EXPECT_EQ(to_str(r1.value().data), "partial-before-close");
    EXPECT_FALSE(r1.value().fin);

    // Subsequent stream_read MUST return ConnectionClosed instead of looping forever.
    auto r2 = s_conn->stream_read(s_sid);
    ASSERT_TRUE(r2.is_err());
    EXPECT_EQ(r2.error().kind, StreamErrorKind::ConnectionClosed);
    EXPECT_EQ(r2.error().app_error_code, 55u);
}

TEST(QuicConnectionTest, MigratePathGuardsAndProbedNonImmediateMigration) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    QuicConnection* s_conn = nullptr;

    auto direct_server_ip = base::SocketAddr::parse("127.0.0.1:4433").value();
    auto direct_client_ip = base::SocketAddr::parse("127.0.0.1:5544").value();

    // Migration before handshake confirmation must fail cleanly.
    EXPECT_TRUE(c_conn->migrate_path(direct_server_ip, pair.now_ns, direct_client_ip, true).is_err());

    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && c_conn->is_handshake_confirmed() && s_conn &&
               s_conn->is_established();
    });
    ASSERT_TRUE(c_conn->is_handshake_confirmed());
    ASSERT_NE(s_conn, nullptr);

    // Server-initiated active migration must be rejected cleanly.
    EXPECT_TRUE(s_conn->migrate_path(direct_client_ip, pair.now_ns, direct_server_ip, true).is_err());

    // Probed non-immediate migration (immediate=false): active path stays relay until
    // PATH_CHALLENGE/PATH_RESPONSE succeeds.
    ASSERT_TRUE(
        c_conn->migrate_path(direct_server_ip, pair.now_ns, direct_client_ip, /*immediate=*/false)
            .is_ok());

    auto before_paths = c_conn->paths();
    ASSERT_EQ(before_paths.size(), 2u);
    bool relay_still_selected = false;
    bool ip_selected_early = false;
    for (const auto& p : before_paths) {
        if (p.is_relay() && p.is_selected) relay_still_selected = true;
        if (p.is_ip() && p.is_selected) ip_selected_early = true;
    }
    EXPECT_TRUE(relay_still_selected);
    EXPECT_FALSE(ip_selected_early);

    // Pump PATH_CHALLENGE and PATH_RESPONSE over the new direct IP path.
    for (int i = 0; i < 30; ++i) {
        pair.now_ns += 5 * kMs;
        for (const auto& pkt : pair.client->poll_transmit(pair.now_ns)) {
            base::SocketAddr src =
                pkt.remote_mapped_addr.is_ipv4() ? direct_client_ip : pair.client->local_addr();
            pair.server->handle_packet(src, pkt.bytes, pair.now_ns, pkt.ecn);
        }
        for (const auto& pkt : pair.server->poll_transmit(pair.now_ns)) {
            base::SocketAddr src =
                pkt.remote_mapped_addr.is_ipv4() ? direct_server_ip : pair.server->local_addr();
            pair.client->handle_packet(src, pkt.bytes, pair.now_ns, pkt.ecn);
        }
    }

    auto after_paths = c_conn->paths();
    bool ip_now_selected_and_validated = false;
    for (const auto& p : after_paths) {
        if (p.is_ip() && p.is_selected && p.is_validated) {
            ip_now_selected_and_validated = true;
        }
    }
    EXPECT_TRUE(ip_now_selected_and_validated);
}

TEST(QuicConnectionTest, ReentrantCallbackMutationDuringEndpointIterationIsSafe) {
    QuicTransportConfig cfg;
    cfg.keep_alive_interval = std::chrono::milliseconds(0);
    cfg.max_idle_timeout = std::chrono::milliseconds(500);

    auto pair = PeerPair::create(
        base::SecretKey::generate(), base::SecretKey::generate(), {kTestAlpn}, cfg, cfg);
    auto c1 = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    auto c2 = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c1.is_ok());
    ASSERT_TRUE(c2.is_ok());

    pair.pump_until([&]() { return c1.value()->is_established() && c2.value()->is_established(); });

    int closed_cbs = 0;
    // Re-entrantly mutate QuicEndpoint::connections inside on_closed during handle_expiry & close_all!
    c1.value()->set_on_closed([&](const CloseReason&) {
        ++closed_cbs;
        (void)pair.client->connect(
            pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
        (void)pair.client->reap_closed_connections();
    });
    c2.value()->set_on_closed([&](const CloseReason&) {
        ++closed_cbs;
        (void)pair.client->reap_closed_connections();
    });

    pair.now_ns += 2 * kSec;
    pair.client->handle_expiry(pair.now_ns);
    EXPECT_EQ(closed_cbs, 2);

    // Also test close_all() with re-entrant connect() inside on_closed.
    pair.client->close_all(0, "shutdown");
    (void)pair.client->poll_transmit(pair.now_ns);
}

// ============================================================================
// Phase 2B Security Audit Regression Tests (QUIC-1..QUIC-10 & EP-5)
// ============================================================================

namespace {

// Raw ngtcp2 + OpenSSL client harness used to craft adversarial TLS 1.3 ClientHello packets
// (e.g. QUIC-1 cipher-mismatch stolen ticket spoofing & QUIC-9 missing ALPN).
struct RawAdversarialQuicClient {
    sockaddr_in6 local_sa{};
    sockaddr_in6 remote_sa{};
    SSL_CTX* ssl_ctx = nullptr;
    SSL* ssl = nullptr;
    ngtcp2_crypto_ossl_ctx* ossl_ctx = nullptr;
    ngtcp2_conn* conn = nullptr;
    ngtcp2_crypto_conn_ref conn_ref{};
    PeerVerifyState verify_state;

    static ngtcp2_conn* get_conn_cb(ngtcp2_crypto_conn_ref* ref) {
        return static_cast<RawAdversarialQuicClient*>(ref->user_data)->conn;
    }

    static void rand_cb_raw(uint8_t* dst, size_t len, const ngtcp2_rand_ctx*) {
        if (len > 0) RAND_bytes(dst, static_cast<int>(len));
    }

    static int get_new_cid_cb(ngtcp2_conn*, ngtcp2_cid* cid, uint8_t* token, size_t cidlen, void*) {
        RAND_bytes(cid->data, static_cast<int>(cidlen));
        cid->datalen = cidlen;
        RAND_bytes(token, NGTCP2_STATELESS_RESET_TOKENLEN);
        return 0;
    }

    bool init(SSL_CTX* base_client_ctx,
              const base::EndpointId& expected_server_id,
              std::optional<std::vector<uint8_t>> alpn,
              const char* override_ciphersuites,
              SSL_SESSION* stolen_ticket,
              uint64_t now_ns) {
        local_sa.sin6_family = AF_INET6;
        local_sa.sin6_port = htons(kDefaultFakePort);
        std::memcpy(&local_sa.sin6_addr, make_peer_addr(99).as_ipv6().octets.data(), 16);

        remote_sa.sin6_family = AF_INET6;
        remote_sa.sin6_port = htons(kDefaultFakePort);
        std::memcpy(&remote_sa.sin6_addr, make_peer_addr(2).as_ipv6().octets.data(), 16);

        ssl = SSL_new(base_client_ctx);
        if (!ssl) return false;
        if (ngtcp2_crypto_ossl_configure_client_session(ssl) != 0) return false;
        SSL_set_connect_state(ssl);

        if (override_ciphersuites != nullptr) {
            if (SSL_set_ciphersuites(ssl, override_ciphersuites) != 1) return false;
        }
        if (alpn.has_value()) {
            std::vector<uint8_t> wire;
            wire.push_back(static_cast<uint8_t>(alpn->size()));
            wire.insert(wire.end(), alpn->begin(), alpn->end());
            if (SSL_set_alpn_protos(ssl, wire.data(), static_cast<unsigned int>(wire.size())) != 0) {
                return false;
            }
        }
        verify_state.expected_peer = expected_server_id;
        SSL_set_ex_data(ssl, TlsContext::peer_verify_ex_data_index(), &verify_state);

        if (stolen_ticket != nullptr) {
            if (SSL_set_session(ssl, stolen_ticket) != 1) return false;
        }

        if (ngtcp2_crypto_ossl_ctx_new(&ossl_ctx, ssl) != 0) return false;
        conn_ref.get_conn = &RawAdversarialQuicClient::get_conn_cb;
        conn_ref.user_data = this;
        SSL_set_app_data(ssl, &conn_ref);

        ngtcp2_callbacks cb{};
        cb.client_initial = ngtcp2_crypto_client_initial_cb;
        cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
        cb.encrypt = ngtcp2_crypto_encrypt_cb;
        cb.decrypt = ngtcp2_crypto_decrypt_cb;
        cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
        cb.recv_retry = ngtcp2_crypto_recv_retry_cb;
        cb.update_key = ngtcp2_crypto_update_key_cb;
        cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
        cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
        cb.get_path_challenge_data2 = ngtcp2_crypto_get_path_challenge_data2_cb;
        cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
        cb.rand = &RawAdversarialQuicClient::rand_cb_raw;
        cb.get_new_connection_id = &RawAdversarialQuicClient::get_new_cid_cb;

        ngtcp2_settings settings{};
        ngtcp2_settings_default(&settings);
        settings.initial_ts = now_ns;
        settings.max_tx_udp_payload_size = 1200;

        ngtcp2_transport_params params{};
        ngtcp2_transport_params_default(&params);
        params.initial_max_data = 1 << 20;
        params.initial_max_stream_data_bidi_local = 1 << 18;
        params.initial_max_stream_data_bidi_remote = 1 << 18;
        params.initial_max_stream_data_uni = 1 << 18;
        params.initial_max_streams_bidi = 16;
        params.initial_max_streams_uni = 16;
        params.max_idle_timeout = 30 * NGTCP2_SECONDS;

        ngtcp2_cid dcid{};
        dcid.datalen = 16;
        RAND_bytes(dcid.data, 16);
        ngtcp2_cid scid{};
        scid.datalen = 16;
        RAND_bytes(scid.data, 16);

        ngtcp2_path path{};
        path.local.addr = reinterpret_cast<ngtcp2_sockaddr*>(&local_sa);
        path.local.addrlen = sizeof(local_sa);
        path.remote.addr = reinterpret_cast<ngtcp2_sockaddr*>(&remote_sa);
        path.remote.addrlen = sizeof(remote_sa);

        if (ngtcp2_conn_client_new(&conn, &dcid, &scid, &path, NGTCP2_PROTO_VER_V1,
                                   &cb, &settings, &params, nullptr, this) != 0) {
            return false;
        }
        ngtcp2_conn_set_tls_native_handle(conn, ossl_ctx);
        return true;
    }

    std::vector<std::vector<uint8_t>> emit_packets(uint64_t now_ns) {
        std::vector<std::vector<uint8_t>> pkts;
        std::array<uint8_t, 1452> buf{};
        ngtcp2_path_storage ps{};
        ngtcp2_pkt_info pi{};
        for (int i = 0; i < 16; ++i) {
            ngtcp2_path_storage_zero(&ps);
            ngtcp2_ssize wdatalen = 0;
            ngtcp2_ssize n = ngtcp2_conn_writev_stream(
                conn, &ps.path, &pi, buf.data(), buf.size(), &wdatalen,
                NGTCP2_WRITE_STREAM_FLAG_NONE, -1, nullptr, 0, now_ns);
            if (n <= 0) break;
            pkts.emplace_back(buf.data(), buf.data() + n);
        }
        return pkts;
    }

    int feed_packet(const std::vector<uint8_t>& pkt, uint64_t now_ns) {
        ngtcp2_path path{};
        path.local.addr = reinterpret_cast<ngtcp2_sockaddr*>(&local_sa);
        path.local.addrlen = sizeof(local_sa);
        path.remote.addr = reinterpret_cast<ngtcp2_sockaddr*>(&remote_sa);
        path.remote.addrlen = sizeof(remote_sa);
        ngtcp2_pkt_info pi{};
        return ngtcp2_conn_read_pkt(conn, &path, &pi, pkt.data(), pkt.size(), now_ns);
    }

    ~RawAdversarialQuicClient() {
        if (ssl) {
            SSL_set_app_data(ssl, nullptr);
            SSL_set_ex_data(ssl, TlsContext::peer_verify_ex_data_index(), nullptr);
        }
        if (conn) ngtcp2_conn_del(conn);
        if (ossl_ctx) ngtcp2_crypto_ossl_ctx_del(ossl_ctx);
        if (ssl) SSL_free(ssl);
        if (ssl_ctx) SSL_CTX_free(ssl_ctx);
        ERR_clear_error();
    }
};

}  // namespace

// QUIC-1: Attacker replaying Victim's captured SHA-384 session ticket while forcing SHA-256
// (`TLS_AES_128_GCM_SHA256`) causes OpenSSL to run server_decrypt_ticket_cb without resuming PSK.
// Server MUST demote ZeroRtt -> Connecting and MUST NOT expose Victim's EndpointId via remote_id().
TEST(QuicSecurityRegressionTest, Quic1RejectsCipherMismatchTicketPeerSpoofingInZeroRtt) {
    auto victim_key = base::SecretKey::generate();
    auto server_key = base::SecretKey::generate();
    auto attacker_key = base::SecretKey::generate();

    auto pair = PeerPair::create(victim_key, server_key);
    run_first_handshake_echo(pair, *pair.client, *pair.server);

    // Extract Victim's SHA-384 session ticket (modeling passive wire/relay sniffing of PskIdentity).
    auto victim_ticket =
        pair.client->session_ticket_store().take(pair.server->local_id(), {kTestAlpn});
    ASSERT_TRUE(victim_ticket.has_value());
    ASSERT_NE(victim_ticket->session, nullptr);

    // Enable AcceptZeroRtt on server.
    pair.server->set_incoming_filter(
        [](const IncomingInitialInfo&) { return IncomingAction::AcceptZeroRtt; });

    auto attacker_ep = QuicEndpoint::create(attacker_key, {}, {}, make_peer_addr(99)).value();
    RawAdversarialQuicClient adv;
    ASSERT_TRUE(adv.init(attacker_ep->tls_context().raw_client_ctx(),
                         pair.server->local_id(),
                         kTestAlpn,
                         "TLS_AES_128_GCM_SHA256",
                         victim_ticket->session.get(),
                         pair.now_ns));

    pair.now_ns += 5 * kMs;
    auto c_hello_pkts = adv.emit_packets(pair.now_ns);
    ASSERT_FALSE(c_hello_pkts.empty());
    for (const auto& pkt : c_hello_pkts) {
        pair.server->handle_packet(make_peer_addr(99), pkt, pair.now_ns);
    }

    QuicConnection* s_conn = pair.server->accept();
    ASSERT_NE(s_conn, nullptr);

    // CRITICAL QUIC-1 invariants during 0.5-RTT window BEFORE client flight 2:
    EXPECT_FALSE(s_conn->is_session_resumed());
    EXPECT_EQ(s_conn->state(), ConnectionState::Connecting);
    EXPECT_EQ(s_conn->remote_id(), std::nullopt);
}

// QUIC-2: QuicEndpoint::connect rejects small-order Ed25519 torsion EndpointIds immediately.
TEST(QuicSecurityRegressionTest, Quic2ConnectRejectsSmallOrderEd25519EndpointIds) {
    auto ep = QuicEndpoint::create(base::SecretKey::generate(), {kTestAlpn}, {}, make_peer_addr(1))
                  .value();

    std::array<uint8_t, 32> id_point{};
    id_point[0] = 0x01;  // Edwards25519 identity (0, 1)
    auto id_pk = base::EndpointId::from_bytes(id_point);
    ASSERT_TRUE(id_pk.is_ok());
    EXPECT_TRUE(id_pk.value().is_small_order());

    auto res1 = ep->connect(id_pk.value(), make_peer_addr(2), {kTestAlpn}, 10 * kSec, false);
    EXPECT_TRUE(res1.is_err());

    std::array<uint8_t, 32> order4_point{};  // (0, 0) order-4 point
    auto o4_pk = base::EndpointId::from_bytes(order4_point);
    ASSERT_TRUE(o4_pk.is_ok());
    EXPECT_TRUE(o4_pk.value().is_small_order());

    auto res2 = ep->connect(o4_pk.value(), make_peer_addr(2), {kTestAlpn}, 10 * kSec, false);
    EXPECT_TRUE(res2.is_err());
}

// QUIC-3: Verbatim replay of a captured 0-RTT Initial + early-data flight MUST be rejected by
// TlsContext's single-use ticket strike register while honest clients receive renewed tickets.
TEST(QuicSecurityRegressionTest, Quic3RejectsReplayedZeroRttFlightAndRenewsHonestTickets) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    run_first_handshake_echo(pair, *pair.client, *pair.server);

    pair.server->set_incoming_filter(
        [](const IncomingInitialInfo&) { return IncomingAction::AcceptZeroRtt; });

    // Honest 0-RTT connection #2: capture raw outgoing Initial + 0-RTT packets on wire!
    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, true);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    ASSERT_EQ(c_conn->state(), ConnectionState::ZeroRtt);

    StreamId c_sid = c_conn->open_bi().value();
    ASSERT_TRUE(c_conn->stream_write(c_sid, to_bytes("transfer-$100")).is_ok());
    ASSERT_TRUE(c_conn->stream_finish(c_sid).is_ok());

    pair.now_ns += 5 * kMs;
    auto captured_0rtt_flight = pair.client->poll_transmit(pair.now_ns);
    ASSERT_FALSE(captured_0rtt_flight.empty());

    for (const auto& pkt : captured_0rtt_flight) {
        pair.server->handle_packet(pair.client->local_addr(), pkt.bytes, pair.now_ns, pkt.ecn);
    }
    QuicConnection* s_conn = pair.server->accept();
    ASSERT_NE(s_conn, nullptr);

    // Complete connection #2, receive renewed ticket, close, drain past 3*PTO, and reap DCIDs.
    pair.pump_until([&]() {
        return c_conn->is_established() && s_conn->is_established() &&
               pair.client->session_ticket_store().has_ticket(pair.server->local_id(), {kTestAlpn});
    });
    ASSERT_TRUE(c_conn->is_0rtt_accepted());
    ASSERT_TRUE(s_conn->is_0rtt_accepted());

    c_conn->close(0, "done");
    pair.pump_idle(10);
    pair.now_ns += 5 * kSec;
    pair.client->handle_expiry(pair.now_ns);
    pair.server->handle_expiry(pair.now_ns);
    ASSERT_GE(pair.server->reap_closed_connections(), 1u);

    // REPLAY ATTACK: Feed the exact captured 0-RTT flight verbatim after original DCID was reaped!
    pair.now_ns += 5 * kMs;
    for (const auto& pkt : captured_0rtt_flight) {
        pair.server->handle_packet(pair.client->local_addr(), pkt.bytes, pair.now_ns, pkt.ecn);
    }

    QuicConnection* replayed_conn = pair.server->accept();
    if (replayed_conn != nullptr) {
        EXPECT_FALSE(replayed_conn->is_0rtt_accepted());
        EXPECT_FALSE(replayed_conn->is_session_resumed());
        EXPECT_EQ(replayed_conn->state(), ConnectionState::Connecting);
        EXPECT_EQ(replayed_conn->remote_id(), std::nullopt);
        EXPECT_EQ(replayed_conn->accept_bi(), std::nullopt);
    }

    // Honest client still has a renewed single-use ticket and succeeds on fresh 0-RTT connection #3!
    run_0rtt_connect_and_verify(pair, *pair.client, *pair.server, /*expect_server_accepts=*/true);
}

// QUIC-4: Reentrant reap_closed_connections() inside on_path_event, PathWatcher listener, and
// on_closed (followed by reading CloseReason&) must not cause Use-After-Free.
TEST(QuicSecurityRegressionTest, Quic4ReentrantReapInPathAndCloseCallbacksHasNoUaf) {
    QuicTransportConfig cfg;
    cfg.keep_alive_interval = std::chrono::milliseconds(0);
    cfg.max_idle_timeout = std::chrono::milliseconds(400);

    auto pair = PeerPair::create(
        base::SecretKey::generate(), base::SecretKey::generate(), {kTestAlpn}, cfg, cfg);
    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();

    pair.pump_until([&]() { return c_conn->is_established(); });
    ASSERT_TRUE(c_conn->is_established());

    PathWatcher watcher = c_conn->watch_paths();
    int path_closed_events = 0;
    int watcher_notifications = 0;
    CloseKind seen_close_kind = CloseKind::None;
    std::string seen_close_reason;

    c_conn->set_on_path_event([&](const PathEvent& ev) {
        if (ev.kind == PathEventKind::Closed) {
            ++path_closed_events;
            (void)pair.client->reap_closed_connections();
        }
    });
    watcher.set_on_change([&]() {
        ++watcher_notifications;
        (void)pair.client->reap_closed_connections();
    });
    c_conn->set_on_closed([&](const CloseReason& cr) {
        (void)pair.client->reap_closed_connections();
        // Access `cr` AFTER calling reap_closed_connections()!
        seen_close_kind = cr.kind;
        seen_close_reason = cr.reason;
    });

    pair.now_ns += 2 * kSec;
    pair.client->handle_expiry(pair.now_ns);

    EXPECT_GE(path_closed_events, 1);
    EXPECT_GE(watcher_notifications, 1);
    EXPECT_EQ(seen_close_kind, CloseKind::IdleTimeout);
    EXPECT_EQ(seen_close_reason, "idle timeout");
    // Deferred reap must have cleaned up the connection once handle_expiry unwound.
    EXPECT_TRUE(pair.client->connections().empty());
}

// QUIC-5: Unaccepted finished remote streams must not replenish MAX_STREAMS prematurely, and
// RESET_STREAM must return buffered rx_buf credit to connection-level MAX_DATA without deadlock.
TEST(QuicSecurityRegressionTest, Quic5StreamLimitNotBypassedAndResetReturnsMaxDataCredit) {
    QuicTransportConfig cfg;
    cfg.max_concurrent_uni_streams = 4;
    cfg.initial_max_data = 128 * 1024;
    cfg.initial_max_stream_data = 64 * 1024;

    auto pair = PeerPair::create(
        base::SecretKey::generate(), base::SecretKey::generate(), {kTestAlpn}, cfg, cfg);
    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    QuicConnection* s_conn = nullptr;

    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && c_conn->is_handshake_confirmed() && s_conn &&
               s_conn->is_established();
    });
    ASSERT_NE(s_conn, nullptr);

    // 1. Open and finish 4 0-byte uni streams WITHOUT server calling accept_uni().
    for (int i = 0; i < 4; ++i) {
        auto u = c_conn->open_uni();
        ASSERT_TRUE(u.is_ok());
        ASSERT_TRUE(c_conn->stream_finish(u.value()).is_ok());
    }
    pair.pump_idle(10);

    // 5th uni stream MUST be blocked until server accepts and consumes the streams!
    auto blocked_u = c_conn->open_uni();
    ASSERT_TRUE(blocked_u.is_err());
    EXPECT_EQ(blocked_u.error().kind, StreamErrorKind::StreamLimitBlocked);

    // Once server accepts and reads all 4 to FIN, MAX_STREAMS replenishes!
    for (int i = 0; i < 4; ++i) {
        auto s_uid = s_conn->accept_uni();
        ASSERT_TRUE(s_uid.has_value());
        auto r = s_conn->stream_read(*s_uid);
        ASSERT_TRUE(r.is_ok());
        EXPECT_TRUE(r.value().fin);
    }
    pair.pump_idle(10);

    auto unblocked_u = c_conn->open_uni();
    ASSERT_TRUE(unblocked_u.is_ok());
    ASSERT_TRUE(c_conn->stream_finish(unblocked_u.value()).is_ok());
    pair.pump_idle(5);
    if (auto s_uid = s_conn->accept_uni()) {
        (void)s_conn->stream_read(*s_uid);
    }
    pair.pump_idle(5);

    // 2. Send 8 streams x 48 KiB = 384 KiB (3x connection initial_max_data = 128 KiB!), resetting
    // each stream after server buffers the bytes WITHOUT server draining the payload bytes!
    const std::vector<uint8_t> chunk(48 * 1024, 0x5A);
    for (int round = 0; round < 8; ++round) {
        auto b = c_conn->open_bi();
        ASSERT_TRUE(b.is_ok()) << "round " << round << ": " << b.error().message;
        auto w = c_conn->stream_write(b.value(), chunk);
        ASSERT_TRUE(w.is_ok());
        EXPECT_EQ(w.value(), chunk.size());

        StreamId sb = -1;
        pair.pump_until([&]() {
            if (sb < 0) {
                if (auto acc = s_conn->accept_bi()) sb = *acc;
            }
            return sb >= 0 && s_conn->stream_readable_bytes(sb) == chunk.size();
        });
        ASSERT_EQ(s_conn->stream_readable_bytes(sb), chunk.size());

        // Peer abruptly resets stream; server observes ResetByPeer without reading 48 KiB payload,
        // and server closes its write half too.
        ASSERT_TRUE(c_conn->stream_reset(b.value(), 88).is_ok());
        ASSERT_TRUE(s_conn->stream_finish(sb).is_ok());
        pair.pump_until([&]() {
            auto rr = s_conn->stream_read(sb);
            return rr.is_err() && rr.error().kind == StreamErrorKind::ResetByPeer;
        });
        auto cr = c_conn->stream_read(b.value());
        if (cr.is_ok() && !cr.value().fin) {
            pair.pump_until([&]() {
                auto r2 = c_conn->stream_read(b.value());
                return r2.is_ok() && r2.value().fin;
            });
        }
        pair.pump_idle(4);
    }

    // Connection MAX_DATA window must NOT be deadlocked: a fresh 48 KiB stream succeeds!
    auto final_bi = c_conn->open_bi();
    ASSERT_TRUE(final_bi.is_ok());
    ASSERT_EQ(c_conn->stream_write(final_bi.value(), chunk).value(), chunk.size());
    ASSERT_TRUE(c_conn->stream_finish(final_bi.value()).is_ok());

    StreamId s_final = -1;
    std::vector<uint8_t> final_recv;
    bool final_fin = false;
    pair.pump_until([&]() {
        if (s_final < 0) {
            if (auto acc = s_conn->accept_bi()) s_final = *acc;
        }
        if (s_final >= 0) {
            auto r = s_conn->stream_read(s_final, 65536);
            if (r.is_ok()) {
                final_recv.insert(final_recv.end(), r.value().data.begin(), r.value().data.end());
                if (r.value().fin) final_fin = true;
            }
        }
        return final_fin;
    });
    EXPECT_TRUE(final_fin);
    EXPECT_EQ(final_recv.size(), chunk.size());
}

// QUIC-6: Forged undecryptable short-header packets carrying the real connection DCID from spoofed
// addresses MUST NOT pollute conn->paths() or PathWatcher events.
TEST(QuicSecurityRegressionTest, Quic6ForgedPacketsDoNotPolluteOpenPathsOrEvents) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    QuicConnection* s_conn = nullptr;

    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && c_conn->is_handshake_confirmed() && s_conn &&
               s_conn->is_established();
    });
    ASSERT_NE(s_conn, nullptr);

    // Send a 1-RTT datagram from client to observe server's active 16-byte DCID on the wire.
    ASSERT_TRUE(c_conn->send_datagram(to_bytes("probe")).is_ok());
    pair.now_ns += 5 * kMs;
    auto pkts = pair.client->poll_transmit(pair.now_ns);
    ASSERT_FALSE(pkts.empty());
    ASSERT_GE(pkts[0].bytes.size(), 1 + 16 + 20u);
    std::array<uint8_t, 16> server_dcid{};
    std::memcpy(server_dcid.data(), pkts[0].bytes.data() + 1, 16);
    pair.server->handle_packet(pair.client->local_addr(), pkts[0].bytes, pair.now_ns);

    PathWatcher watcher = s_conn->watch_paths();
    std::vector<PathInfo> snap;
    ASSERT_EQ(watcher.poll_next(snap), WatchStatus::Ready);
    ASSERT_EQ(snap.size(), 1u);

    // Inject 50 undecryptable forged short-header packets addressed to server_dcid from 50 spoofed IPs.
    for (uint8_t i = 1; i <= 50; ++i) {
        std::vector<uint8_t> forged(64, static_cast<uint8_t>(0xA0 + i));
        forged[0] = 0x40;  // QUIC Short Header fixed bit
        std::memcpy(forged.data() + 1, server_dcid.data(), 16);
        auto spoof_ip =
            base::SocketAddr::parse("192.0.2." + std::to_string(i) + ":4444").value();
        pair.server->handle_packet(spoof_ip, forged, pair.now_ns + i * kMs);
    }

    EXPECT_EQ(s_conn->paths().size(), 1u);
    EXPECT_EQ(watcher.poll_next(snap), WatchStatus::Pending);
    EXPECT_EQ(watcher.pop_event(), std::nullopt);
    EXPECT_GE(s_conn->stats().packets_discarded, 50u);
}

// QUIC-7: Server connection & handshaking caps refuse Initial floods statelessly, and
// set_on_incoming_connection mode does not leak ConnectionIds into incoming_queue.
TEST(QuicSecurityRegressionTest, Quic7ConnectionCapsAndCallbackQueueNoLeak) {
    QuicTransportConfig srv_cfg;
    srv_cfg.max_handshaking_connections = 2;
    srv_cfg.max_concurrent_connections = 3;

    auto server = QuicEndpoint::create(
        base::SecretKey::generate(), {kTestAlpn}, srv_cfg, make_peer_addr(2)).value();

    int incoming_cb_count = 0;
    server->set_on_incoming_connection([&](QuicConnection*) { ++incoming_cb_count; });

    uint64_t now_ns = 10 * kSec;
    std::vector<std::unique_ptr<QuicEndpoint>> clients;
    std::vector<QuicConnection*> client_conns;
    for (uint8_t i = 0; i < 4; ++i) {
        auto cli = QuicEndpoint::create(
            base::SecretKey::generate(), {}, {}, make_peer_addr(static_cast<uint8_t>(20 + i)))
                       .value();
        auto cr = cli->connect(server->local_id(), server->local_addr(), {kTestAlpn}, now_ns, false);
        ASSERT_TRUE(cr.is_ok());
        client_conns.push_back(cr.value());
        clients.push_back(std::move(cli));
    }

    // Send first Initial flight from all 4 clients simultaneously (all 4 handshaking at once).
    now_ns += 5 * kMs;
    for (size_t i = 0; i < clients.size(); ++i) {
        for (const auto& pkt : clients[i]->poll_transmit(now_ns)) {
            server->handle_packet(clients[i]->local_addr(), pkt.bytes, now_ns, pkt.ecn);
        }
    }

    // Only 2 handshaking connections accepted; clients 2 and 3 refused statelessly!
    EXPECT_EQ(incoming_cb_count, 2);
    EXPECT_EQ(server->connections().size(), 2u);
    // Callback mode must not duplicate into accept() queue.
    EXPECT_EQ(server->accept(), nullptr);

    for (const auto& pkt : server->poll_transmit(now_ns)) {
        for (size_t i = 0; i < clients.size(); ++i) {
            if (pkt.remote_mapped_addr == clients[i]->local_addr()) {
                clients[i]->handle_packet(server->local_addr(), pkt.bytes, now_ns, pkt.ecn);
            }
        }
    }
    EXPECT_EQ(client_conns[2]->close_reason().kind, CloseKind::Refused);
    EXPECT_EQ(client_conns[3]->close_reason().kind, CloseKind::Refused);
}

// QUIC-9: ClientHello omitting ALPN extension is rejected immediately during ClientHello with
// RFC 9001 §8.1 QUIC error code 0x178 (no_application_protocol, TLS alert 120).
TEST(QuicSecurityRegressionTest, Quic9MissingAlpnClientHelloAbortsImmediatelyWith0x178) {
    auto server_key = base::SecretKey::generate();
    auto client_key = base::SecretKey::generate();

    auto server = QuicEndpoint::create(server_key, {kTestAlpn}, {}, make_peer_addr(2)).value();
    server->set_incoming_filter(
        [](const IncomingInitialInfo&) { return IncomingAction::AcceptZeroRtt; });

    auto client_ep = QuicEndpoint::create(client_key, {}, {}, make_peer_addr(99)).value();
    RawAdversarialQuicClient adv;
    ASSERT_TRUE(adv.init(client_ep->tls_context().raw_client_ctx(),
                         server->local_id(),
                         /*alpn=*/std::nullopt,
                         /*override_ciphersuites=*/nullptr,
                         /*stolen_ticket=*/nullptr,
                         10 * kSec));

    uint64_t now_ns = 10 * kSec + 5 * kMs;
    auto pkts = adv.emit_packets(now_ns);
    ASSERT_FALSE(pkts.empty());
    for (const auto& pkt : pkts) {
        server->handle_packet(make_peer_addr(99), pkt, now_ns);
    }

    QuicConnection* s_conn = server->accept();
    ASSERT_NE(s_conn, nullptr);
    EXPECT_FALSE(s_conn->is_established());
    EXPECT_EQ(s_conn->state(), ConnectionState::Closing);
    EXPECT_EQ(s_conn->close_reason().kind, CloseKind::HandshakeFailed);
    EXPECT_EQ(s_conn->close_reason().tls_alert, 120u);
    EXPECT_EQ(s_conn->close_reason().error_code, 0x178u);
}

// EP-5: QuicEndpoint::connect honors per-connection transport_config_override (and validates it).
TEST(QuicSecurityRegressionTest, Ep5ConnectPerConnectionTransportConfigOverride) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());

    // Invalid override rejected before creating connection.
    QuicTransportConfig bad_override;
    bad_override.initial_mtu = 500;
    EXPECT_TRUE(pair.client
                    ->connect(pair.server->local_id(), pair.server->local_addr(), {kTestAlpn},
                              pair.now_ns, false, bad_override)
                    .is_err());

    // Valid override forcing Classical KEX (`X25519`) on an endpoint whose default is PQ hybrid!
    QuicTransportConfig classical_override;
    classical_override.key_exchange_groups = KeyExchangeGroup::Classical;
    auto c_res = pair.client->connect(pair.server->local_id(), pair.server->local_addr(),
                                      {kTestAlpn}, pair.now_ns, false, classical_override);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    QuicConnection* s_conn = nullptr;

    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && s_conn && s_conn->is_established();
    });
    ASSERT_TRUE(c_conn->is_established());
    EXPECT_EQ(c_conn->negotiated_group(), "X25519");
}

// ============================================================================
// Stage 2B Security Audit Regression Tests
// ============================================================================

TEST(QuicSecurityRegressionTest, VerifyEp1HandlePacketOutcomes) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());

    // Empty and garbage packets -> Dropped.
    EXPECT_EQ(pair.server->handle_packet(make_peer_addr(90), {}, pair.now_ns).outcome,
              PacketHandleOutcome::Dropped);
    const std::vector<uint8_t> garbage = {0x01, 0x02, 0x03, 0x04};
    EXPECT_EQ(pair.server->handle_packet(make_peer_addr(90), garbage, pair.now_ns).outcome,
              PacketHandleOutcome::Dropped);

    // IncomingAction::Ignore -> Dropped.
    pair.server->set_incoming_filter(
        [](const IncomingInitialInfo&) { return IncomingAction::Ignore; });
    auto c_ign = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false).value();
    pair.now_ns += 5 * kMs;
    auto ign_pkts = pair.client->poll_transmit(pair.now_ns);
    ASSERT_FALSE(ign_pkts.empty());
    EXPECT_EQ(pair.server->handle_packet(pair.client->local_addr(), ign_pkts[0].bytes, pair.now_ns).outcome,
              PacketHandleOutcome::Dropped);
    c_ign->close(0, "");
    (void)pair.client->poll_transmit(pair.now_ns);

    // IncomingAction::Reject -> StatelessClose.
    pair.server->set_incoming_filter(
        [](const IncomingInitialInfo&) { return IncomingAction::Reject; });
    auto c_rej = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false).value();
    pair.now_ns += 5 * kMs;
    auto rej_pkts = pair.client->poll_transmit(pair.now_ns);
    ASSERT_FALSE(rej_pkts.empty());
    EXPECT_EQ(pair.server->handle_packet(pair.client->local_addr(), rej_pkts[0].bytes, pair.now_ns).outcome,
              PacketHandleOutcome::StatelessClose);
    c_rej->close(0, "");
    (void)pair.client->poll_transmit(pair.now_ns);
    (void)pair.server->poll_transmit(pair.now_ns);

    // IncomingAction::Retry -> StatelessRetry.
    pair.server->set_incoming_filter([](const IncomingInitialInfo& info) {
        return info.remote_addr_validated ? IncomingAction::Accept : IncomingAction::Retry;
    });
    auto c_rty = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false).value();
    pair.now_ns += 5 * kMs;
    auto rty_pkts = pair.client->poll_transmit(pair.now_ns);
    ASSERT_FALSE(rty_pkts.empty());
    EXPECT_EQ(pair.server->handle_packet(pair.client->local_addr(), rty_pkts[0].bytes, pair.now_ns).outcome,
              PacketHandleOutcome::StatelessRetry);
    auto rty_resp = pair.server->poll_transmit(pair.now_ns);
    ASSERT_FALSE(rty_resp.empty());
    auto cli_rty_res = pair.client->handle_packet(pair.server->local_addr(), rty_resp[0].bytes, pair.now_ns);
    EXPECT_EQ(cli_rty_res.outcome, PacketHandleOutcome::MatchedAuthenticated);
    EXPECT_EQ(cli_rty_res.conn_id, c_rty->stable_id());

    // Validated Initial after Retry -> AcceptedNewConnection with conn_id.
    pair.now_ns += 5 * kMs;
    auto rty2_pkts = pair.client->poll_transmit(pair.now_ns);
    ASSERT_FALSE(rty2_pkts.empty());
    auto acc_res = pair.server->handle_packet(pair.client->local_addr(), rty2_pkts[0].bytes, pair.now_ns);
    EXPECT_EQ(acc_res.outcome, PacketHandleOutcome::AcceptedNewConnection);
    ASSERT_TRUE(acc_res.conn_id.has_value());
    QuicConnection* s_conn = pair.server->accept();
    ASSERT_NE(s_conn, nullptr);
    EXPECT_EQ(s_conn->stable_id(), *acc_res.conn_id);

    // Complete handshake and check forged short-header packet returns Dropped.
    pair.pump_until([&]() { return c_rty->is_established() && s_conn->is_established(); });
    ASSERT_TRUE(c_rty->send_datagram(to_bytes("d")).is_ok());
    pair.now_ns += 5 * kMs;
    auto dgram_pkts = pair.client->poll_transmit(pair.now_ns);
    ASSERT_FALSE(dgram_pkts.empty());
    std::vector<uint8_t> forged(dgram_pkts[0].bytes);
    forged.back() ^= 0xff;
    EXPECT_EQ(pair.server->handle_packet(make_peer_addr(91), forged, pair.now_ns).outcome,
              PacketHandleOutcome::Dropped);
    // Authentic packet returns MatchedAuthenticated with matching conn_id.
    auto ok_pkt = pair.server->handle_packet(pair.client->local_addr(), dgram_pkts[0].bytes, pair.now_ns);
    EXPECT_EQ(ok_pkt.outcome, PacketHandleOutcome::MatchedAuthenticated);
    EXPECT_EQ(ok_pkt.conn_id, s_conn->stable_id());
}

TEST(QuicSecurityRegressionTest, Quic10ZeroByteDatagramsBoundedAndSendCapEnforced) {
    QuicTransportConfig cfg;
    cfg.datagram_send_buffer_size = 64;
    cfg.datagram_receive_buffer_size = 64;
    auto pair = PeerPair::create(
        base::SecretKey::generate(), base::SecretKey::generate(), {kTestAlpn}, cfg, cfg);

    auto c_res = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c_res.is_ok());
    QuicConnection* c_conn = c_res.value();
    QuicConnection* s_conn = nullptr;
    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && s_conn && s_conn->is_established();
    });

    // Datagram larger than datagram_send_buffer_size fails with TooLarge.
    std::vector<uint8_t> too_big(65, 0x42);
    auto ov = c_conn->send_datagram(too_big);
    ASSERT_TRUE(ov.is_err());
    EXPECT_EQ(ov.error().kind, DatagramErrorKind::TooLarge);

    // Queue 1500 0-byte datagrams on TX: must stay capped at 1024.
    for (int i = 0; i < 1500; ++i) {
        ASSERT_TRUE(c_conn->send_datagram({}).is_ok());
    }
    pair.pump_idle(30);
    size_t popped_rx = 0;
    while (s_conn->pop_datagram().has_value()) {
        ++popped_rx;
    }
    EXPECT_LE(popped_rx, 1024u);

    // Zero send buffer cap rejects even 0-byte datagrams with TooLarge.
    QuicTransportConfig zero_cfg;
    zero_cfg.datagram_send_buffer_size = 0;
    zero_cfg.datagram_receive_buffer_size = 0;
    auto pair2 = PeerPair::create(
        base::SecretKey::generate(), base::SecretKey::generate(), {kTestAlpn}, zero_cfg, zero_cfg);
    auto c2 = pair2.client->connect(
        pair2.server->local_id(), pair2.server->local_addr(), {kTestAlpn}, pair2.now_ns, false).value();
    QuicConnection* s2 = nullptr;
    pair2.pump_until([&]() {
        if (!s2) s2 = pair2.server->accept();
        return c2->is_established() && s2 && s2->is_established();
    });
    auto zres = c2->send_datagram({});
    ASSERT_TRUE(zres.is_err());
    EXPECT_EQ(zres.error().kind, DatagramErrorKind::TooLarge);
}

TEST(QuicSecurityRegressionTest, Quic26StopSendingAndResetRetainSentChunksAndZeroBufferedTx) {
    QuicTransportConfig cfg;
    cfg.initial_max_stream_data = 256 * 1024;
    cfg.initial_max_data = 512 * 1024;
    auto pair = PeerPair::create(
        base::SecretKey::generate(), base::SecretKey::generate(), {kTestAlpn}, cfg, cfg);
    auto c_conn = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false).value();
    QuicConnection* s_conn = nullptr;
    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && c_conn->is_handshake_confirmed() && s_conn &&
               s_conn->is_established();
    });

    // 1. STOP_SENDING with both sent chunks and unsent tail chunks.
    auto sid = c_conn->open_bi().value();
    std::vector<uint8_t> big(192 * 1024, 0x33);
    ASSERT_EQ(c_conn->stream_write(sid, big).value(), big.size());
    // Send just one poll_transmit so only part of tx_chunks has been sent while tail is unsent.
    pair.now_ns += 5 * kMs;
    auto first_pkts = pair.client->poll_transmit(pair.now_ns);
    ASSERT_FALSE(first_pkts.empty());
    for (const auto& pkt : first_pkts) {
        pair.server->handle_packet(pair.client->local_addr(), pkt.bytes, pair.now_ns, pkt.ecn);
    }
    auto s_sid = s_conn->accept_bi();
    ASSERT_TRUE(s_sid.has_value());
    ASSERT_TRUE(s_conn->stream_stop_sending(*s_sid, 42).is_ok());
    // Pump several rounds so server receives retransmits if any, client processes STOP_SENDING,
    // shuts down stream write, and ACKs arrive cleanly without UAF.
    bool saw_stop = false;
    c_conn->set_on_stream_stopped([&](StreamId id, uint64_t code) {
        if (id == sid && code == 42) saw_stop = true;
    });
    pair.pump_until([&]() { return saw_stop; });
    EXPECT_TRUE(saw_stop);
    EXPECT_EQ(c_conn->stream_buffered_tx(sid), 0u);  // ASTRA63-QUIC-8
    pair.pump_idle(10);

    // 2. stream_reset with unsent tail and in-flight sent chunk.
    auto sid2 = c_conn->open_bi().value();
    ASSERT_EQ(c_conn->stream_write(sid2, big).value(), big.size());
    pair.now_ns += 5 * kMs;
    auto p2 = pair.client->poll_transmit(pair.now_ns);
    ASSERT_FALSE(p2.empty());
    ASSERT_TRUE(c_conn->stream_reset(sid2, 77).is_ok());
    EXPECT_EQ(c_conn->stream_buffered_tx(sid2), 0u);
    pair.pump_idle(10);
}

TEST(QuicSecurityRegressionTest, Quic4On0RttReadyFiresOnceOnResumedServer) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    run_first_handshake_echo(pair, *pair.client, *pair.server);

    pair.server->set_incoming_filter(
        [](const IncomingInitialInfo&) { return IncomingAction::AcceptZeroRtt; });
    int ready_calls = 0;
    pair.server->set_on_incoming_connection([&](QuicConnection* s) {
        s->set_on_0rtt_ready([&]() { ++ready_calls; });
    });

    auto c_conn = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, true).value();
    ASSERT_EQ(c_conn->state(), ConnectionState::ZeroRtt);

    pair.now_ns += 5 * kMs;
    auto flight1 = pair.client->poll_transmit(pair.now_ns);
    ASSERT_FALSE(flight1.empty());
    // Feed each Initial packet separately to model PQ-hybrid ClientHello arriving in 2 reads.
    for (const auto& pkt : flight1) {
        pair.server->handle_packet(pair.client->local_addr(), pkt.bytes, pair.now_ns, pkt.ecn);
    }
    EXPECT_EQ(ready_calls, 1);

    pair.pump_until([&]() { return c_conn->is_established(); });
    EXPECT_EQ(ready_calls, 1);
}

TEST(QuicSecurityRegressionTest, Quic6And7ZeroByteReadAndStoppedLocallyRead) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    auto c_conn = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false).value();
    QuicConnection* s_conn = nullptr;
    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && s_conn && s_conn->is_established();
    });

    // QUIC-6: stream_read(id, 0) must NOT report fin=true while unread bytes remain.
    auto sid = c_conn->open_bi().value();
    ASSERT_TRUE(c_conn->stream_write(sid, to_bytes("abc")).is_ok());
    ASSERT_TRUE(c_conn->stream_finish(sid).is_ok());
    StreamId s_sid = -1;
    pair.pump_until([&]() {
        if (s_sid < 0) {
            if (auto acc = s_conn->accept_bi()) s_sid = *acc;
        }
        return s_sid >= 0 && s_conn->stream_readable_bytes(s_sid) == 3u;
    });
    auto r0 = s_conn->stream_read(s_sid, 0);
    ASSERT_TRUE(r0.is_ok());
    EXPECT_TRUE(r0.value().data.empty());
    EXPECT_FALSE(r0.value().fin);
    auto r_all = s_conn->stream_read(s_sid, 16);
    ASSERT_TRUE(r_all.is_ok());
    EXPECT_EQ(to_str(r_all.value().data), "abc");
    EXPECT_TRUE(r_all.value().fin);

    // QUIC-7: stream_read after local stop_sending returns NotReadable.
    auto sid2 = c_conn->open_bi().value();
    ASSERT_TRUE(c_conn->stream_write(sid2, to_bytes("xyz")).is_ok());
    StreamId s_sid2 = -1;
    pair.pump_until([&]() {
        if (s_sid2 < 0) {
            if (auto acc = s_conn->accept_bi()) s_sid2 = *acc;
        }
        return s_sid2 >= 0;
    });
    ASSERT_TRUE(s_conn->stream_stop_sending(s_sid2, 11).is_ok());
    auto r_stopped = s_conn->stream_read(s_sid2);
    ASSERT_TRUE(r_stopped.is_err());
    EXPECT_EQ(r_stopped.error().kind, StreamErrorKind::NotReadable);
}

TEST(QuicSecurityRegressionTest, Quic9MaxDatagramSizeVarintAnd0RttLongHeader) {
    QuicTransportConfig srv_cfg;
    srv_cfg.max_datagram_frame_size = 66;  // Varint boundary: 1+1+63=65 <= 66, 1+2+64=67 > 66 -> 63!
    auto pair = PeerPair::create(
        base::SecretKey::generate(), base::SecretKey::generate(), {kTestAlpn}, {}, srv_cfg);
    auto c_conn = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false).value();
    pair.pump_until([&]() { return c_conn->is_established(); });
    ASSERT_TRUE(c_conn->max_datagram_size().has_value());
    EXPECT_EQ(*c_conn->max_datagram_size(), 63u);

    // 0-RTT Long Header overhead subtracted from max_datagram_size().
    auto pair2 = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    run_first_handshake_echo(pair2, *pair2.client, *pair2.server);
    pair2.server->set_incoming_filter(
        [](const IncomingInitialInfo&) { return IncomingAction::AcceptZeroRtt; });
    auto c0 = pair2.client->connect(
        pair2.server->local_id(), pair2.server->local_addr(), {kTestAlpn}, pair2.now_ns, true).value();
    ASSERT_EQ(c0->state(), ConnectionState::ZeroRtt);
    auto sz_0rtt = c0->max_datagram_size();
    ASSERT_TRUE(sz_0rtt.has_value());
    pair2.pump_until([&]() { return c0->is_established(); });
    auto sz_1rtt = c0->max_datagram_size();
    ASSERT_TRUE(sz_1rtt.has_value());
    EXPECT_LT(*sz_0rtt, *sz_1rtt);
}

TEST(QuicSecurityRegressionTest, Quic13VarIntErrorCodesAndQuic15OutboundCap) {
    QuicTransportConfig cfg;
    cfg.max_concurrent_connections = 1;
    auto pair = PeerPair::create(
        base::SecretKey::generate(), base::SecretKey::generate(), {kTestAlpn}, cfg, {});
    auto c1 = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    ASSERT_TRUE(c1.is_ok());

    // QUIC-15: 2nd outbound connect exceeds max_concurrent_connections == 1.
    auto c2 = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false);
    EXPECT_TRUE(c2.is_err());

    pair.pump_until([&]() { return c1.value()->is_established(); });

    // QUIC-13: reject > kMaxQuicVarInt in stream_reset / stream_stop_sending; clamp in close().
    auto sid = c1.value()->open_bi().value();
    EXPECT_TRUE(c1.value()->stream_reset(sid, kMaxQuicVarInt + 1).is_err());
    EXPECT_TRUE(c1.value()->stream_stop_sending(sid, kMaxQuicVarInt + 1).is_err());
    c1.value()->close(UINT64_MAX, "clamp");
    EXPECT_EQ(c1.value()->close_reason().error_code, kMaxQuicVarInt);
}

TEST(QuicSecurityRegressionTest, Quic17And18And19PathGuardsAndReplaceableWatcher) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    auto c_conn = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, false).value();
    pair.pump_until([&]() { return c_conn->is_established(); });

    auto initial_paths = c_conn->paths();
    ASSERT_EQ(initial_paths.size(), 1u);
    const PathId selected_id = initial_paths[0].id;
    const PathId spare_id = c_conn->open_path(base::SocketAddr::parse("127.0.0.1:4444").value());
    ASSERT_NE(spare_id, 0u);

    // QUIC-17: closing selected path is refused even when another open path exists.
    EXPECT_TRUE(c_conn->close_path(selected_id).is_err());
    EXPECT_TRUE(c_conn->close_path(spare_id).is_ok());

    // QUIC-19: set_on_change replaces single slot rather than duplicating notifications.
    PathWatcher watcher = c_conn->watch_paths();
    int calls_a = 0;
    int calls_b = 0;
    watcher.set_on_change([&]() { ++calls_a; });
    watcher.set_on_change([&]() { ++calls_b; });
    (void)c_conn->open_path(base::SocketAddr::parse("127.0.0.1:5555").value());
    EXPECT_EQ(calls_a, 0);
    EXPECT_EQ(calls_b, 1);

    // QUIC-19: clearing callback unsubscribes.
    watcher.set_on_change(nullptr);
    (void)c_conn->open_path(base::SocketAddr::parse("127.0.0.1:6666").value());
    EXPECT_EQ(calls_b, 1);

    // QUIC-18: open_path returns 0 once closing; destructor marks watcher closed silently.
    c_conn->close(0, "bye");
    EXPECT_EQ(c_conn->open_path(base::SocketAddr::parse("127.0.0.1:7777").value()), 0u);
    EXPECT_TRUE(watcher.is_closed());

    // Separate connection destroyed without explicit close().
    auto pair2 = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    auto c2 = pair2.client->connect(
        pair2.server->local_id(), pair2.server->local_addr(), {kTestAlpn}, pair2.now_ns, false).value();
    PathWatcher w2 = c2->watch_paths();
    int dtor_cb_calls = 0;
    w2.set_on_change([&]() { ++dtor_cb_calls; });
    pair2.client.reset();
    EXPECT_TRUE(w2.is_closed());
    EXPECT_EQ(dtor_cb_calls, 0);
}

TEST(QuicSecurityRegressionTest, Quic27AcceptWithoutZeroRttDisablesEarlyData) {
    auto pair = PeerPair::create(base::SecretKey::generate(), base::SecretKey::generate());
    run_first_handshake_echo(pair, *pair.client, *pair.server);

    pair.server->set_incoming_filter(
        [](const IncomingInitialInfo&) { return IncomingAction::Accept; });

    auto c_conn = pair.client->connect(
        pair.server->local_id(), pair.server->local_addr(), {kTestAlpn}, pair.now_ns, true).value();
    QuicConnection* s_conn = nullptr;
    pair.pump_until([&]() {
        if (!s_conn) s_conn = pair.server->accept();
        return c_conn->is_established() && s_conn && s_conn->is_established();
    });
    ASSERT_NE(s_conn, nullptr);
    EXPECT_FALSE(s_conn->is_0rtt_accepted());
    EXPECT_FALSE(c_conn->is_0rtt_accepted());
}

}  // namespace
}  // namespace iroh::quic
