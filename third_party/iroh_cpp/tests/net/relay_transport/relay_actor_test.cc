#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/net/relay_transport/active_relay_actor.hpp"
#include "iroh/net/relay_transport/relay_actor.hpp"
#include "iroh/net/relay_transport/relay_status.hpp"
#include "iroh/relay/ping_tracker.hpp"
#include "iroh/relay/protos/common.hpp"
#include "iroh/relay/protos/relay.hpp"
#include "tests/net/relay_transport/mock_ws_relay_client.hpp"

namespace iroh::net::relay_transport {
namespace {

using base::EndpointId;
using base::RelayUrl;
using base::SecretKey;
using testing::MockRelayEndpointConfig;
using testing::MockWsRelayClient;

SecretKey make_key(uint8_t fill) {
    std::array<uint8_t, 32> seed{};
    seed.fill(fill);
    return SecretKey::from_bytes(seed);
}

/// Starts an echo endpoint connected to `url` on `ws` that echoes back every datagram it receives.
struct EchoPeer {
    EndpointId id;
    std::shared_ptr<ActiveRelayActor> actor;
};

EchoPeer start_echo_endpoint(io::MockEventLoop& loop,
                             MockWsRelayClient& ws,
                             const RelayUrl& url) {
    const SecretKey sk = make_key(8);
    std::shared_ptr<ActiveRelayActor> actor;
    ActiveRelayActorOptions opts{};
    opts.url = url;
    opts.secret_key = sk;
    opts.is_home_relay = true;
    opts.backoff_seed = 12345;
    auto actor_holder = std::make_shared<std::weak_ptr<ActiveRelayActor>>();
    opts.callbacks.on_recv_datagram = [actor_holder, url](RelayRecvDatagram rx) {
        if (auto a = actor_holder->lock()) {
            (void)a->try_send_datagram(RelaySendItem{rx.src, url, std::move(rx.datagrams)});
        }
    };
    actor = ActiveRelayActor::create(loop, ws, std::move(opts));
    *actor_holder = actor;
    actor->start();
    loop.drain_ready();
    return EchoPeer{sk.public_key(), std::move(actor)};
}

// -----------------------------------------------------------------------------
// All 11 unit tests from iroh/src/socket/transports/relay/actor.rs
// -----------------------------------------------------------------------------

TEST(RelayActorTest, CloseAllActiveRelaysSurvivesACancelledTask) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl url1 = RelayUrl::parse("https://relay-1.example.com/").value();
    const RelayUrl url2 = RelayUrl::parse("https://relay-2.example.com/").value();
    ws.add_server(MockRelayEndpointConfig{.relay_url = url1});
    ws.add_server(MockRelayEndpointConfig{.relay_url = url2});

    RelayActorConfig cfg{};
    cfg.secret_key = make_key(0);
    auto actor = RelayActor::create(loop, ws, std::move(cfg), nullptr);

    // Register two active relays, then forcibly abort one BEFORE close_all_active_relays().
    auto a1 = ActiveRelayActor::create(loop, ws, ActiveRelayActorOptions{
                                                     .url = url1,
                                                     .secret_key = make_key(0),
                                                 });
    auto a2 = ActiveRelayActor::create(loop, ws, ActiveRelayActorOptions{
                                                     .url = url2,
                                                     .secret_key = make_key(0),
                                                 });
    actor->register_active_relay_for_test(url1, a1);
    actor->register_active_relay_for_test(url2, a2);
    a1->start();
    a2->start();
    loop.drain_ready();

    // Simulate a cancelled/aborted task prior to shutdown.
    a1->abort();
    EXPECT_TRUE(a1->is_stopped());

    bool done = false;
    actor->close_all_active_relays([&]() { done = true; });
    loop.drain_ready();

    EXPECT_TRUE(done);
    EXPECT_EQ(actor->active_relay_count(), 0U);
    EXPECT_TRUE(a2->is_stopped());
}

TEST(RelayActorTest, NoPreferredRelayDemotesHomeRelay) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl url = RelayUrl::parse("https://relay.invalid/").value();

    RelayActorConfig cfg{};
    cfg.secret_key = make_key(0);
    auto actor = RelayActor::create(loop, ws, std::move(cfg), nullptr);

