#include <gtest/gtest.h>

#include <type_traits>

#include <blake3.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/relay/client_session.hpp"
#include "tests/relay/mock_relay_server.hpp"

namespace iroh::relay {
namespace {

using base::EndpointId;
using base::RelayUrl;
using base::SecretKey;
using testing::MockRelayServer;
using testing::MockRelayServerConfig;

SecretKey make_key(uint8_t seed_byte) {
    std::array<uint8_t, 32> seed{};
    seed.fill(seed_byte);
    return SecretKey::from_bytes(seed);
}

class FixedKeyingMaterial final : public KeyingMaterialExporter {
public:
    explicit FixedKeyingMaterial(uint64_t secret) : secret_(secret) {}

    std::optional<std::vector<uint8_t>> export_keying_material(
        size_t out_len,
        std::span<const uint8_t> label,
        std::optional<std::span<const uint8_t>> context) const override {
        std::array<uint8_t, BLAKE3_OUT_LEN> lk{};
        blake3_hasher h1;
        blake3_hasher_init(&h1);
        blake3_hasher_update(&h1, label.data(), label.size());
        blake3_hasher_finalize(&h1, lk.data(), lk.size());

        std::array<uint8_t, BLAKE3_OUT_LEN> ck{};
        blake3_hasher h2;
        blake3_hasher_init_keyed(&h2, lk.data());
        if (context.has_value()) {
            blake3_hasher_update(&h2, context->data(), context->size());
        }
        blake3_hasher_finalize(&h2, ck.data(), ck.size());

        std::array<uint8_t, 8> le{};
        for (size_t i = 0; i < 8; ++i) {
            le[i] = static_cast<uint8_t>((secret_ >> (i * 8)) & 0xFFU);
        }
        std::vector<uint8_t> out(out_len, 0);
        blake3_hasher h3;
        blake3_hasher_init_keyed(&h3, ck.data());
        blake3_hasher_update(&h3, le.data(), le.size());
        blake3_hasher_finalize(&h3, out.data(), out.size());
        return out;
    }

private:
    uint64_t secret_;
};

// -----------------------------------------------------------------------------
// client.rs tests (3): oversized isolation, protocol negotiation matrix, downgrade defense
// -----------------------------------------------------------------------------

TEST(ClientSessionTest, OversizedPayloadDoesNotDisconnectRecipient) {
    const RelayUrl url = RelayUrl::parse("http://127.0.0.1:3340").value();
    auto server_res = MockRelayServer::create(MockRelayServerConfig{
        .min_protocol_version = ProtocolVersion::V1,
        .relay_urls = std::nullopt,
        .key_cache_capacity = 1024,
    });
    ASSERT_TRUE(server_res.is_ok());
    MockRelayServer server = std::move(server_res).value();

    const SecretKey a_sk = make_key(1);
    const SecretKey b_sk = make_key(2);
    const SecretKey c_sk = make_key(3);
    const EndpointId b_key = b_sk.public_key();

    RelayClientSession a(RelayClientConfig{.relay_url = url, .secret_key = a_sk});
    RelayClientSession b(RelayClientConfig{.relay_url = url, .secret_key = b_sk});
    RelayClientSession c(RelayClientConfig{.relay_url = url, .secret_key = c_sk});

    auto a_id = server.connect_client(a);
    auto b_id = server.connect_client(b);
    auto c_id = server.connect_client(c);
    ASSERT_TRUE(a_id.is_ok());
    ASSERT_TRUE(b_id.is_ok());
    ASSERT_TRUE(c_id.is_ok());

    // Drain initial HandshakeComplete events.
    (void)a.drain_events();
    (void)b.drain_events();
    (void)c.drain_events();

    // Frame type (1) + EndpointId (32) + ECN (1) = 34 bytes; payload MAX_PACKET_SIZE - 33 is 1 byte over.
    const auto oversized_msg = ClientToRelayFrame::make_datagrams(
        b_key, Datagrams(EcnCodepoint::None, std::nullopt,
                         std::vector<uint8_t>(kMaxPacketSize - 33, 0)));

    // Client-side send_frame also protects against sending oversized frames.
    auto client_check = a.send_frame(oversized_msg);
    ASSERT_TRUE(client_check.is_err());
    EXPECT_EQ(client_check.error().kind, SendErrorKind::ExceedsMaxPacketSize);
    EXPECT_EQ(client_check.error().size, kMaxPacketSize + 1);

    // Inject raw oversized bytes bypassing client check -> A is disconnected, B sees nothing.
    server.inject_raw_from_client(a_id.value(), oversized_msg.encode());
    EXPECT_FALSE(server.is_client_connected(a_id.value()));
    EXPECT_TRUE(a.is_closed());

    EXPECT_TRUE(server.is_client_connected(b_id.value()));
    EXPECT_TRUE(b.is_connected());
    EXPECT_FALSE(b.has_events());

    // B still receives traffic from C.
    ASSERT_TRUE(c.send_datagrams(b_key, Datagrams::from_string("still here")).is_ok());
    server.pump_from_client(c_id.value());

    auto b_ev = b.pop_event();
    ASSERT_TRUE(b_ev.has_value());
    auto* recv = std::get_if<SessionEvent::FrameReceived>(&b_ev->data);
    ASSERT_NE(recv, nullptr);
    auto* dgrams = std::get_if<RelayToClientFrame::DatagramsMsg>(&recv->frame.body);
    ASSERT_NE(dgrams, nullptr);
    EXPECT_EQ(dgrams->remote_endpoint_id, c_sk.public_key());
    const std::string text(dgrams->datagrams.contents.begin(), dgrams->datagrams.contents.end());
    EXPECT_EQ(text, "still here");
}

TEST(ClientSessionTest, ProtocolNegotiationMatrix) {
    using enum ProtocolVersion;
    const RelayUrl url = RelayUrl::parse("http://127.0.0.1:3340/").value();
    const RelayUrls server_urls = RelayUrls::create(std::span<const RelayUrl>(&url, 1)).value();

    struct Case {
        ProtocolVersion client_min;
        ProtocolVersion server_min;
        bool has_relay_urls;
        std::optional<ProtocolVersion> expected;
    };

    const std::vector<Case> cases = {
        {V1, V1, false, V2},
        {V1, V1, true, V3},
        {V1, V2, false, V2},
        {V1, V3, true, V3},
        {V3, V1, true, V3},
        {V3, V1, false, std::nullopt},
    };

    for (const auto& tc : cases) {
        auto server_res = MockRelayServer::create(MockRelayServerConfig{
            .min_protocol_version = tc.server_min,
            .relay_urls = tc.has_relay_urls ? std::optional<RelayUrls>(server_urls) : std::nullopt,
        });
        ASSERT_TRUE(server_res.is_ok());
        MockRelayServer server = std::move(server_res).value();

        RelayClientSession client(RelayClientConfig{
            .relay_url = url,
            .secret_key = make_key(7),
            .min_protocol_version = tc.client_min,
        });

        auto res = server.connect_client(client);
        if (tc.expected.has_value()) {
            ASSERT_TRUE(res.is_ok()) << "client=" << tc.client_min << " server=" << tc.server_min
                                     << " urls=" << tc.has_relay_urls << " err=" << res.error().message;
            EXPECT_EQ(client.negotiated_version(), tc.expected);
            EXPECT_TRUE(client.is_connected());
        } else {
            ASSERT_TRUE(res.is_err());
            EXPECT_EQ(res.error().kind, ConnectErrorKind::NoCommonProtocolVersion);
            EXPECT_EQ(res.error().min_version, std::optional<ProtocolVersion>(tc.client_min));
            EXPECT_TRUE(client.is_closed());
        }
    }

    // A server cannot require V3 without relay_urls configured.
    auto invalid_server = MockRelayServer::create(MockRelayServerConfig{
        .min_protocol_version = V3,
        .relay_urls = std::nullopt,
    });
    EXPECT_TRUE(invalid_server.is_err());
}

TEST(ClientSessionTest, RejectsDowngradeBeforeSigning) {
    const RelayUrl url = RelayUrl::parse("http://127.0.0.1:3340/").value();

    // Malicious server forces `iroh-relay-v2` even though client requires V3.
    auto server_res = MockRelayServer::create(MockRelayServerConfig{
        .min_protocol_version = ProtocolVersion::V1,
        .relay_urls = std::nullopt,
        .malicious_subprotocol_override = std::string("iroh-relay-v2"),
    });
    ASSERT_TRUE(server_res.is_ok());
    MockRelayServer server = std::move(server_res).value();

    RelayClientSession client(RelayClientConfig{
        .relay_url = url,
        .secret_key = make_key(7),
        .min_protocol_version = ProtocolVersion::V3,
    });

    auto res = server.connect_client(client);
    ASSERT_TRUE(res.is_err());
    EXPECT_EQ(res.error().kind, ConnectErrorKind::BadVersionHeader);
    EXPECT_EQ(res.error().server_version, std::optional<std::string>("iroh-relay-v2"));
    EXPECT_TRUE(client.is_closed());
    EXPECT_FALSE(client.did_sign_challenge());
    EXPECT_FALSE(client.has_outgoing());

    // Even if the malicious server still sends a ServerChallenge frame on the wire,
    // the closed client refuses to sign it and emits zero frames.
    const ServerChallenge ch = ServerChallenge::generate();
    auto late_res = client.on_binary_message(ch.encode_frame());
    EXPECT_TRUE(late_res.is_err());
    EXPECT_FALSE(client.did_sign_challenge());
    EXPECT_FALSE(client.has_outgoing());
}

// -----------------------------------------------------------------------------
// streams.rs / WebSocket framing & session lifecycle tests (3+)
// -----------------------------------------------------------------------------

TEST(ClientSessionTest, WsBinaryFramingAndCloseHandling) {
    const RelayUrl url = RelayUrl::parse("https://relay.example.com/").value();
    const RelayUrls urls = RelayUrls::create(std::span<const RelayUrl>(&url, 1)).value();
    auto server = MockRelayServer::create(MockRelayServerConfig{
                                              .min_protocol_version = ProtocolVersion::V1,
                                              .relay_urls = urls,
                                          })
                      .value();

    RelayClientSession client(RelayClientConfig{
        .relay_url = url,
        .secret_key = make_key(11),
    });

    // Cannot send before handshake completes.
    auto pre_send = client.send_ping(std::chrono::milliseconds(0));
    ASSERT_TRUE(pre_send.is_err());
    EXPECT_EQ(pre_send.error().kind, SendErrorKind::NotConnected);

    auto conn_id = server.connect_client(client);
    ASSERT_TRUE(conn_id.is_ok());

    auto ev = client.pop_event();
    ASSERT_TRUE(ev.has_value());
    auto* done = std::get_if<SessionEvent::HandshakeComplete>(&ev->data);
    ASSERT_NE(done, nullptr);
    EXPECT_EQ(done->protocol_version, ProtocolVersion::V3);

    // Server sends EndpointGone and Restarting frames.
    const EndpointId peer = make_key(99).public_key();
    ASSERT_TRUE(server.send_to_client(conn_id.value(), RelayToClientFrame::make_endpoint_gone(peer))
                    .is_ok());
    ASSERT_TRUE(server
                    .send_to_client(conn_id.value(),
                                    RelayToClientFrame::make_restarting(
                                        std::chrono::milliseconds(150),
                                        std::chrono::milliseconds(5000)))
                    .is_ok());

    auto events = client.drain_events();
    ASSERT_EQ(events.size(), 2U);
    EXPECT_EQ(std::get<SessionEvent::FrameReceived>(events[0].data).frame,
              RelayToClientFrame::make_endpoint_gone(peer));
    EXPECT_EQ(std::get<SessionEvent::FrameReceived>(events[1].data).frame,
              RelayToClientFrame::make_restarting(std::chrono::milliseconds(150),
                                                  std::chrono::milliseconds(5000)));

    // Graceful WebSocket close transitions cleanly and blocks further sends.
    client.on_websocket_close(1000, "bye");
    EXPECT_TRUE(client.is_closed());
    auto close_ev = client.pop_event();
    ASSERT_TRUE(close_ev.has_value());
    auto* closed = std::get_if<SessionEvent::Closed>(&close_ev->data);
    ASSERT_NE(closed, nullptr);
    EXPECT_TRUE(closed->graceful);
    EXPECT_EQ(closed->ws_code, 1000U);
    EXPECT_EQ(closed->reason, "bye");

    auto post_send = client.send_ping(std::chrono::milliseconds(100));
    ASSERT_TRUE(post_send.is_err());
    EXPECT_EQ(post_send.error().kind, SendErrorKind::NotConnected);
}

TEST(ClientSessionTest, WsRejectsTextFrame) {
    const RelayUrl url = RelayUrl::parse("https://relay.example.com/").value();
    auto server = MockRelayServer::create(MockRelayServerConfig{}).value();
    RelayClientSession client(RelayClientConfig{
        .relay_url = url,
        .secret_key = make_key(12),
    });
    ASSERT_TRUE(server.connect_client(client).is_ok());
    (void)client.drain_events();

    // Text frames are illegal in iroh-relay (must be Binary frames only).
    ConnectError err = client.on_text_message("hello text");
    EXPECT_EQ(err.kind, ConnectErrorKind::ProtocolError);
    EXPECT_TRUE(client.is_closed());

    auto ev = client.pop_event();
    ASSERT_TRUE(ev.has_value());
    auto* closed = std::get_if<SessionEvent::Closed>(&ev->data);
    ASSERT_NE(closed, nullptr);
    EXPECT_FALSE(closed->graceful);
    ASSERT_TRUE(closed->error.has_value());
    EXPECT_EQ(closed->error->kind, ConnectErrorKind::ProtocolError);
}

TEST(ClientSessionTest, WsPingPongAutoReplyAndTimeout) {
    using namespace std::chrono_literals;
    const RelayUrl url = RelayUrl::parse("https://relay.example.com/").value();
    auto server = MockRelayServer::create(MockRelayServerConfig{}).value();
    RelayClientSession client(RelayClientConfig{
        .relay_url = url,
        .secret_key = make_key(13),
    });
    auto conn_id = server.connect_client(client);
    ASSERT_TRUE(conn_id.is_ok());
    (void)client.drain_events();

    // 1. Server sends Ping -> client automatically enqueues matching Pong.
    const std::array<uint8_t, 8> srv_ping = {1, 2, 3, 4, 5, 6, 7, 8};
    ASSERT_TRUE(
        server.send_to_client(conn_id.value(), RelayToClientFrame::make_ping(srv_ping), 100ms)
            .is_ok());
    auto out = client.pop_outgoing();
    ASSERT_TRUE(out.has_value());
    auto decoded_pong = ClientToRelayFrame::decode(*out, KeyCache::disabled());
    ASSERT_TRUE(decoded_pong.is_ok());
    EXPECT_EQ(decoded_pong.value(), ClientToRelayFrame::make_pong(srv_ping));

    // 2. Client sends Ping -> server replies with Pong -> PingTracker records RTT.
    auto ping_res = client.send_ping(200ms);
    ASSERT_TRUE(ping_res.is_ok());
    EXPECT_TRUE(client.ping_tracker().has_pending_ping());

    server.pump_from_client(conn_id.value(), 250ms);
    EXPECT_FALSE(client.ping_tracker().has_pending_ping());
    EXPECT_EQ(client.ping_tracker().last_rtt(), std::optional<std::chrono::microseconds>(50ms));
    EXPECT_EQ(client.ping_tracker().ping_timeout(), 500ms);

    // 3. Unanswered client Ping triggers PingTimedOut at deadline.
    ASSERT_TRUE(client.send_ping(1000ms).is_ok());
    EXPECT_FALSE(client.check_ping_timeout(1499ms));
    EXPECT_TRUE(client.check_ping_timeout(1500ms));

    auto events = client.drain_events();
    bool saw_timeout = false;
    for (const auto& ev : events) {
        if (std::holds_alternative<SessionEvent::PingTimedOut>(ev.data)) {
            saw_timeout = true;
        }
    }
    EXPECT_TRUE(saw_timeout);
}

TEST(ClientSessionTest, AuthTokenHeaderVsQueryAndKeyMaterial0Rtt) {
    const RelayUrl url = RelayUrl::parse("https://relay.example.com/prefix").value();
    const RelayUrls urls = RelayUrls::create(std::span<const RelayUrl>(&url, 1)).value();
    auto server = MockRelayServer::create(MockRelayServerConfig{
                                              .min_protocol_version = ProtocolVersion::V1,
                                              .relay_urls = urls,
                                              .required_auth_token = std::string("s3cr3t+tok"),
                                          })
                      .value();

    // Native header mode with 0-RTT TLS keying material exporter.
    FixedKeyingMaterial exporter(777);
    RelayClientSession native_client(RelayClientConfig{
        .relay_url = url,
        .secret_key = make_key(20),
        .auth_token = std::string("s3cr3t+tok"),
        .use_query_auth_token = false,
    });
    auto native_req = native_client.build_connect_request(&exporter);
    ASSERT_TRUE(native_req.is_ok());
    EXPECT_EQ(native_req.value().ws_url, "wss://relay.example.com/prefix/relay");
    EXPECT_EQ(native_req.value().authorization_header,
              std::optional<std::string>("Bearer s3cr3t+tok"));
    EXPECT_TRUE(native_req.value().client_auth_header.has_value());

    auto native_id = server.connect_client(native_client, &exporter, &exporter);
    ASSERT_TRUE(native_id.is_ok());
    EXPECT_EQ(server.client_auth_mechanism(native_id.value()),
              std::optional<AuthMechanism>(AuthMechanism::SignedKeyMaterial));

    // WASM query-parameter auth token mode (no headers, challenge-response).
    RelayClientSession wasm_client(RelayClientConfig{
        .relay_url = url,
        .secret_key = make_key(21),
        .auth_token = std::string("s3cr3t+tok"),
        .use_query_auth_token = true,
    });
    auto wasm_req = wasm_client.build_connect_request();
    ASSERT_TRUE(wasm_req.is_ok());
    EXPECT_EQ(wasm_req.value().ws_url,
              "wss://relay.example.com/prefix/relay?token=s3cr3t%2Btok");
    EXPECT_FALSE(wasm_req.value().authorization_header.has_value());

    auto wasm_id = server.connect_client(wasm_client);
    ASSERT_TRUE(wasm_id.is_ok());
    EXPECT_EQ(server.client_auth_mechanism(wasm_id.value()),
              std::optional<AuthMechanism>(AuthMechanism::SignedChallenge));

    // Invalid HTTP header token rejected before connecting.
    RelayClientSession bad_tok_client(RelayClientConfig{
        .relay_url = url,
        .secret_key = make_key(22),
        .auth_token = std::string("bad\r\ninjection"),
        .use_query_auth_token = false,
    });
    auto bad_req = bad_tok_client.build_connect_request();
    ASSERT_TRUE(bad_req.is_err());
    EXPECT_EQ(bad_req.error().kind, ConnectErrorKind::InvalidAuthToken);
}

TEST(ClientSessionTest, SameEndpointIdStatusAndBadSubprotocolHeader) {
    const RelayUrl url = RelayUrl::parse("https://relay.example.com/").value();
    const RelayUrls urls = RelayUrls::create(std::span<const RelayUrl>(&url, 1)).value();
    auto server = MockRelayServer::create(MockRelayServerConfig{
                                              .min_protocol_version = ProtocolVersion::V1,
                                              .relay_urls = urls,
                                          })
                      .value();

    // Missing / unknown subprotocol rejected with BadVersionHeader before signing.
    {
        RelayClientSession s(RelayClientConfig{.relay_url = url, .secret_key = make_key(30)});
        auto res = s.on_websocket_open(std::nullopt);
        ASSERT_TRUE(res.is_err());
        EXPECT_EQ(res.error().kind, ConnectErrorKind::BadVersionHeader);
        EXPECT_TRUE(s.is_closed());
        EXPECT_FALSE(s.did_sign_challenge());
    }
    {
        RelayClientSession s(RelayClientConfig{.relay_url = url, .secret_key = make_key(30)});
        auto res = s.on_websocket_open("iroh-relay-v99");
        ASSERT_TRUE(res.is_err());
        EXPECT_EQ(res.error().kind, ConnectErrorKind::BadVersionHeader);
        EXPECT_TRUE(s.is_closed());
    }

    // Second client with same EndpointId triggers Status::SameEndpointIdConnected on first client.
    const SecretKey shared_sk = make_key(31);
    RelayClientSession first(RelayClientConfig{.relay_url = url, .secret_key = shared_sk});
    RelayClientSession second(RelayClientConfig{.relay_url = url, .secret_key = shared_sk});

    ASSERT_TRUE(server.connect_client(first).is_ok());
    (void)first.drain_events();

    ASSERT_TRUE(server.connect_client(second).is_ok());

    auto ev = first.pop_event();
    ASSERT_TRUE(ev.has_value());
    auto* frame_ev = std::get_if<SessionEvent::FrameReceived>(&ev->data);
    ASSERT_NE(frame_ev, nullptr);
    EXPECT_EQ(frame_ev->frame,
              RelayToClientFrame::make_status(StatusCode::same_endpoint_id_connected()));

    // Version-disallowed Health frame delivered in V3 closes session with ProtocolError.
    auto bad_health =
        first.on_binary_message(RelayToClientFrame::make_health("v1 only").encode());
    ASSERT_TRUE(bad_health.is_err());
    EXPECT_EQ(bad_health.error().kind, ConnectErrorKind::ProtocolError);
    EXPECT_TRUE(first.is_closed());
}

TEST(ClientSessionTest, RejectsUnsafeRelayUrlBeforeSigningV3Challenge) {
    // Empty / default-constructed RelayUrl must fail both build_connect_request and
    // direct on_websocket_open without signing any challenge.
    {
        RelayClientSession s(RelayClientConfig{
            .relay_url = RelayUrl{},
            .secret_key = make_key(40),
            .min_protocol_version = ProtocolVersion::V3,
        });
        auto req = s.build_connect_request();
        ASSERT_TRUE(req.is_err());
        EXPECT_EQ(req.error().kind, ConnectErrorKind::InvalidRelayUrl);

        auto open = s.on_websocket_open("iroh-relay-v3");
        ASSERT_TRUE(open.is_err());
        EXPECT_EQ(open.error().kind, ConnectErrorKind::InvalidRelayUrl);
        EXPECT_TRUE(s.is_closed());
        EXPECT_FALSE(s.did_sign_challenge());
    }

    // If a RelayUrl with userinfo parses, ClientSession still refuses it before signing.
    auto userinfo_url = RelayUrl::parse("https://user@relay.example.com/");
    if (userinfo_url.is_ok()) {
        RelayClientSession s(RelayClientConfig{
            .relay_url = userinfo_url.value(),
            .secret_key = make_key(41),
            .min_protocol_version = ProtocolVersion::V3,
        });
        auto req = s.build_connect_request();
        ASSERT_TRUE(req.is_err());
        EXPECT_EQ(req.error().kind, ConnectErrorKind::InvalidRelayUrl);

        auto open = s.on_websocket_open("iroh-relay-v3");
        ASSERT_TRUE(open.is_err());
        EXPECT_EQ(open.error().kind, ConnectErrorKind::InvalidRelayUrl);
        EXPECT_FALSE(s.did_sign_challenge());
    }
}

TEST(ClientSessionTest, IsNonCopyableAndMovable) {
    static_assert(!std::is_copy_constructible_v<RelayClientSession>);
    static_assert(!std::is_copy_assignable_v<RelayClientSession>);
    static_assert(std::is_move_constructible_v<RelayClientSession>);
    static_assert(std::is_move_assignable_v<RelayClientSession>);
}

}  // namespace
}  // namespace iroh::relay
