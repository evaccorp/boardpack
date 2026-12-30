#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <deque>
#include <limits>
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
    const RelayUrl bad_url = RelayUrl::parse("https://undialable.example.invalid/").value();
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

// -----------------------------------------------------------------------------
// Security regression tests (NET-2, NET-3, NET-4, NET-5, NET-6)
// -----------------------------------------------------------------------------

TEST(RelayActorTest, UntrustedPeerRelayCannotHijackRoutesToTargetRelay) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl home_url = RelayUrl::parse("https://home.example.com/").value();
    const RelayUrl evil_url = RelayUrl::parse("https://evil-peer-relay.example.com/").value();
    const RelayUrl bob_url = RelayUrl::parse("https://bob-relay.example.com/").value();

    ws.add_server(MockRelayEndpointConfig{.relay_url = home_url});
    ws.add_server(MockRelayEndpointConfig{.relay_url = evil_url});
    ws.add_server(MockRelayEndpointConfig{.relay_url = bob_url});

    auto bob_echo = start_echo_endpoint(loop, ws, bob_url);

    std::deque<RelayRecvDatagram> rx_queue;
    RelayActorConfig cfg{};
    cfg.secret_key = make_key(50);
    cfg.relay_map = relay::RelayMap::from_url(home_url);
    cfg.backoff_seed = 77;
    auto actor = RelayActor::create(loop, ws, std::move(cfg),
                                    [&](RelayRecvDatagram d) { rx_queue.push_back(std::move(d)); });

    actor->set_home_relay(home_url);
    loop.drain_ready();

    // Connect transiently to an untrusted third-party peer relay (`evil_url`, NOT in relay_map).
    const EndpointId attacker_id = make_key(51).public_key();
    ASSERT_TRUE(actor->send(evil_url, attacker_id, relay::Datagrams::from_string("hi")));
    loop.drain_ready();
    auto evil_actor = actor->get_active_relay(evil_url);
    ASSERT_NE(evil_actor, nullptr);
    ASSERT_TRUE(evil_actor->is_connected());

    // `evil_url` spoofs both an empty and a non-empty datagram claiming to come from `bob_echo.id`!
    const EndpointId my_id = make_key(50).public_key();
    ASSERT_TRUE(ws.send_server_frame(
        evil_url, my_id,
        relay::RelayToClientFrame::make_datagrams(bob_echo.id, relay::Datagrams::from_string(""))));
    loop.drain_ready();
    // Empty datagram must NOT even record a route on evil_actor.
    EXPECT_FALSE(evil_actor->has_endpoint_route(bob_echo.id));

    ASSERT_TRUE(ws.send_server_frame(
        evil_url, my_id,
        relay::RelayToClientFrame::make_datagrams(bob_echo.id,
                                                  relay::Datagrams::from_string("spoof"))));
    loop.drain_ready();
    rx_queue.clear();

    // Outbound send to `(bob_url, bob_echo.id)` MUST dial `bob_url` and reach Bob,
    // NOT be hijacked to untrusted `evil_url`!
    ASSERT_TRUE(actor->send(bob_url, bob_echo.id, relay::Datagrams::from_string("for-bob")));
    loop.drain_ready();

    EXPECT_TRUE(actor->has_active_relay(bob_url));
    ASSERT_FALSE(rx_queue.empty());
    EXPECT_EQ(rx_queue.front().url, bob_url);
    EXPECT_EQ(rx_queue.front().src, bob_echo.id);
    EXPECT_EQ(rx_queue.front().datagrams, relay::Datagrams::from_string("for-bob"));

    actor->close_all_active_relays();
    bob_echo.actor->stop();
    loop.drain_ready();
}