    auto child = ActiveRelayActor::create(loop, ws, ActiveRelayActorOptions{
                                                        .url = url,
                                                        .secret_key = make_key(0),
                                                        .my_relay = actor->home_relay_watch(),
                                                    });
    actor->register_active_relay_for_test(url, child);

    actor->set_home_relay(url);
    EXPECT_TRUE(child->is_home_relay());
    ASSERT_TRUE(actor->home_relay_watch().get().has_value());
    EXPECT_EQ(actor->home_relay_watch().get()->url, url);

    // No preferred relay -> clears HomeRelayWatch and demotes the child actor.
    actor->set_home_relay(std::nullopt);
    EXPECT_EQ(actor->home_relay_watch().get(), std::nullopt);
    EXPECT_FALSE(child->is_home_relay());
}

TEST(RelayActorTest, TestActiveRelayReconnect) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl url = RelayUrl::parse("https://relay.example.com/").value();
    ws.add_server(MockRelayEndpointConfig{.relay_url = url});

    auto echo = start_echo_endpoint(loop, ws, url);

    auto metrics = std::make_shared<RelayTransportMetrics>();
    std::deque<RelayRecvDatagram> rx_queue;
    ActiveRelayActorOptions opts{};
    opts.url = url;
    opts.secret_key = make_key(1);
    opts.metrics = metrics;
    opts.backoff_seed = 42;
    opts.callbacks.on_recv_datagram = [&](RelayRecvDatagram d) { rx_queue.push_back(std::move(d)); };

    auto actor = ActiveRelayActor::create(loop, ws, std::move(opts));
    actor->start();
    loop.drain_ready();
    ASSERT_TRUE(actor->is_connected());
    ASSERT_TRUE(actor->is_established());

    auto send_recv_hello = [&]() {
        ASSERT_TRUE(actor->try_send_datagram(
            RelaySendItem{echo.id, url, relay::Datagrams::from_string("hello")}));
        loop.drain_ready();
        ASSERT_FALSE(rx_queue.empty());
        auto d = std::move(rx_queue.front());
        rx_queue.pop_front();
        EXPECT_EQ(d.datagrams, relay::Datagrams::from_string("hello"));
    };

    // 1. First echo.
    send_recv_hello();

    // 2. CheckConnection with valid local IP -> pings without reconnecting.
    actor->check_connection(/*force_reconnect=*/false);
    loop.drain_ready();
    EXPECT_EQ(metrics->relay_conns_success, 1U);
    send_recv_hello();

    // 3. CheckConnection with invalid local IP (force_reconnect=true) -> drops & reconnects!
    actor->check_connection(/*force_reconnect=*/true);
    loop.drain_ready();
    ASSERT_TRUE(actor->is_connected());
    send_recv_hello();

    // 4. Stop actor.
    actor->stop();
    loop.drain_ready();
    EXPECT_TRUE(actor->is_stopped());

    // Connected once at startup and once after forced reconnect; both counted closed on stop.
    EXPECT_EQ(metrics->relay_conns_success, 2U);
    EXPECT_EQ(metrics->relay_conns_closed, 2U);

    echo.actor->stop();
    loop.drain_ready();
}

TEST(RelayActorTest, TestActiveRelayInactive) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl url = RelayUrl::parse("https://relay.example.com/").value();
    ws.add_server(MockRelayEndpointConfig{.relay_url = url});

    auto metrics = std::make_shared<RelayTransportMetrics>();
    ActiveRelayActorOptions opts{};
    opts.url = url;
    opts.secret_key = make_key(1);
    opts.metrics = metrics;
    opts.is_home_relay = false;
    opts.backoff_seed = 7;

    auto actor = ActiveRelayActor::create(loop, ws, std::move(opts));
    actor->start();
    loop.drain_ready();

    bool pong_ok = false;
    actor->ping_server([&](bool ok) { pong_ok = ok; });
    loop.drain_ready();
    EXPECT_TRUE(pong_ok);
    EXPECT_EQ(metrics->relay_conns_success, 1U);
    EXPECT_EQ(metrics->relay_conns_closed, 0U);

    // Advance by half of RELAY_INACTIVE_CLEANUP_TIME -> actor stays alive.
    loop.advance_ms(kRelayInactiveCleanupTimeMs / 2);
    EXPECT_FALSE(actor->is_stopped());
    EXPECT_TRUE(actor->is_connected());

    // Advance by another full RELAY_INACTIVE_CLEANUP_TIME -> actor exits cleanly!
    loop.advance_ms(kRelayInactiveCleanupTimeMs);
    EXPECT_TRUE(actor->is_stopped());
    EXPECT_EQ(metrics->relay_conns_closed, metrics->relay_conns_success);
}

