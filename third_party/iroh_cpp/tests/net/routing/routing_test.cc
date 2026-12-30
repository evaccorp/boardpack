#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "iroh/io/event_loop.hpp"
#include "iroh/net/discovery/memory_lookup.hpp"
#include "iroh/net/routing/biased_rtt_path_selector.hpp"
#include "iroh/net/routing/path_state.hpp"
#include "iroh/net/routing/remote_map.hpp"
#include "iroh/net/routing/test_transport.hpp"

namespace iroh::net {
namespace {

using base::CustomAddr;
using base::EndpointAddr;
using base::EndpointId;
using base::Ipv4Addr;
using base::Ipv6Addr;
using base::RelayUrl;
using base::SecretKey;
using base::SocketAddr;
using base::TransportAddr;
using dns::EndpointData;
using dns::EndpointInfo;

// =============================================================================
// 1. BiasedRttPathSelector Tests (5 tests from biased_rtt_path_selector.rs)
// =============================================================================

FourTuple make_v4(uint16_t port) {
    return FourTuple::from_remote(TransportAddr::ip(SocketAddr(Ipv4Addr{{127, 0, 0, 1}}, port)));
}

FourTuple make_v6(uint16_t port) {
    return FourTuple::from_remote(
        TransportAddr::ip(SocketAddr(Ipv6Addr::parse("::1").value(), port)));
}

FourTuple make_relay(uint16_t port) {
    auto url = RelayUrl::parse("https://relay" + std::to_string(port) + ".iroh.computer").value();
    return FourTuple::from_remote(TransportAddr::relay(url));
}

PathCandidate cand(const FourTuple& ft, int64_t rtt_ms) {
    return PathCandidate{ft, rtt_ms * 1000};
}

TEST(BiasedRttPathSelectorTest, Ipv6WinsOverIpv4WithinBias) {
    BiasedRttPathSelector sel;
    auto v4 = make_v4(1);
    auto v6 = make_v6(1);

    EXPECT_EQ(sel.select(std::nullopt, {cand(v4, 10), cand(v6, 10)}), v6);
    EXPECT_EQ(sel.select(std::nullopt, {cand(v4, 10), cand(v6, 12)}), v6);
    EXPECT_EQ(sel.select(std::nullopt, {cand(v4, 10), cand(v6, 20)}), v4);
}

TEST(BiasedRttPathSelectorTest, PrimaryWinsOverBackupRegardlessOfRtt) {
    BiasedRttPathSelector sel;
    auto v4 = make_v4(1);
    auto relay = make_relay(1);

    EXPECT_EQ(sel.select(std::nullopt, {cand(v4, 100), cand(relay, 10)}), v4);
    EXPECT_EQ(sel.select(std::nullopt, {cand(v4, 1000), cand(relay, 1)}), v4);
}

TEST(BiasedRttPathSelectorTest, SameTierOnlySwitchesWithSignificantRttDiff) {
    BiasedRttPathSelector sel;
    auto v4_1 = make_v4(1);
    auto v4_2 = make_v4(2);

    // 2ms diff < 5ms -> keep current (nullopt)
    EXPECT_EQ(sel.select(v4_1, {cand(v4_1, 20), cand(v4_2, 18)}), std::nullopt);
    // 4ms diff < 5ms -> keep current
    EXPECT_EQ(sel.select(v4_1, {cand(v4_1, 20), cand(v4_2, 16)}), std::nullopt);
    // 5ms diff == threshold -> switch
    EXPECT_EQ(sel.select(v4_1, {cand(v4_1, 20), cand(v4_2, 15)}), v4_2);
    // 6ms diff > threshold -> switch
    EXPECT_EQ(sel.select(v4_1, {cand(v4_1, 20), cand(v4_2, 14)}), v4_2);
}

TEST(BiasedRttPathSelectorTest, NoCurrentPathSelectsBest) {
    BiasedRttPathSelector sel;
    auto v4_1 = make_v4(1);
    auto v4_2 = make_v4(2);
    EXPECT_EQ(sel.select(std::nullopt, {cand(v4_1, 20), cand(v4_2, 10)}), v4_2);
}

TEST(BiasedRttPathSelectorTest, EmptyPathsReturnsNone) {
    BiasedRttPathSelector sel;
    EXPECT_EQ(sel.select(std::nullopt, {}), std::nullopt);
    EXPECT_EQ(sel.select(make_v4(1), {}), std::nullopt);
}

// =============================================================================
// 2. RemotePathState Tests (12 tests from path_state.rs)
// =============================================================================

TransportAddr ip_addr(uint16_t port) {
    return TransportAddr::ip(SocketAddr(Ipv4Addr{{127, 0, 0, 1}}, port));
}

PathState state_inactive(int64_t closed_us) {
    return PathState{{}, PathStatus::inactive(closed_us)};
}

PathState state_unusable() {
    return PathState{{}, PathStatus::unusable()};
}

TEST(PathStateTest, PruneUnderMaxPaths) {
    std::map<TransportAddr, PathState> paths;
    for (uint16_t i = 0; i < 20; ++i) paths[ip_addr(i)] = state_unusable();
    prune_non_relay_paths(paths);
    EXPECT_EQ(paths.size(), 20u);
}

TEST(PathStateTest, PruneAtMaxPathsNoPrunable) {
    std::map<TransportAddr, PathState> paths;
    for (uint16_t i = 0; i < 30; ++i) paths[ip_addr(i)] = PathState{{}, PathStatus::open()};
    prune_non_relay_paths(paths);
    EXPECT_EQ(paths.size(), 30u);
}

TEST(PathStateTest, PruneFailedHolepunch) {
    std::map<TransportAddr, PathState> paths;
    for (uint16_t i = 0; i < 20; ++i) paths[ip_addr(i)] = PathState{{}, PathStatus::open()};
    for (uint16_t i = 20; i < 35; ++i) paths[ip_addr(i)] = state_unusable();
    prune_non_relay_paths(paths);
    EXPECT_EQ(paths.size(), 20u);
    for (uint16_t i = 0; i < 20; ++i) EXPECT_TRUE(paths.count(ip_addr(i)) == 1u);
    for (uint16_t i = 20; i < 35; ++i) EXPECT_TRUE(paths.count(ip_addr(i)) == 0u);
}

TEST(PathStateTest, PruneKeepsMostRecentInactive) {
    std::map<TransportAddr, PathState> paths;
    const int64_t now = 100'000'000;
    for (uint16_t i = 0; i < 15; ++i) paths[ip_addr(i)] = PathState{};
    for (uint16_t i = 0; i < 20; ++i) {
        paths[ip_addr(15 + i)] = state_inactive(now - static_cast<int64_t>(20 - i) * 1'000'000);
    }
    ASSERT_EQ(paths.size(), 35u);
    prune_non_relay_paths(paths);
    EXPECT_EQ(paths.size(), 25u);
    for (uint16_t i = 0; i < 15; ++i) EXPECT_TRUE(paths.count(ip_addr(i)) == 1u);
    for (uint16_t i = 25; i < 35; ++i) EXPECT_TRUE(paths.count(ip_addr(i)) == 1u);
    for (uint16_t i = 15; i < 25; ++i) EXPECT_TRUE(paths.count(ip_addr(i)) == 0u);
}

TEST(PathStateTest, PruneMixedMustAndCanPrune) {
    std::map<TransportAddr, PathState> paths;
    const int64_t now = 100'000'000;
    for (uint16_t i = 0; i < 15; ++i) paths[ip_addr(i)] = PathState{};
    for (uint16_t i = 15; i < 20; ++i) paths[ip_addr(i)] = state_unusable();
    for (uint16_t i = 0; i < 15; ++i) {
        paths[ip_addr(20 + i)] = state_inactive(now - static_cast<int64_t>(15 - i) * 1'000'000);
    }
    ASSERT_EQ(paths.size(), 35u);
    prune_non_relay_paths(paths);
    // Keeps 15 unknown + kMaxInactiveNonRelayPaths (10) newest inactive (25..34);
    // prunes 5 unusable (15..19) + 5 oldest inactive (20..24).
    EXPECT_EQ(paths.size(), 25u);
    for (uint16_t i = 0; i < 15; ++i) EXPECT_TRUE(paths.count(ip_addr(i)) == 1u);
    for (uint16_t i = 15; i < 25; ++i) EXPECT_TRUE(paths.count(ip_addr(i)) == 0u);
    for (uint16_t i = 25; i < 35; ++i) EXPECT_TRUE(paths.count(ip_addr(i)) == 1u);
}

TEST(PathStateTest, PruneSmallInactiveSetNotWipedAndHardCapsBoundGrowth) {
    // Regression for inverted split_idx: <= kMaxInactiveNonRelayPaths inactive entries must
    // NOT be wiped when pruning triggers.
    std::map<TransportAddr, PathState> paths;
    const int64_t now = 100'000'000;
    for (uint16_t i = 0; i < 20; ++i) paths[ip_addr(i)] = PathState{};
    for (uint16_t i = 20; i < 28; ++i) paths[ip_addr(i)] = state_unusable();
    for (uint16_t i = 0; i < 5; ++i) {
        paths[ip_addr(28 + i)] = state_inactive(now - static_cast<int64_t>(5 - i) * 1'000'000);
    }
    prune_non_relay_paths(paths);
    EXPECT_EQ(paths.size(), 25u);
    for (uint16_t i = 28; i < 33; ++i) EXPECT_TRUE(paths.count(ip_addr(i)) == 1u);

    // Hard caps bound Unknown, Open, Relay paths and PathState::sources per peer.
    RemotePathState ps;
    std::vector<TransportAddr> flood_ips;
    for (uint16_t i = 0; i < 200; ++i) {
        flood_ips.push_back(ip_addr(i));
    }
    ps.insert_multiple(flood_ips, PathSource::address_lookup("flood"), 1000);
    EXPECT_LE(ps.size(), kMaxTotalPathsPerPeer);

    std::vector<TransportAddr> flood_relays;
    for (uint16_t i = 0; i < 40; ++i) {
        auto url = RelayUrl::parse("https://r" + std::to_string(i) + ".example/").value();
        flood_relays.push_back(TransportAddr::relay(url));
    }
    ps.insert_multiple(flood_relays, PathSource::address_lookup("relays"), 2000);
    EXPECT_LE(ps.size(), kMaxTotalPathsPerPeer);
    size_t relay_cnt = 0;
    for (const auto& a : ps.addrs()) {
        if (a.is_relay()) ++relay_cnt;
    }
    EXPECT_LE(relay_cnt, kMaxRelayPathsPerPeer);

    const TransportAddr target = ip_addr(9999);
    for (int i = 0; i < 40; ++i) {
        ps.insert_open_path(target, PathSource::address_lookup("src-" + std::to_string(i)),
                            3000 + i);
    }
    const PathState* st = ps.get(target);
    ASSERT_NE(st, nullptr);
    EXPECT_LE(st->sources.size(), kMaxSourcesPerPath);
}

TEST(PathStateTest, PruneRelayPathsNotCounted) {
    std::map<TransportAddr, PathState> paths;
    for (uint16_t i = 0; i < 25; ++i) paths[ip_addr(i)] = state_unusable();
    for (uint16_t i = 0; i < 10; ++i) {
        auto url = RelayUrl::parse("https://relay" + std::to_string(i) + ".example/").value();
        paths[TransportAddr::relay(url)] = PathState{};
    }
    ASSERT_EQ(paths.size(), 35u);
    prune_non_relay_paths(paths);
    EXPECT_EQ(paths.size(), 35u);
}

TEST(PathStateTest, PrunePreservesNeverDialed) {
    std::map<TransportAddr, PathState> paths;
    for (uint16_t i = 0; i < 20; ++i) paths[ip_addr(i)] = PathState{};
    for (uint16_t i = 20; i < 35; ++i) paths[ip_addr(i)] = state_unusable();
    prune_non_relay_paths(paths);
    for (uint16_t i = 0; i < 20; ++i) EXPECT_TRUE(paths.count(ip_addr(i)) == 1u);
}

TEST(PathStateTest, PruneAllPathsFailed) {
    std::map<TransportAddr, PathState> paths;
    for (uint16_t i = 0; i < 40; ++i) paths[ip_addr(i)] = state_unusable();
    prune_non_relay_paths(paths);
    EXPECT_EQ(paths.size(), kMaxNonRelayPaths);
}

TEST(PathStateTest, InsertOpenPathWakesWaiters) {
    RemotePathState ps;
    bool woke_ok = false;
    ps.resolve_remote([&](Result<void, AddressLookupFailed> r) { woke_ok = r.is_ok(); });
    EXPECT_FALSE(woke_ok);
    ps.insert_open_path(ip_addr(1), PathSource::connection(), 1000);
    EXPECT_TRUE(woke_ok);
    ASSERT_NE(ps.get(ip_addr(1)), nullptr);
    EXPECT_EQ(ps.get(ip_addr(1))->status.kind, PathStatusKind::Open);
}

TEST(PathStateTest, AbandonedPathTransitions) {
    RemotePathState ps;
    ps.insert_open_path(ip_addr(1), PathSource::connection(), 100);
    ps.abandoned_path(ip_addr(1), 200);
    EXPECT_EQ(ps.get(ip_addr(1))->status, PathStatus::inactive(200));

    ps.insert_multiple({ip_addr(2)}, PathSource::app(), 100);
    ps.abandoned_path(ip_addr(2), 200);
    EXPECT_EQ(ps.get(ip_addr(2))->status, PathStatus::unusable());
}

TEST(PathStateTest, EmptyInsertDoesNotDrainPending) {
    RemotePathState ps;
    bool called = false;
    ps.resolve_remote([&](auto) { called = true; });
    ps.insert_multiple({}, PathSource::app(), 100);
    EXPECT_FALSE(called);
    EXPECT_FALSE(ps.resolve_requests_empty());
}

TEST(PathStateTest, AddressLookupFinishedEmptyEmitsNoResults) {
    RemotePathState ps;
    std::optional<Result<void, AddressLookupFailed>> res;
    ps.resolve_remote([&](auto r) { res = std::move(r); });
    ps.address_lookup_finished(Result<void, AddressLookupFailed>::ok());
    ASSERT_TRUE(res.has_value());
    EXPECT_TRUE(res->is_err());
    EXPECT_TRUE(res->error().errors.empty());
}

// =============================================================================
// 3. RemoteMap Tests (6 tests from remote_map.rs + 3 concurrency/idle regressions)
// =============================================================================

class BoundedMockSink final : public InitialPacketSink {
public:
    explicit BoundedMockSink(size_t capacity) : capacity_(capacity) {}