TEST(RelayActorTest, BoundedTrackedEndpointsAndActiveRelaysLru) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl home_url = RelayUrl::parse("https://home-lru.example.com/").value();
    ws.add_server(MockRelayEndpointConfig{.relay_url = home_url});

    // 1. ActiveRelayActor::endpoints_present_ is strictly bounded to kMaxTrackedEndpointsPerRelay.
    ActiveRelayActorOptions opts{};
    opts.url = home_url;
    opts.secret_key = make_key(60);
    opts.is_home_relay = true;
    auto active = ActiveRelayActor::create(loop, ws, std::move(opts));
    active->start();
    loop.drain_ready();
    ASSERT_TRUE(active->is_connected());

    const EndpointId my_id = make_key(60).public_key();
    std::vector<EndpointId> peers;
    constexpr size_t kTotalPeers = kMaxTrackedEndpointsPerRelay + 32;
    peers.reserve(kTotalPeers);
    for (size_t i = 0; i < kTotalPeers; ++i) {
        std::array<uint8_t, 32> seed{};
        seed[0] = static_cast<uint8_t>(i & 0xFFU);
        seed[1] = static_cast<uint8_t>((i >> 8) & 0xFFU);
        seed[2] = 0x99U;
        peers.push_back(SecretKey::from_bytes(seed).public_key());
        ASSERT_TRUE(ws.send_server_frame(
            home_url, my_id,
            relay::RelayToClientFrame::make_datagrams(peers.back(),
                                                      relay::Datagrams::from_string("x"))));
    }
    loop.drain_ready();
    EXPECT_EQ(active->tracked_endpoint_count(), kMaxTrackedEndpointsPerRelay);
    EXPECT_FALSE(active->has_endpoint_route(peers[0]));
    EXPECT_TRUE(active->has_endpoint_route(peers.back()));
    active->stop();
    loop.drain_ready();

    // 2. RelayActor::active_relays_ enforces max_active_relays without evicting home relay.
    RelayActorConfig cfg{};
    cfg.secret_key = make_key(61);
    cfg.relay_map = relay::RelayMap::from_url(home_url);
    cfg.max_active_relays = 3;
    auto relay_actor = RelayActor::create(loop, ws, std::move(cfg), nullptr);
    relay_actor->set_home_relay(home_url);
    loop.drain_ready();

    const EndpointId dst = make_key(62).public_key();
    for (int i = 0; i < 6; ++i) {
        const RelayUrl peer_url =
            RelayUrl::parse("https://peer-" + std::to_string(i) + ".example.com/").value();
        ws.add_server(MockRelayEndpointConfig{.relay_url = peer_url});
        EXPECT_TRUE(relay_actor->send(peer_url, dst, relay::Datagrams::from_string("p")));
        loop.drain_ready();
        EXPECT_LE(relay_actor->active_relay_count(), 3U);
        EXPECT_TRUE(relay_actor->has_active_relay(home_url));
    }

    relay_actor->close_all_active_relays();
    loop.drain_ready();

    // 3. Regression: setting home relay when active_relays_ is full of Dialing/Backoff
    //    non-home relays (synchronous victim->stop() -> on_child_exit) must spawn home_url
    //    cleanly once without returning nullptr or double-spawning.
    {
        RelayActorConfig full_cfg{};
        full_cfg.secret_key = make_key(63);
        full_cfg.relay_map = relay::RelayMap::from_url(home_url);
        full_cfg.max_active_relays = 2;
        auto full_actor = RelayActor::create(loop, ws, std::move(full_cfg), nullptr);

        // Fill cap with 2 undialable (Backoff) peer relays so victim->stop() exits synchronously!
        const RelayUrl u1 = RelayUrl::parse("https://backoff-1.example.invalid/").value();
        const RelayUrl u2 = RelayUrl::parse("https://backoff-2.example.invalid/").value();
        EXPECT_TRUE(full_actor->send(u1, dst, relay::Datagrams::from_string("1")));
        EXPECT_TRUE(full_actor->send(u2, dst, relay::Datagrams::from_string("2")));
        loop.drain_ready();
        ASSERT_EQ(full_actor->active_relay_count(), 2U);

        const size_t connects_before = ws.connect_attempts();
        full_actor->set_home_relay(home_url);
        loop.drain_ready();
        EXPECT_TRUE(full_actor->has_active_relay(home_url));
        EXPECT_TRUE(full_actor->home_relay_watch().is_online());
        EXPECT_LE(full_actor->active_relay_count(), 2U);
        // Home relay was dialed exactly once (not double-spawned).
        EXPECT_EQ(ws.connect_attempts(), connects_before + 1U);

        // Outbound send to home_url also succeeds (does not get nullptr).
        EXPECT_TRUE(full_actor->send(home_url, dst, relay::Datagrams::from_string("ok")));

        full_actor->close_all_active_relays();
        loop.drain_ready();
    }
}