TEST(RelayActorTest, UndialableRelayDoesNotStallRelayActorOnNetworkChanges) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl good_url = RelayUrl::parse("https://relay.example.com/").value();
    const RelayUrl bad_url = RelayUrl::parse("x://h/").value();
    ws.add_server(MockRelayEndpointConfig{.relay_url = good_url});

    auto echo = start_echo_endpoint(loop, ws, good_url);

    std::deque<RelayRecvDatagram> rx_queue;
    RelayActorConfig cfg{};
    cfg.secret_key = make_key(1);
    cfg.backoff_seed = 11;
    auto actor = RelayActor::create(loop, ws, std::move(cfg),
                                    [&](RelayRecvDatagram d) { rx_queue.push_back(std::move(d)); });

    // Send to an undialable relay first.
    (void)actor->send(bad_url, make_key(2).public_key(), relay::Datagrams::from_string("lost"));
    loop.drain_ready();

    // Working relay echoes cleanly.
    ASSERT_TRUE(actor->send(good_url, echo.id, relay::Datagrams::from_string("hello")));
    loop.drain_ready();
    ASSERT_FALSE(rx_queue.empty());
    EXPECT_EQ(rx_queue.front().datagrams, relay::Datagrams::from_string("hello"));
    rx_queue.pop_front();

    // 100 rapid network-change checks never stall the actor.
    for (int i = 0; i < 100; ++i) {
        actor->check_connections_after_network_change(/*force_reconnect=*/false);
    }
    loop.drain_ready();

    ASSERT_TRUE(actor->send(good_url, echo.id, relay::Datagrams::from_string("still-working")));
    loop.drain_ready();
    ASSERT_FALSE(rx_queue.empty());
    EXPECT_EQ(rx_queue.front().datagrams, relay::Datagrams::from_string("still-working"));

    actor->close_all_active_relays();
    echo.actor->stop();
    loop.drain_ready();
}

TEST(RelayActorTest, UndialableRelayActorExitsWhenInactive) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl bad_url = RelayUrl::parse("x://h/").value();

    ActiveRelayActorOptions opts{};
    opts.url = bad_url;
    opts.secret_key = make_key(1);
    opts.is_home_relay = false;
    opts.backoff_seed = 99;

    auto actor = ActiveRelayActor::create(loop, ws, std::move(opts));
    actor->start();
    loop.drain_ready();
    EXPECT_FALSE(actor->is_stopped());

    // Advance up to 2x inactive cleanup time -> exits cleanly despite backoff loop!
    loop.advance_ms(kRelayInactiveCleanupTimeMs * 2);
    EXPECT_TRUE(actor->is_stopped());
}

TEST(RelayActorTest, ActiveRelayAnswersRoutesAndExitsWhenServerIgnoresClose) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl url = RelayUrl::parse("https://frozen-close.example.com/").value();
    ws.add_server(MockRelayEndpointConfig{
        .relay_url = url,
        .ignore_client_close = false,
    });

    ActiveRelayActorOptions opts{};
    opts.url = url;
    opts.secret_key = make_key(1);
    opts.backoff_seed = 5;
    auto actor = ActiveRelayActor::create(loop, ws, std::move(opts));
    actor->start();
    loop.drain_ready();
    ASSERT_TRUE(actor->is_connected());

    // Freeze server so it ignores WebSocket Close frames.
    ws.set_ignore_client_close(url, true);

    actor->stop();
    EXPECT_EQ(actor->state(), ActiveRelayActor::State::Closing);

    // Priority route query MUST be answered immediately (false) even while stuck closing!
    std::optional<bool> has_route;
    actor->query_endpoint_route(make_key(2).public_key(), [&](bool r) { has_route = r; });
    loop.drain_ready();
    ASSERT_TRUE(has_route.has_value());
    EXPECT_FALSE(*has_route);
    EXPECT_FALSE(actor->is_stopped());

    // After kCloseTimeoutMs (1s), actor gives up waiting for server close and stops cleanly.
    loop.advance_ms(kCloseTimeoutMs);
    EXPECT_TRUE(actor->is_stopped());
}