    bool try_send(const TransportAddr&, std::span<const uint8_t> payload) override {
        if (queue_.size() >= capacity_) return false;
        queue_.emplace_back(payload.begin(), payload.end());
        return true;
    }

    bool notify_on_writable(std::function<void()> cb) override {
        if (closed_) return false;
        waiters_.push_back(std::move(cb));
        return true;
    }

    size_t drain_all() {
        size_t total = 0;
        while (!queue_.empty() || !waiters_.empty()) {
            while (!queue_.empty()) {
                queue_.pop_front();
                total++;
            }
            if (!waiters_.empty()) {
                auto w = std::move(waiters_);
                waiters_.clear();
                for (auto& fn : w) fn();
            }
        }
        return total;
    }

    void fill(size_t n) {
        for (size_t i = 0; i < n && queue_.size() < capacity_; ++i) {
            queue_.push_back({'q'});
        }
    }

    size_t queued() const { return queue_.size(); }

private:
    size_t capacity_;
    bool closed_ = false;
    std::deque<std::vector<uint8_t>> queue_;
    std::vector<std::function<void()>> waiters_;
};

class HangingLookup final : public AddressLookup {
public:
    std::string_view provenance() const override { return "hanging"; }
    void publish(const EndpointData&) override {}
    bool resolve(const EndpointId&, ResolveCallbacks, ResolveHandle* out_handle) override {
        auto st = std::make_shared<ResolveHandle::State>();
        if (out_handle) *out_handle = ResolveHandle(st);
        return true;
    }
};

class DelayedLookup final : public AddressLookup {
public:
    DelayedLookup(io::MockEventLoop* loop, int64_t delay_ms, std::shared_ptr<MemoryLookup> mem)
        : loop_(loop), delay_ms_(delay_ms), mem_(std::move(mem)) {}