TEST(RelayActorTest, RejectsInsecureAndSsrfPeerRelayUrlsOutsideRelayMap) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl trusted_local = RelayUrl::parse("http://127.0.0.1:3340/").value();
    ws.add_server(MockRelayEndpointConfig{.relay_url = trusted_local});

    RelayActorConfig cfg{};
    cfg.secret_key = make_key(70);
    // Explicitly trust only `trusted_local` in operator-configured relay_map.
    cfg.relay_map = relay::RelayMap::from_url(trusted_local);
    auto actor = RelayActor::create(loop, ws, std::move(cfg), nullptr);

    const EndpointId peer = make_key(71).public_key();

    // All untrusted peer URLs (plaintext or loopback/private/link-local/IMDS/localhost) blocked!
    for (std::string_view bad : {
             "http://peer.example.com/",
             "ws://peer.example.com/",
             "foo://peer.example.com/",
             "https://127.0.0.1/",
             "https://10.0.0.1/",
             "https://172.16.0.1/",
             "https://192.168.1.1/",
             "https://169.254.169.254/",
             "https://100.64.0.1/",
             "https://[::1]/",
             "https://[::ffff:127.0.0.1]/",
             "https://[::ffff:169.254.169.254]/",
             "https://[fc00::1]/",
             "https://[fe80::1]/",
             "https://localhost/",
             "https://sub.localhost/",
         }) {
        auto parsed = RelayUrl::parse(bad);
        ASSERT_TRUE(parsed.is_ok()) << bad;
        EXPECT_FALSE(actor->send(parsed.value(), peer, relay::Datagrams::from_string("x"))) << bad;
    }
    loop.drain_ready();
    EXPECT_EQ(ws.connect_attempts(), 0U);
    EXPECT_EQ(actor->active_relay_count(), 0U);

    // Operator-configured local http://127.0.0.1:3340/ in relay_map IS allowed.
    EXPECT_TRUE(actor->send(trusted_local, peer, relay::Datagrams::from_string("ok")));
    loop.drain_ready();
    EXPECT_EQ(ws.connect_attempts(), 1U);
    EXPECT_TRUE(actor->has_active_relay(trusted_local));

    actor->close_all_active_relays();
    loop.drain_ready();
}

TEST(RelayActorTest, HomeRelayWatchUnsubscribeSuppressesSubsequentWatcher) {
    HomeRelayWatch watch;
    const RelayUrl url = RelayUrl::parse("https://watch-test.example.com/").value();

    uint64_t id2 = 0;
    int calls1 = 0;
    int calls2 = 0;
    (void)watch.subscribe([&](const std::optional<RelayStatus>&) {
        ++calls1;
        watch.unsubscribe(id2);
    });
    id2 = watch.subscribe([&](const std::optional<RelayStatus>&) { ++calls2; });

    watch.set(url, RelayConnectionState::connecting());
    EXPECT_EQ(calls1, 1);
    EXPECT_EQ(calls2, 0);
}