TEST(RelayActorTest, UndialableRelayDoesNotBlockDatagramsToOtherRelays) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl good_url = RelayUrl::parse("https://good.example.com/").value();
    const RelayUrl bad_url = RelayUrl::parse("foo://x/").value();
    ws.add_server(MockRelayEndpointConfig{.relay_url = good_url});

    auto echo = start_echo_endpoint(loop, ws, good_url);

    auto metrics = std::make_shared<RelayTransportMetrics>();
    std::deque<RelayRecvDatagram> rx_queue;
    RelayActorConfig cfg{};
    cfg.secret_key = make_key(1);
    cfg.metrics = metrics;
    cfg.backoff_seed = 13;
    auto actor = RelayActor::create(loop, ws, std::move(cfg),
                                    [&](RelayRecvDatagram d) { rx_queue.push_back(std::move(d)); });

    ASSERT_TRUE(actor->send(good_url, echo.id, relay::Datagrams::from_string("hello")));
    loop.drain_ready();
    ASSERT_EQ(rx_queue.size(), 1U);
    rx_queue.pop_front();

    // Flood 100 datagrams to undialable relay (exceeding 64-slot per-actor queue).
    const EndpointId unreachable_peer = make_key(2).public_key();
    for (int i = 0; i < 100; ++i) {
        (void)actor->send(bad_url, unreachable_peer, relay::Datagrams::from_string("lost"));
    }
    EXPECT_GT(metrics->send_relay_queue_full, 0U);

    // Working relay must STILL echo immediately without stalling!
    ASSERT_TRUE(actor->send(good_url, echo.id, relay::Datagrams::from_string("hello-again")));
    loop.drain_ready();
    ASSERT_EQ(rx_queue.size(), 1U);
    EXPECT_EQ(rx_queue.front().datagrams, relay::Datagrams::from_string("hello-again"));

    actor->close_all_active_relays();
    echo.actor->stop();
    loop.drain_ready();
}

TEST(RelayActorTest, TestPingTracker) {
    using namespace std::chrono_literals;
    relay::PingTracker tracker;

    const auto ping0 = tracker.new_ping(0ms);
    EXPECT_FALSE(tracker.check_timeout(1000ms));  // no ping timeout elapsed yet

    EXPECT_TRUE(tracker.pong_received(ping0, 1000ms));
    EXPECT_FALSE(tracker.check_timeout(11000ms));  // ping completed before timeout

    (void)tracker.new_ping(11000ms);
    EXPECT_TRUE(tracker.check_timeout(21000ms));  // ping timeout happened

    (void)tracker.new_ping(21000ms);
    // Advance well past deadline -> timeout happened in the past.
    EXPECT_TRUE(tracker.check_timeout(31001ms));
    // Timeout must only fire once.
    EXPECT_FALSE(tracker.check_timeout(41001ms));
}

TEST(RelayActorTest, TestPrioInboxAnsweredDuringBackoff) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl url = RelayUrl::parse("https://relay.invalid/").value();
    const EndpointId peer = make_key(2).public_key();

    ActiveRelayActorOptions opts{};
    opts.url = url;
    opts.secret_key = make_key(1);
    opts.backoff_seed = 77;
    auto actor = ActiveRelayActor::create(loop, ws, std::move(opts));

    std::optional<bool> backoff_completed;
    actor->enter_backoff_for_test(10'000, [&](bool keep_running) { backoff_completed = keep_running; });
    EXPECT_EQ(actor->state(), ActiveRelayActor::State::Backoff);

    // Query priority inbox during 10s backoff -> answered well before backoff elapses (in 0ms!).
    std::optional<bool> has_route;
    actor->query_endpoint_route(peer, [&](bool r) { has_route = r; });
    loop.advance_ms(1000);  // only 1s of 10s backoff
    ASSERT_TRUE(has_route.has_value());
    EXPECT_FALSE(*has_route);
    EXPECT_FALSE(backoff_completed.has_value());

    // Backoff still completes normally after remaining 9s.
    loop.advance_ms(9000);
    ASSERT_TRUE(backoff_completed.has_value());
    EXPECT_TRUE(*backoff_completed);
}