    std::string_view provenance() const override { return "delayed"; }
    void publish(const EndpointData&) override {}
    bool resolve(const EndpointId& id, ResolveCallbacks cbs, ResolveHandle* out_handle) override {
        auto info = mem_->get_endpoint_info(id);
        if (!info.has_value()) return false;
        resolve_calls++;
        auto st = std::make_shared<ResolveHandle::State>();
        auto tid = loop_->schedule_after(
            delay_ms_, [st, info = std::move(*info), cbs = std::move(cbs)]() mutable {
                if (st->cancelled.load()) return;
                if (cbs.on_item) cbs.on_item(AddressLookupItem{std::move(info), "delayed", std::nullopt});
                if (cbs.on_complete) cbs.on_complete();
            });
        st->on_cancel = [loop = loop_, tid]() { loop->cancel_timer(tid); };
        if (out_handle) *out_handle = ResolveHandle(st);
        return true;
    }

    int resolve_calls = 0;

private:
    io::MockEventLoop* loop_;
    int64_t delay_ms_;
    std::shared_ptr<MemoryLookup> mem_;
};

TEST(RemoteMapTest, PendingInitialSendDoesNotBlockRemoteActorInbox) {
    io::MockEventLoop loop;
    AddressLookupServices lookup;
    RemoteMap rm(&loop, &lookup);

    auto peer = SecretKey::generate().public_key();
    EndpointAddr addr(peer);
    addr.with_relay_url(RelayUrl::parse("https://relay.example.invalid").value());
    rm.resolve_remote(addr, [](auto) {});

    auto sink = std::make_shared<BoundedMockSink>(256);
    sink->fill(256);
    rm.send_initial(peer, {'i', 'n', 'i', 't'}, sink);

    bool got_info = false;
    rm.get_remote_info(peer, [&](std::optional<RemoteInfo> info) { got_info = info.has_value(); });
    loop.drain_ready();
    EXPECT_TRUE(got_info);
    EXPECT_EQ(sink->drain_all(), 257u);
}

TEST(RemoteMapTest, UncongestedInitialSendKeepsRemoteActorResponsive) {
    io::MockEventLoop loop;
    AddressLookupServices lookup;
    RemoteMap rm(&loop, &lookup);

    auto peer = SecretKey::generate().public_key();
    EndpointAddr addr(peer);
    addr.with_relay_url(RelayUrl::parse("https://relay.example.invalid").value());
    rm.resolve_remote(addr, [](auto) {});

    auto sink = std::make_shared<BoundedMockSink>(256);
    rm.send_initial(peer, {'i', 'n', 'i', 't'}, sink);
    EXPECT_EQ(sink->queued(), 1u);

    bool got_info = false;
    rm.get_remote_info(peer, [&](std::optional<RemoteInfo> info) { got_info = info.has_value(); });
    loop.drain_ready();
    EXPECT_TRUE(got_info);
}

TEST(RemoteMapTest, PendingInitialSendsAreCancelledOnShutdown) {
    io::MockEventLoop loop;
    AddressLookupServices lookup;
    RemoteMap rm(&loop, &lookup);

    auto peer = SecretKey::generate().public_key();
    EndpointAddr addr(peer);
    addr.with_relay_url(RelayUrl::parse("https://relay.example.invalid").value());
    rm.resolve_remote(addr, [](auto) {});

    auto sink = std::make_shared<BoundedMockSink>(256);
    sink->fill(256);
    rm.send_initial(peer, {'i', 'n', 'i', 't'}, sink);
    EXPECT_GT(sink.use_count(), 1);

    rm.shutdown();
    EXPECT_EQ(sink.use_count(), 1);  // Released sink ref immediately on shutdown!
    EXPECT_EQ(sink->drain_all(), 256u);
}

TEST(RemoteMapTest, PendingInitialSendsExpireWithoutSendingLatePackets) {
    io::MockEventLoop loop;
    AddressLookupServices lookup;
    RemoteMap rm(&loop, &lookup);

    auto peer = SecretKey::generate().public_key();
    EndpointAddr addr(peer);
    addr.with_relay_url(RelayUrl::parse("https://relay.example.invalid").value());
    rm.resolve_remote(addr, [](auto) {});

    auto sink = std::make_shared<BoundedMockSink>(256);
    sink->fill(256);
    rm.send_initial(peer, {'i', 'n', 'i', 't'}, sink);

    loop.advance_ms(4'000);  // > 3s expiry
    EXPECT_EQ(sink.use_count(), 1);
    EXPECT_EQ(sink->drain_all(), 256u);
}

TEST(RemoteMapTest, CongestedInitialSendsHaveBoundedPendingWork) {
    io::MockEventLoop loop;
    AddressLookupServices lookup;
    RemoteMap rm(&loop, &lookup);

    auto peer = SecretKey::generate().public_key();
    EndpointAddr addr(peer);
    addr.with_relay_url(RelayUrl::parse("https://relay.example.invalid").value());
    rm.resolve_remote(addr, [](auto) {});

    auto sink = std::make_shared<BoundedMockSink>(256);
    sink->fill(256);
    for (int i = 0; i < 32; ++i) {
        rm.send_initial(peer, {'i', 'n', 'i', 't'}, sink);
    }
    EXPECT_EQ(sink->drain_all(), 256u + kMaxPendingInitialSends);
}

TEST(RemoteMapTest, PollCleanupPreservesRestartedSender) {
    io::MockEventLoop loop;
    AddressLookupServices lookup;
    RemoteMap rm(&loop, &lookup);

    auto peer = SecretKey::generate().public_key();
    EndpointAddr a1(peer);
    a1.with_ip_addr(SocketAddr::parse("127.0.0.1:1234").value());
    bool ok1 = false;
    rm.resolve_remote(a1, [&](auto r) { ok1 = r.is_ok(); });
    ASSERT_TRUE(ok1);

    // Advance past 60s idle timeout so A1 expires, without calling cleanup() yet.
    loop.advance_ms(65'000);

    // Restart A2 with a new address before cleanup() runs.
    EndpointAddr a2(peer);
    a2.with_ip_addr(SocketAddr::parse("127.0.0.1:5678").value());
    bool ok2 = false;
    rm.resolve_remote(a2, [&](auto r) { ok2 = r.is_ok(); });
    ASSERT_TRUE(ok2);

    // Drive cleanup(): must NOT remove restarted A2!
    rm.cleanup();

    // Third resolve with empty addrs must reach A2 and succeed immediately.
    bool ok3 = false;
    rm.resolve_remote(EndpointAddr(peer), [&](auto r) { ok3 = r.is_ok(); });
    EXPECT_TRUE(ok3);
}

TEST(RemoteMapTest, ConcurrencyAndIdleRegressions) {
    io::MockEventLoop loop;
    auto backing = std::make_shared<MemoryLookup>("mem");
    auto online_peer = SecretKey::generate().public_key();
    auto offline_peer = SecretKey::generate().public_key();

    EndpointAddr online_addr(online_peer);
    online_addr.with_relay_url(RelayUrl::parse("https://use1-1.relay.n0.iroh.link.").value());
    backing->add_endpoint_info(online_addr);

    auto delayed = std::make_shared<DelayedLookup>(&loop, 200, backing);
    AddressLookupServices services;
    services.add(delayed);
    services.add(std::make_shared<HangingLookup>());

    RemoteMap rm(&loop, &services);

    // 1. Hanging lookup for offline_peer must NOT block concurrent resolve for online_peer.
    bool offline_done = false;
    rm.resolve_remote(EndpointAddr(offline_peer), [&](auto) { offline_done = true; });
    loop.advance_ms(50);

    // 2. Two concurrent resolves for online_peer must BOTH wait for the single lookup and succeed.
    bool online_ok_1 = false;
    bool online_ok_2 = false;
    rm.resolve_remote(EndpointAddr(online_peer), [&](auto r) { online_ok_1 = r.is_ok(); });
    loop.advance_ms(10);
    rm.resolve_remote(EndpointAddr(online_peer), [&](auto r) { online_ok_2 = r.is_ok(); });

    loop.advance_ms(200);
    EXPECT_TRUE(online_ok_1);
    EXPECT_TRUE(online_ok_2);
    EXPECT_EQ(delayed->resolve_calls, 1);  // Deduplicated in-flight lookup!
    EXPECT_FALSE(offline_done);

    // 3. Pending resolve for offline_peer survives >60s idle timeout.
    loop.advance_ms(65'000);
    rm.cleanup();
    EXPECT_FALSE(offline_done);
    EXPECT_TRUE(rm.remote_info_sync(offline_peer).has_value());
}

// =============================================================================
// 4. TestNetwork & TestTransport Tests (mirroring test_transport.rs)
// =============================================================================

TEST(TestTransportTest, InMemoryDeliverySegmentationAndDiscovery) {
    TestNetwork net;
    auto id1 = SecretKey::generate().public_key();
    auto id2 = SecretKey::generate().public_key();

    auto t1 = net.create_transport(id1);
    auto t2 = net.create_transport(id2);
    ASSERT_TRUE(t1.is_ok());
    ASSERT_TRUE(t2.is_ok());
    // Duplicate ID rejected.
    EXPECT_TRUE(net.create_transport(id1).is_err());

    EXPECT_EQ(t1.value()->local_addr(), to_test_custom_addr(id1));
    EXPECT_TRUE(t1.value()->is_valid_send_addr(t2.value()->local_addr()));
    EXPECT_FALSE(t1.value()->is_valid_send_addr(CustomAddr::from_parts(0x99, {})));

    // Discovery via TestNetwork::address_lookup() resolves registered peers.
    auto lookup = net.address_lookup();
    std::vector<AddressLookupItem> found;
    ASSERT_TRUE(lookup->resolve(
        id2, ResolveCallbacks{.on_item = [&](auto item) { found.push_back(std::move(item)); }}));
    ASSERT_EQ(found.size(), 1u);
    ASSERT_EQ(found[0].endpoint_info.addrs().size(), 1u);
    EXPECT_EQ(found[0].endpoint_info.addrs()[0], TransportAddr::custom(to_test_custom_addr(id2)));

    // Segmented send splits into 2 packets ("Hello " + "World!").
    std::string payload = "Hello World!";
    auto send_res = t1.value()->send(
        t2.value()->local_addr(),
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(payload.data()), payload.size()),
        uint16_t{6});
    ASSERT_TRUE(send_res.is_ok());
    ASSERT_EQ(t2.value()->queued_count(), 2u);

    auto p1 = t2.value()->try_recv();
    auto p2 = t2.value()->try_recv();
    ASSERT_TRUE(p1.has_value());
    ASSERT_TRUE(p2.has_value());
    EXPECT_EQ(p1->from, to_test_custom_addr(id1));
    EXPECT_EQ(std::string(p1->data.begin(), p1->data.end()), "Hello ");
    EXPECT_EQ(std::string(p2->data.begin(), p2->data.end()), "World!");

    // Removing peer makes future sends fail.
    net.remove_transport(id2);
    EXPECT_TRUE(t1.value()->send(to_test_custom_addr(id2), std::vector<uint8_t>{1}).is_err());
}

// =============================================================================
// 5. Security Regression Tests (NET-1, NET-3, NET-6)
// =============================================================================

TEST(RemoteMapTest, ReentrantDestroyInSyncLookupOnItemDoesNotUaf) {
    io::MockEventLoop loop;
    TestNetwork net;
    const EndpointId peer = SecretKey::generate().public_key();
    ASSERT_TRUE(net.create_transport(peer).is_ok());

    AddressLookupServices lookup;
    lookup.add(net.address_lookup());

    auto rm = std::make_unique<RemoteMap>(&loop, &lookup);
    bool callback_ran = false;
    rm->resolve_remote(EndpointAddr(peer), [&](Result<void, AddressLookupFailed> res) {
        callback_ran = true;
        EXPECT_TRUE(res.is_ok());
        // Destroy RemoteMap synchronously inside on_item before TestAddressLookup calls on_complete!
        rm.reset();
    });
    EXPECT_TRUE(callback_ran);
    EXPECT_EQ(rm, nullptr);
    loop.drain_ready();
}

TEST(RemoteMapTest, ReentrantDestroyInFlushPendingSendsAndRejectedWritableWatch) {
    class ReentrantSink final : public InitialPacketSink {
    public:
        bool accept_send = false;
        bool accept_watch = true;
        std::function<void()> on_try_send;
        std::vector<std::function<void()>> watchers;

        bool try_send(const TransportAddr&, std::span<const uint8_t>) override {
            if (on_try_send) {
                auto fn = std::move(on_try_send);
                fn();
            }
            return accept_send;
        }

        bool notify_on_writable(std::function<void()> cb) override {
            if (!accept_watch) return false;
            watchers.push_back(std::move(cb));
            return true;
        }

        void fire_writable() {
            auto w = std::move(watchers);
            watchers.clear();
            for (auto& fn : w) fn();
        }
    };

    io::MockEventLoop loop;
    AddressLookupServices lookup;
    const EndpointId peer = SecretKey::generate().public_key();

    // 1. Destroying RemoteMap inside flush_pending_sends -> try_send must not UAF or UB.
    {
        auto rm = std::make_unique<RemoteMap>(&loop, &lookup);
        EndpointAddr addr(peer);
        addr.with_relay_url(RelayUrl::parse("https://relay.example.invalid/").value());
        rm->resolve_remote(addr, [](auto) {});

        auto sink = std::make_shared<ReentrantSink>();
        sink->accept_send = false;
        rm->send_initial(peer, {'a'}, sink);
        rm->send_initial(peer, {'b'}, sink);

        sink->accept_send = true;
        sink->on_try_send = [&]() { rm.reset(); };
        sink->fire_writable();
        EXPECT_EQ(rm, nullptr);
        loop.advance_ms(5'000);
    }

    // 2. notify_on_writable() returning false must NOT permanently wedge writable_watch_registered.
    {
        RemoteMap rm(&loop, &lookup);
        EndpointAddr addr(peer);
        addr.with_relay_url(RelayUrl::parse("https://relay.example.invalid/").value());
        rm.resolve_remote(addr, [](auto) {});

        auto closed_sink = std::make_shared<ReentrantSink>();
        closed_sink->accept_send = false;
        closed_sink->accept_watch = false;
        rm.send_initial(peer, {'1'}, closed_sink);

        auto good_sink = std::make_shared<ReentrantSink>();
        good_sink->accept_send = false;
        good_sink->accept_watch = true;
        // Let closed_sink item expire, then enqueue with good_sink; watch must register cleanly.
        loop.advance_ms(4'000);
        rm.send_initial(peer, {'2'}, good_sink);
        EXPECT_EQ(good_sink->watchers.size(), 1u);
    }
}

TEST(RemoteMapTest, IdleAutoEvictionAndHardLruPeerCap) {
    io::MockEventLoop loop;
    AddressLookupServices lookup;
    RemoteMap rm(&loop, &lookup, BiasedRttPathSelector{}, /*max_peers=*/4);

    // 1. Idle peers are auto-evicted at 60s WITHOUT calling cleanup().
    const EndpointId transient = SecretKey::generate().public_key();
    rm.insert_open_path(transient, ip_addr(100), PathSource::connection());
    EXPECT_EQ(rm.stored_peer_count(), 1u);
    loop.advance_ms(kRemoteActorMaxIdleTimeoutMs + 1'000);
    EXPECT_EQ(rm.stored_peer_count(), 0u);
    EXPECT_EQ(rm.active_peer_count(), 0u);

    // 2. Inserting > max_peers enforces strict LRU bound.
    std::vector<EndpointId> peers;
    for (int i = 0; i < 12; ++i) {
        peers.push_back(SecretKey::generate().public_key());
        rm.insert_open_path(peers.back(), ip_addr(static_cast<uint16_t>(200 + i)),
                            PathSource::connection());
        EXPECT_LE(rm.stored_peer_count(), 4u);
    }
    EXPECT_EQ(rm.stored_peer_count(), 4u);
    EXPECT_FALSE(rm.remote_info_sync(peers[0]).has_value());
    EXPECT_TRUE(rm.remote_info_sync(peers.back()).has_value());

    // 3. Regression: reentrant insertion of the same peer `id` from an eviction callback
    //    inside evict_lru_if_full() must reuse the reentrantly inserted actor instead of
    //    overwriting it or duplicating `lru_order`.
    {
        AddressLookupServices hanging_svcs;
        hanging_svcs.add(std::make_shared<HangingLookup>());
        RemoteMap bounded(&loop, &hanging_svcs, BiasedRttPathSelector{}, /*max_peers=*/1);

        const EndpointId peer_a = SecretKey::generate().public_key();
        const EndpointId peer_b = SecretKey::generate().public_key();
        bool evicted_a = false;
        bounded.resolve_remote(EndpointAddr(peer_a), [&](Result<void, AddressLookupFailed> r) {
            evicted_a = r.is_err();
            // Reentrantly insert peer_b while outer insert_open_path(peer_b) is evicting peer_a!
            bounded.insert_open_path(peer_b, ip_addr(555), PathSource::connection());
        });

        bounded.insert_open_path(peer_b, ip_addr(556), PathSource::connection());
        EXPECT_TRUE(evicted_a);
        EXPECT_EQ(bounded.stored_peer_count(), 1u);
        auto info = bounded.remote_info_sync(peer_b);
        ASSERT_TRUE(info.has_value());
        EXPECT_EQ(info->addrs.size(), 2u);
    }
}

TEST(TestTransportTest, SegmentedSendSurvivesReentrantRemoveTransport) {
    TestNetwork net;
    auto id1 = SecretKey::generate().public_key();
    auto id2 = SecretKey::generate().public_key();
    auto t1 = net.create_transport(id1).value();
    auto t2 = net.create_transport(id2).value();

    int received = 0;
    t2->set_on_packet([&](TestPacket) {
        ++received;
        // Remove recipient transport on the first segment during a multi-segment send!
        net.remove_transport(id2);
    });

    const std::vector<uint8_t> data(12, 'z');
    auto res = t1->send(t2->local_addr(), data, uint16_t{4});
    EXPECT_EQ(received, 1);
    EXPECT_TRUE(res.is_err());
}

TEST(RemotePathStateTest, PrunesIncrementallyCapsWaitersAndMapsUnusable) {
    RemotePathState state;
    const auto now = int64_t{1000};

    std::vector<TransportAddr> many;
    for (uint16_t i = 0; i < 120; ++i) {
        many.push_back(ip_addr(static_cast<uint16_t>(1000 + i)));
    }
    bool waiter_saw_bounded = false;
    state.resolve_remote([&](Result<void, AddressLookupFailed> r) {
        waiter_saw_bounded = r.is_ok() && state.size() <= kMaxTotalPathsPerPeer;
    });
    state.insert_multiple(many, PathSource::app(), now);
    EXPECT_TRUE(waiter_saw_bounded);
    EXPECT_LE(state.size(), kMaxTotalPathsPerPeer);

    // Unusable maps to TransportAddrUsage::Unusable.
    RemotePathState status_state;
    const auto a_open = ip_addr(1);
    const auto a_unusable = ip_addr(2);
    const auto a_inactive = ip_addr(3);
    status_state.insert_path_for_test(a_open, PathState{{}, PathStatus::open()});
    status_state.insert_path_for_test(a_unusable, PathState{{}, PathStatus::unusable()});
    status_state.insert_path_for_test(a_inactive, PathState{{}, PathStatus::inactive(10)});
    auto infos = status_state.to_remote_addrs();
    ASSERT_EQ(infos.size(), 3u);
    for (const auto& info : infos) {
        if (info.addr == a_open) EXPECT_EQ(info.usage, TransportAddrUsage::Active);
        if (info.addr == a_unusable) EXPECT_EQ(info.usage, TransportAddrUsage::Unusable);
        if (info.addr == a_inactive) EXPECT_EQ(info.usage, TransportAddrUsage::Inactive);
    }

    // Pending resolve waiters capped at kMaxPendingResolveRequestsPerPeer.
    RemotePathState capped;
    size_t immediate_failures = 0;
    size_t queued_failures = 0;
    for (size_t i = 0; i < kMaxPendingResolveRequestsPerPeer; ++i) {
        capped.resolve_remote([&](Result<void, AddressLookupFailed> r) {
            if (r.is_err()) ++queued_failures;
        });
    }
    capped.resolve_remote([&](Result<void, AddressLookupFailed> r) {
        if (r.is_err()) ++immediate_failures;
    });
    EXPECT_EQ(immediate_failures, 1u);
    EXPECT_EQ(queued_failures, 0u);
    capped.fail_pending_resolve_requests();
    EXPECT_EQ(queued_failures, kMaxPendingResolveRequestsPerPeer);
}

TEST(RemoteMapTest, ShutdownFailsPendingResolvesAndExpiryReregistersWatch) {
    io::MockEventLoop loop;
    AddressLookupServices svcs;
    svcs.add(std::make_shared<HangingLookup>());
    RemoteMap rm(&loop, &svcs);

    const EndpointId p1 = SecretKey::generate().public_key();
    bool failed_on_shutdown = false;
    rm.resolve_remote(EndpointAddr(p1), [&](Result<void, AddressLookupFailed> r) {
        failed_on_shutdown = r.is_err();
    });
    rm.shutdown();
    EXPECT_TRUE(failed_on_shutdown);

    // Watch re-registration on front expiry + stale callback ignored.
    struct MockSink final : InitialPacketSink {
        std::function<void()> watch;
        int sends = 0;
        int watches = 0;
        bool try_send(const TransportAddr&, std::span<const uint8_t>) override {
            ++sends;
            return false;
        }
        bool notify_on_writable(std::function<void()> on_writable) override {
            ++watches;
            watch = std::move(on_writable);
            return true;
        }
    };
    io::MockEventLoop loop2;
    RemoteMap rm2(&loop2, nullptr);
    const EndpointId p2 = SecretKey::generate().public_key();
    rm2.insert_open_path(p2, ip_addr(42), PathSource::connection());
    auto s1 = std::make_shared<MockSink>();
    auto s2 = std::make_shared<MockSink>();
    rm2.send_initial(p2, {1}, s1);
    loop2.advance_ms(100);
    rm2.send_initial(p2, {2}, s2);
    EXPECT_EQ(s1->watches, 1);
    EXPECT_EQ(s2->watches, 0);

    // Expire s1 only; s2 becomes front and gets watched.
    loop2.advance_ms(kInitialSendExpiryMs - 100);
    EXPECT_EQ(s2->watches, 1);

    // Stale watch from s1 must be ignored (no try_send on s2).
    const int s2_sends_before = s2->sends;
    if (s1->watch) s1->watch();
    EXPECT_EQ(s2->sends, s2_sends_before);
}

TEST(RemoteMapTest, ReentrantSendInitialAccountsForInFlightSend) {
    struct ReentrantSink final : InitialPacketSink {
        RemoteMap* rm = nullptr;
        EndpointId peer;
        int calls = 0;
        bool try_send(const TransportAddr&, std::span<const uint8_t>) override {
            ++calls;
            if (calls == 1 && rm) {
                for (int i = 0; i < 32; ++i) {
                    rm->send_initial(peer, {static_cast<uint8_t>(i)},
                                     std::shared_ptr<InitialPacketSink>(this, [](auto*) {}));
                }
            }
            return false;
        }
        bool notify_on_writable(std::function<void()>) override { return true; }
    };
    io::MockEventLoop loop;
    RemoteMap rm(&loop, nullptr);
    const EndpointId peer = SecretKey::generate().public_key();
    rm.insert_open_path(peer, ip_addr(77), PathSource::connection());
    auto sink = std::make_shared<ReentrantSink>();
    sink->rm = &rm;
    sink->peer = peer;
    rm.send_initial(peer, {0}, sink);
    EXPECT_EQ(sink->calls, 1);
}

TEST(BiasedRttPathSelectorTest, SaturatingHelpersAndExtremeSelect) {
    constexpr auto adv = TransportBias::primary().with_rtt_advantage_us(
        std::numeric_limits<int64_t>::min());
    EXPECT_EQ(adv.rtt_bias_us, std::numeric_limits<int64_t>::max());
    constexpr auto disadv = TransportBias::primary().with_rtt_disadvantage_us(
        std::numeric_limits<int64_t>::max());
    EXPECT_EQ(disadv.rtt_bias_us, std::numeric_limits<int64_t>::max());

    BiasedRttPathSelector sel;
    const FourTuple p1 = FourTuple::from_remote(ip_addr(1));
    const FourTuple p2 = FourTuple::from_remote(ip_addr(2));
    // best == current -> std::nullopt
    EXPECT_FALSE(sel.select(p1, {{p1, 100}, {p2, 200}}).has_value());
    // Extreme signed RTTs must not overflow.
    auto picked = sel.select(
        p1, {{p1, std::numeric_limits<int64_t>::max()}, {p2, -1000}});
    ASSERT_TRUE(picked.has_value());
    EXPECT_EQ(*picked, p2);
}

}  // namespace
}  // namespace iroh::net