TEST(RelayActorTest, UnsolicitedPongDoesNotResetBackoffAndFlappingBacksOff) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl url = RelayUrl::parse("https://pong-guard.example.com/").value();
    ws.add_server(MockRelayEndpointConfig{
        .relay_url = url,
        .drop_pings = true,  // Server never replies to real client Pings.
    });

    auto metrics = std::make_shared<RelayTransportMetrics>();
    ActiveRelayActorOptions opts{};
    opts.url = url;
    opts.secret_key = make_key(80);
    opts.is_home_relay = true;
    opts.metrics = metrics;
    opts.backoff_seed = 42;
    auto actor = ActiveRelayActor::create(loop, ws, std::move(opts));
    actor->start();
    loop.drain_ready();
    ASSERT_TRUE(actor->is_connected());
    EXPECT_FALSE(actor->is_established());

    // Server sends an unsolicited Pong with bogus payload -> MUST NOT mark established!
    const EndpointId my_id = make_key(80).public_key();
    const std::array<uint8_t, 8> bogus = {0xDE, 0xAD, 0xBE, 0xEF, 1, 2, 3, 4};
    ASSERT_TRUE(ws.send_server_frame(url, my_id, relay::RelayToClientFrame::make_pong(bogus)));
    loop.drain_ready();
    EXPECT_FALSE(actor->is_established());

    // Server closes connection -> must enter timed Backoff (NOT immediate 0ms reconnect!).
    ASSERT_TRUE(ws.force_server_close(url, my_id));
    loop.drain_ready();
    EXPECT_EQ(actor->state(), ActiveRelayActor::State::Backoff);
    EXPECT_EQ(ws.connect_attempts(), 1U);

    // Enable real Pong replies and advance past backoff -> connects & establishes.
    ws.set_drop_pings(url, false);
    loop.advance_ms(50);
    ASSERT_TRUE(actor->is_connected());
    ASSERT_TRUE(actor->is_established());
    const size_t attempts_after_second = ws.connect_attempts();

    // First rapid disconnect after valid Pong uses fast reconnect; second immediate disconnect
    // within kMinEstablishedDurationMs must enter timed Backoff (no infinite spin loop).
    ASSERT_TRUE(ws.force_server_close(url, my_id));
    loop.drain_ready();
    ASSERT_TRUE(actor->is_connected());
    EXPECT_EQ(ws.connect_attempts(), attempts_after_second + 1);

    ASSERT_TRUE(ws.force_server_close(url, my_id));
    loop.drain_ready();
    EXPECT_EQ(actor->state(), ActiveRelayActor::State::Backoff);
    EXPECT_EQ(ws.connect_attempts(), attempts_after_second + 1);

    actor->stop();
    loop.drain_ready();
}

TEST(RelayActorTest, ReentrantStopAndCheckConnectionInWatchersAreSafe) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl url = RelayUrl::parse("https://reentrant-state.example.com/").value();
    ws.add_server(MockRelayEndpointConfig{.relay_url = url});

    // 1. Stopping inside connecting() notification aborts start_dial() before ws.connect().
    {
        HomeRelayWatch watch;
        watch.set(url, RelayConnectionState::disconnected());
        ActiveRelayActorOptions opts{};
        opts.url = url;
        opts.secret_key = make_key(85);
        opts.is_home_relay = true;
        opts.my_relay = watch;
        auto actor = ActiveRelayActor::create(loop, ws, std::move(opts));

        watch.subscribe([&](const std::optional<RelayStatus>& st) {
            if (st.has_value() && st->state.is_connecting()) {
                actor->stop();
            }
        });
        actor->start();
        loop.drain_ready();
        EXPECT_TRUE(actor->is_stopped());
        EXPECT_EQ(ws.connect_attempts(), 0U);
    }

    // 2. Calling check_connection(true) inside disconnected() watcher does not re-enter or
    //    double-count relay_conns_closed.
    {
        HomeRelayWatch watch;
        watch.set(url, RelayConnectionState::disconnected());
        auto metrics = std::make_shared<RelayTransportMetrics>();
        ActiveRelayActorOptions opts{};
        opts.url = url;
        opts.secret_key = make_key(86);
        opts.is_home_relay = true;
        opts.my_relay = watch;
        opts.metrics = metrics;
        auto actor = ActiveRelayActor::create(loop, ws, std::move(opts));

        bool saw_disconnected = false;
        bool was_connected_in_cb = true;
        watch.subscribe([&](const std::optional<RelayStatus>& st) {
            if (st.has_value() && st->state.is_disconnected() && !saw_disconnected) {
                saw_disconnected = true;
                was_connected_in_cb = actor->is_connected();
                actor->check_connection(/*force_reconnect=*/true);
            }
        });

        actor->start();
        loop.drain_ready();
        ASSERT_TRUE(actor->is_connected());

        ASSERT_TRUE(ws.force_server_close(url, make_key(86).public_key()));
        loop.drain_ready();
        EXPECT_TRUE(saw_disconnected);
        EXPECT_FALSE(was_connected_in_cb);
        EXPECT_EQ(metrics->relay_conns_closed, 1U);

        actor->stop();
        loop.drain_ready();
    }
}