TEST(RelayActorTest, TestHomeRelayWatchUrlGuard) {
    HomeRelayWatch watch;
    const RelayUrl a = RelayUrl::parse("https://a.example.com").value();
    const RelayUrl b = RelayUrl::parse("https://b.example.com").value();

    // Actor A becomes home and connects.
    watch.set(a, RelayConnectionState::connecting());
    EXPECT_TRUE(watch.set_status(a, RelayConnectionState::connected()));
    EXPECT_EQ(watch.get(), std::optional<RelayStatus>(RelayStatus(a, RelayConnectionState::connected())));

    // RelayActor migrates home to B.
    watch.set(b, RelayConnectionState::connecting());

    // Old actor A tries to write -> silently rejected because URL changed!
    EXPECT_FALSE(watch.set_status(a, RelayConnectionState::disconnected(nullptr)));
    EXPECT_EQ(watch.get(), std::optional<RelayStatus>(RelayStatus(b, RelayConnectionState::connecting())));

    // Actor B writes normally.
    EXPECT_TRUE(watch.set_status(b, RelayConnectionState::connected()));
    EXPECT_EQ(watch.get(), std::optional<RelayStatus>(RelayStatus(b, RelayConnectionState::connected())));
}

// -----------------------------------------------------------------------------
// Additional coverage for Status, Restarting, EndpointGone, Auth Tokens, Min Protocol & Backoff
// -----------------------------------------------------------------------------