TEST(RelayActorTest, HomeWatchRevisionAbortAndCloseClearsHomeWatch) {
    // 1. HomeRelayWatch aborts outer delivery loop when a watcher changes the revision.
    HomeRelayWatch watch;
    const RelayUrl u1 = RelayUrl::parse("https://rev1.relay.example.com/").value();
    const RelayUrl u2 = RelayUrl::parse("https://rev2.relay.example.com/").value();
    std::vector<RelayUrl> seen_by_second;
    watch.subscribe([&](const std::optional<RelayStatus>& st) {
        if (st.has_value() && st->url == u1) {
            watch.set(u2, RelayConnectionState::connecting());
        }
    });
    watch.subscribe([&](const std::optional<RelayStatus>& st) {
        if (st.has_value()) {
            seen_by_second.push_back(st->url);
        }
    });
    watch.set(u1, RelayConnectionState::connecting());
    ASSERT_EQ(seen_by_second.size(), 1U);
    EXPECT_EQ(seen_by_second[0], u2);

    // 2. RelayActor::close_all_active_relays() clears my_relay before invoking on_done.
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    ws.add_server(MockRelayEndpointConfig{.relay_url = u1});
    RelayActorConfig cfg{};
    cfg.secret_key = make_key(90);
    cfg.relay_map = relay::RelayMap::from_url(u1);
    auto actor = RelayActor::create(loop, ws, std::move(cfg), nullptr);
    actor->set_home_relay(u1);
    loop.drain_ready();
    ASSERT_TRUE(actor->home_relay_watch().is_online());
    bool cleared_before_done = false;
    actor->close_all_active_relays([&]() {
        cleared_before_done = !actor->home_relay_watch().get().has_value();
    });
    loop.drain_ready();
    EXPECT_TRUE(cleared_before_done);

    // 3. ActiveRelayActor::finish_stop() marks home relay disconnected.
    HomeRelayWatch standalone_watch;
    standalone_watch.set(u2, RelayConnectionState::disconnected());
    ws.add_server(MockRelayEndpointConfig{.relay_url = u2});
    ActiveRelayActorOptions opts{};
    opts.url = u2;
    opts.secret_key = make_key(91);
    opts.is_home_relay = true;
    opts.my_relay = standalone_watch;
    auto standalone = ActiveRelayActor::create(loop, ws, std::move(opts));
    standalone->start();
    loop.drain_ready();
    ASSERT_TRUE(standalone_watch.is_online());
    standalone->stop();
    loop.drain_ready();
    ASSERT_TRUE(standalone_watch.get().has_value());
    EXPECT_TRUE(standalone_watch.get()->state.is_disconnected());
}

TEST(RelayActorTest, DrainingCapAndTestPingCapTimeoutAndBackoffSaturation) {
    // 1. Draining actors count against max_active_relays (oldest draining aborted).
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl u1 = RelayUrl::parse("https://drain1.relay.example.com/").value();
    const RelayUrl u2 = RelayUrl::parse("https://drain2.relay.example.com/").value();
    ws.add_server(MockRelayEndpointConfig{.relay_url = u1, .ignore_client_close = true});
    ws.add_server(MockRelayEndpointConfig{.relay_url = u2});

    RelayActorConfig cfg{};
    cfg.secret_key = make_key(92);
    cfg.max_active_relays = 1;
    cfg.relay_map = relay::RelayMap::from_urls({u1, u2});
    auto actor = RelayActor::create(loop, ws, std::move(cfg), nullptr);
    const EndpointId dst = make_key(93).public_key();
    ASSERT_TRUE(actor->send(u1, dst, relay::Datagrams::from_string("1")));
    loop.drain_ready();
    auto a1 = actor->get_active_relay(u1);
    ASSERT_NE(a1, nullptr);
    ASSERT_TRUE(a1->is_connected());

    // Starting u2 evicts u1 into Closing, then aborts u1 because ignore_client_close holds it.
    ASSERT_TRUE(actor->send(u2, dst, relay::Datagrams::from_string("2")));
    loop.drain_ready();
    EXPECT_TRUE(a1->is_stopped());
    EXPECT_TRUE(actor->has_active_relay(u2));
    actor->close_all_active_relays();
    loop.drain_ready();

    // 2. ActiveRelayActor::ping_server caps pending_test_pings_ and times out unanswered pings.
    io::MockEventLoop loop2;
    MockWsRelayClient ws2(loop2);
    const RelayUrl up = RelayUrl::parse("https://pingcap.relay.example.com/").value();
    ws2.add_server(MockRelayEndpointConfig{.relay_url = up, .drop_pings = true});
    ActiveRelayActorOptions popts{};
    popts.url = up;
    popts.secret_key = make_key(94);
    popts.ping_timeout = std::chrono::milliseconds{50};
    auto pactor = ActiveRelayActor::create(loop2, ws2, std::move(popts));
    pactor->start();
    loop2.drain_ready();
    ASSERT_TRUE(pactor->is_connected());

    size_t failed = 0;
    for (size_t i = 0; i < kMaxPendingTestPings + 5; ++i) {
        pactor->ping_server([&](bool ok) {
            if (!ok) ++failed;
        });
    }
    loop2.drain_ready();
    EXPECT_EQ(failed, 5U);
    loop2.advance_ms(60);
    EXPECT_EQ(failed, kMaxPendingTestPings + 5);
    pactor->stop();
    loop2.drain_ready();

    // 3. ExponentialBackoff saturates near INT64_MAX instead of overflowing.
    ExponentialBackoff bo(std::numeric_limits<int64_t>::max() / 2,
                          std::numeric_limits<int64_t>::max(), /*deterministic_seed=*/42);
    const int64_t d1 = bo.next_delay_ms();
    const int64_t d2 = bo.next_delay_ms();
    EXPECT_GE(d1, std::numeric_limits<int64_t>::max() / 2);
    EXPECT_GE(d2, std::numeric_limits<int64_t>::max() / 2);
}

TEST(RelayActorTest, RejectsNumericSuffixHostAndSetHomeRelayAbortsStaleOuter) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl u1 = RelayUrl::parse("https://home1.relay.example.com/").value();
    const RelayUrl u2 = RelayUrl::parse("https://home2.relay.example.com/").value();
    ws.add_server(MockRelayEndpointConfig{.relay_url = u1});
    ws.add_server(MockRelayEndpointConfig{.relay_url = u2});

    RelayActorConfig cfg{};
    cfg.secret_key = make_key(95);
    cfg.relay_map = relay::RelayMap::from_urls({u1, u2});
    auto actor = RelayActor::create(loop, ws, std::move(cfg), nullptr);
    const EndpointId dst = make_key(96).public_key();

    // Numeric-suffix host rejected for peer relay outside relay_map.
    if (auto bad = RelayUrl::parse("https://127.0.0.1./"); bad.is_ok()) {
        EXPECT_FALSE(actor->send(bad.value(), dst, relay::Datagrams::from_string("x")));
    }
    if (auto bad2 = RelayUrl::parse("https://evil.0x7f000001/"); bad2.is_ok()) {
        EXPECT_FALSE(actor->send(bad2.value(), dst, relay::Datagrams::from_string("x")));
    }

    // Reentrant set_home_relay(u2) inside watcher cancels outer set_home_relay(u1).
    bool switched = false;
    actor->home_relay_watch().subscribe([&](const std::optional<RelayStatus>& st) {
        if (!switched && st.has_value() && st->url == u1) {
            switched = true;
            actor->set_home_relay(u2);
        }
    });
    actor->set_home_relay(u1);
    loop.drain_ready();
    ASSERT_TRUE(actor->home_relay_watch().get().has_value());
    EXPECT_EQ(actor->home_relay_watch().get()->url, u2);
    EXPECT_FALSE(actor->has_active_relay(u1));
    EXPECT_TRUE(actor->has_active_relay(u2));

    actor->close_all_active_relays();
    loop.drain_ready();
}

}  // namespace
}  // namespace iroh::net::relay_transport