TEST(RelayActorTest, HandlesStatusRestartingEndpointGoneAuthAndMinProtocol) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl auth_url = RelayUrl::parse("https://auth-relay.example.com/").value();
    const RelayUrl v2_only_url = RelayUrl::parse("https://v2-only.example.com/").value();

    ws.add_server(MockRelayEndpointConfig{
        .relay_url = auth_url,
        .min_protocol_version = relay::ProtocolVersion::V1,
        .enable_v3_urls = true,
        .required_auth_token = std::string("secret+tok"),
    });
    ws.add_server(MockRelayEndpointConfig{
        .relay_url = v2_only_url,
        .min_protocol_version = relay::ProtocolVersion::V1,
        .enable_v3_urls = false,  // Only offers V2/V1 -> rejects V3-only client with HTTP 426.
    });

    // 1. Native header auth + Status/Restarting/EndpointGone handling.
    std::vector<relay::StatusCode> statuses;
    bool saw_restarting = false;
    std::chrono::milliseconds got_reconnect_in{0};
    std::chrono::milliseconds got_try_for{0};
    std::optional<EndpointId> gone_peer;

    auto metrics = std::make_shared<RelayTransportMetrics>();
    RelayActorConfig cfg{};
    cfg.secret_key = make_key(30);
    cfg.relay_map = relay::RelayMap::from_url(auth_url).with_auth_token("secret+tok");
    cfg.use_query_token = false;  // Native Authorization: Bearer header
    cfg.metrics = metrics;
    cfg.backoff_seed = 123;
    cfg.on_relay_status = [&](const RelayUrl&, relay::StatusCode st) { statuses.push_back(st); };
    cfg.on_relay_restarting = [&](const RelayUrl&, std::chrono::milliseconds r,
                                  std::chrono::milliseconds t) {
        saw_restarting = true;
        got_reconnect_in = r;
        got_try_for = t;
    };
    cfg.on_endpoint_gone = [&](const RelayUrl&, const EndpointId& ep) { gone_peer = ep; };

    auto actor = RelayActor::create(loop, ws, std::move(cfg), nullptr);
    actor->set_home_relay(auth_url);
    loop.drain_ready();

    auto active = actor->get_active_relay(auth_url);
    ASSERT_NE(active, nullptr);
    ASSERT_TRUE(active->is_connected());
    EXPECT_EQ(active->negotiated_version(), std::optional<relay::ProtocolVersion>(relay::ProtocolVersion::V3));

    // Verify Authorization: Bearer header was sent and ?token= was NOT appended.
    ASSERT_FALSE(ws.recorded_connects().empty());
    EXPECT_EQ(ws.recorded_connects().back().url.find("?token="), std::string::npos);
    bool saw_bearer = false;
    for (const auto& h : ws.recorded_connects().back().extra_headers) {
        if (h.name == "Authorization" && h.value == "Bearer secret+tok") {
            saw_bearer = true;
        }
    }
    EXPECT_TRUE(saw_bearer);

    // Deliver Status::RateLimited twice -> metric incremented ONCE per connection!
    const EndpointId my_id = make_key(30).public_key();
    ASSERT_TRUE(ws.send_server_frame(
        auth_url, my_id, relay::RelayToClientFrame::make_status(relay::StatusCode::rate_limited())));
    ASSERT_TRUE(ws.send_server_frame(
        auth_url, my_id, relay::RelayToClientFrame::make_status(relay::StatusCode::rate_limited())));
    ASSERT_TRUE(ws.send_server_frame(
        auth_url, my_id,
        relay::RelayToClientFrame::make_status(relay::StatusCode::same_endpoint_id_connected())));
    ASSERT_TRUE(ws.send_server_frame(
        auth_url, my_id,
        relay::RelayToClientFrame::make_restarting(std::chrono::milliseconds(250),
                                                   std::chrono::milliseconds(4000))));

    // Simulate incoming datagram from remote peer -> route learned -> EndpointGone clears route!
    const EndpointId peer_id = make_key(31).public_key();
    ASSERT_TRUE(ws.send_server_frame(
        auth_url, my_id,
        relay::RelayToClientFrame::make_datagrams(peer_id, relay::Datagrams::from_string("hi"))));
    loop.drain_ready();
    EXPECT_TRUE(active->has_endpoint_route(peer_id));

    ASSERT_TRUE(ws.send_server_frame(auth_url, my_id,
                                     relay::RelayToClientFrame::make_endpoint_gone(peer_id)));
    loop.drain_ready();

    EXPECT_FALSE(active->has_endpoint_route(peer_id));
    EXPECT_EQ(gone_peer, std::optional<EndpointId>(peer_id));
    EXPECT_EQ(metrics->relay_conns_ratelimited, 1U);
    ASSERT_EQ(statuses.size(), 3U);
    EXPECT_TRUE(statuses[0].is_rate_limited());
    EXPECT_TRUE(statuses[2].is_same_endpoint_id_connected());
    EXPECT_TRUE(saw_restarting);
    EXPECT_EQ(got_reconnect_in, std::chrono::milliseconds(250));
    EXPECT_EQ(got_try_for, std::chrono::milliseconds(4000));

    // 2. WASM query-token mode (`use_query_token = true`) authenticates via ?token=.
    RelayActorConfig wasm_cfg{};
    wasm_cfg.secret_key = make_key(32);
    wasm_cfg.relay_map = relay::RelayMap::from_url(auth_url).with_auth_token("secret+tok");
    wasm_cfg.use_query_token = true;
    auto wasm_actor = RelayActor::create(loop, ws, std::move(wasm_cfg), nullptr);
    wasm_actor->set_home_relay(auth_url);
    loop.drain_ready();
    ASSERT_TRUE(wasm_actor->home_relay_watch().is_online());
    EXPECT_NE(ws.recorded_connects().back().url.find("?token=secret%2Btok"), std::string::npos);

    // 3. Min protocol V3 against V2-only server -> HTTP 426 classified as NoCommonProtocolVersion!
    RelayActorConfig v3_cfg{};
    v3_cfg.secret_key = make_key(33);
    v3_cfg.min_protocol_version = relay::ProtocolVersion::V3;
    v3_cfg.backoff_seed = 99;
    auto v3_actor = RelayActor::create(loop, ws, std::move(v3_cfg), nullptr);
    v3_actor->set_home_relay(v2_only_url);
    loop.drain_ready();

    auto st = v3_actor->home_relay_watch().get();
    ASSERT_TRUE(st.has_value());
    EXPECT_TRUE(st->state.is_disconnected());
    ASSERT_NE(st->state.last_failure(), nullptr);
    EXPECT_TRUE(st->state.last_failure()->is_protocol_incompatible());

    // 4. Verify ExponentialBackoff bounds [10ms, 16000ms] + reset.
    ExponentialBackoff backoff(kBackoffMinDelayMs, kBackoffMaxDelayMs, 42);
    int64_t prev_max = 0;
    for (int i = 0; i < 20; ++i) {
        const int64_t d = backoff.next_delay_ms();
        EXPECT_GE(d, kBackoffMinDelayMs);
        EXPECT_LE(d, kBackoffMaxDelayMs);
        prev_max = std::max(prev_max, d);
    }
    EXPECT_EQ(prev_max, kBackoffMaxDelayMs);
    backoff.reset();
    EXPECT_EQ(backoff.attempts(), 0U);
    EXPECT_LE(backoff.next_delay_ms(), 20);

    actor->close_all_active_relays();
    wasm_actor->close_all_active_relays();
    v3_actor->close_all_active_relays();
    loop.drain_ready();
}

TEST(RelayActorTest, SendBinaryFailureDuringHandshakeAndPingReplyDoesNotCrash) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl url = RelayUrl::parse("https://flaky-write.example.com/").value();
    ws.add_server(MockRelayEndpointConfig{
        .relay_url = url,
        .fail_next_send_binary_count = 1,  // Fail sending ClientAuth during first handshake!
    });

    auto metrics = std::make_shared<RelayTransportMetrics>();
    ActiveRelayActorOptions opts{};
    opts.url = url;
    opts.secret_key = make_key(40);
    opts.metrics = metrics;
    opts.is_home_relay = true;
    opts.backoff_seed = 7;

    auto actor = ActiveRelayActor::create(loop, ws, std::move(opts));
    actor->start();
    loop.drain_ready();

    // First attempt failed during ClientAuth write without crashing and counted failure ONCE.
    EXPECT_EQ(actor->state(), ActiveRelayActor::State::Backoff);
    EXPECT_EQ(metrics->relay_conns_failed, 1U);
    EXPECT_EQ(metrics->relay_conns_success, 0U);

    // Advance past initial backoff -> second attempt succeeds cleanly.
    loop.advance_ms(50);
    ASSERT_TRUE(actor->is_connected());
    ASSERT_TRUE(actor->is_established());
    EXPECT_EQ(metrics->relay_conns_success, 1U);

    // Now fail send_binary() while replying with Pong to a server-initiated Ping!
    ws.set_fail_next_send_binary(url, 1);
    const EndpointId my_id = make_key(40).public_key();
    const std::array<uint8_t, 8> srv_ping = {9, 8, 7, 6, 5, 4, 3, 2};
    ASSERT_TRUE(ws.send_server_frame(url, my_id, relay::RelayToClientFrame::make_ping(srv_ping)));
    loop.drain_ready();

    // Must not crash, counted closed once, and reconnected immediately since connection was established.
    EXPECT_EQ(metrics->relay_conns_closed, 1U);
    EXPECT_TRUE(actor->is_connected());
    EXPECT_EQ(metrics->relay_conns_success, 2U);

    actor->stop();
    loop.drain_ready();
}

TEST(RelayActorTest, ReentrantCloseInHomeRelayWatchDoesNotSpawnNewActor) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl url = RelayUrl::parse("https://reentrant-close.example.com/").value();
    ws.add_server(MockRelayEndpointConfig{.relay_url = url});

    RelayActorConfig cfg{};
    cfg.secret_key = make_key(41);
    auto actor = RelayActor::create(loop, ws, std::move(cfg), nullptr);

    bool watcher_called = false;
    actor->home_relay_watch().subscribe([&](const std::optional<RelayStatus>& status) {
        if (status.has_value() && !watcher_called) {
            watcher_called = true;
            actor->close_all_active_relays();
        }
    });

    actor->set_home_relay(url);
    loop.drain_ready();

    EXPECT_TRUE(watcher_called);
    EXPECT_TRUE(actor->is_closed());
    EXPECT_EQ(actor->active_relay_count(), 0U);
    EXPECT_EQ(ws.connect_attempts(), 0U);
}

}  // namespace
}  // namespace iroh::net::relay_transport
