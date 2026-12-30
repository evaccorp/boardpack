#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/net/relay_transport/relay_transport.hpp"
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

RelayUrl staging_na_east_url() {
    return RelayUrl::parse("https://use1-1.staging-relay.n0.iroh.link.").value();
}

// -----------------------------------------------------------------------------
// All 5 unit tests from iroh/src/socket/transports/relay.rs
// -----------------------------------------------------------------------------

TEST(RelayTransportTest, TestRelayDatagramQueue) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    constexpr size_t kCapacity = 16;

    RelayActorConfig cfg{};
    cfg.secret_key = make_key(7);
    cfg.recv_queue_capacity = kCapacity;
    RelayTransport transport(loop, ws, std::move(cfg));

    const RelayUrl url = staging_na_east_url();
    const EndpointId src = EndpointId::from_bytes(std::array<uint8_t, 32>{}).value();

    for (size_t i = 0; i < kCapacity; ++i) {
        std::array<uint8_t, 8> le{};
        for (size_t b = 0; b < 8; ++b) {
            le[b] = static_cast<uint8_t>((i >> (b * 8)) & 0xFFU);
        }
        EXPECT_TRUE(transport.push_recv_datagram(RelayRecvDatagram{
            .url = url,
            .src = src,
            .datagrams = relay::Datagrams::from_bytes(le),
        }));
    }
    // Queue is full at capacity.
    EXPECT_FALSE(transport.push_recv_datagram(RelayRecvDatagram{
        .url = url,
        .src = src,
        .datagrams = relay::Datagrams::from_string("overflow"),
    }));

    std::set<size_t> expected;
    for (size_t i = 0; i < kCapacity; ++i) {
        expected.insert(i);
    }

    std::array<uint8_t, 64> storage{};
    std::array<std::span<uint8_t>, 1> bufs = {storage};
    std::array<RelayRecvMeta, 1> metas{};
    std::array<RelayRecvInfo, 1> infos{};

    while (!expected.empty()) {
        auto res = transport.poll_recv(bufs, metas, infos);
        ASSERT_TRUE(res.is_ready());
        ASSERT_EQ(res.count, 1U);
        ASSERT_EQ(metas[0].len, 8U);
        size_t msg_num = 0;
        for (size_t b = 0; b < 8; ++b) {
            msg_num |= (static_cast<size_t>(storage[b]) << (b * 8));
        }
        EXPECT_EQ(expected.erase(msg_num), 1U) << "duplicate or unexpected msg_num=" << msg_num;
    }
}

TEST(RelayTransportTest, RelayRecvOutputsAreContiguousAfterDrops) {
    struct DropCase {
        std::optional<uint16_t> segment_size;
        std::vector<uint8_t> contents;
    };
    const std::vector<DropCase> cases = {
        {uint16_t{2000}, std::vector<uint8_t>(4000, 0)},
        {std::nullopt, std::vector<uint8_t>(4000, 0)},
        {std::nullopt, {}},
    };

    const RelayUrl url = staging_na_east_url();
    const std::array<EndpointId, 2> sources = {
        make_key(8).public_key(),
        make_key(9).public_key(),
    };
    const std::array<relay::Datagrams, 2> messages = {
        relay::Datagrams::from_string("first"),
        relay::Datagrams(relay::EcnCodepoint::None, uint16_t{3},
                         {'s', 'e', 'c', 'o', 'n', 'd'}),
    };

    for (const auto& dc : cases) {
        io::MockEventLoop loop;
        MockWsRelayClient ws(loop);
        RelayActorConfig cfg{};
        cfg.secret_key = make_key(7);
        cfg.recv_queue_capacity = 16;
        RelayTransport transport(loop, ws, std::move(cfg));

        for (size_t i = 0; i < 2; ++i) {
            ASSERT_TRUE(transport.push_recv_datagram(RelayRecvDatagram{
                .url = url,
                .src = sources[i],
                .datagrams = relay::Datagrams(relay::EcnCodepoint::None, dc.segment_size, dc.contents),
            }));
            ASSERT_TRUE(transport.push_recv_datagram(RelayRecvDatagram{
                .url = url,
                .src = sources[i],
                .datagrams = messages[i],
            }));
        }

        std::array<std::array<uint8_t, 1472>, 4> storage{};
        std::array<std::span<uint8_t>, 4> bufs = {storage[0], storage[1], storage[2], storage[3]};
        std::array<RelayRecvMeta, 4> metas{};
        std::array<RelayRecvInfo, 4> infos{};

        auto res = transport.poll_recv(bufs, metas, infos);
        ASSERT_TRUE(res.is_ready());
        ASSERT_EQ(res.count, 2U);

        for (size_t i = 0; i < 2; ++i) {
            ASSERT_EQ(metas[i].len, messages[i].contents.size());
            EXPECT_EQ(std::vector<uint8_t>(storage[i].begin(), storage[i].begin() + metas[i].len),
                      messages[i].contents);
            EXPECT_EQ(metas[i].stride, i == 0 ? 5U : 3U);
            EXPECT_EQ(infos[i], (RelayRecvInfo{url, sources[i]}));
        }
    }
}

TEST(RelayTransportTest, RelayRecvWakesAfterExhaustingDropBudget) {
    struct DropCase {
        std::optional<uint16_t> segment_size;
        std::vector<uint8_t> contents;
    };
    const std::vector<DropCase> cases = {
        {uint16_t{2000}, std::vector<uint8_t>(4000, 0)},
        {std::nullopt, std::vector<uint8_t>(4000, 0)},
        {std::nullopt, {}},
    };

    const RelayUrl url = staging_na_east_url();
    const EndpointId src = make_key(8).public_key();

    for (const auto& dc : cases) {
        io::MockEventLoop loop;
        MockWsRelayClient ws(loop);
        RelayActorConfig cfg{};
        cfg.secret_key = make_key(7);
        cfg.recv_queue_capacity = 16;
        RelayTransport transport(loop, ws, std::move(cfg));

        for (int i = 0; i < 2; ++i) {
            ASSERT_TRUE(transport.push_recv_datagram(RelayRecvDatagram{
                .url = url,
                .src = src,
                .datagrams = relay::Datagrams(relay::EcnCodepoint::None, dc.segment_size, dc.contents),
            }));
        }
        ASSERT_TRUE(transport.push_recv_datagram(RelayRecvDatagram{
            .url = url,
            .src = src,
            .datagrams = relay::Datagrams::from_string("usable"),
        }));

        size_t wakes = 0;
        transport.set_recv_waker([&wakes]() { ++wakes; });

        std::array<std::array<uint8_t, 1472>, 2> storage{};
        std::array<std::span<uint8_t>, 2> bufs = {storage[0], storage[1]};
        std::array<RelayRecvMeta, 2> metas{};
        std::array<RelayRecvInfo, 2> infos{};

        // First poll drops 2 items (budget exhausted), returns Pending, wakes once, leaves 1 item.
        auto r1 = transport.poll_recv(bufs, metas, infos);
        EXPECT_TRUE(r1.is_pending());
        EXPECT_EQ(wakes, 1U);
        EXPECT_EQ(transport.recv_queue_len(), 1U);

        // Second poll retrieves the usable datagram.
        auto r2 = transport.poll_recv(bufs, metas, infos);
        ASSERT_TRUE(r2.is_ready());
        ASSERT_EQ(r2.count, 1U);
        EXPECT_EQ(std::string(storage[0].begin(), storage[0].begin() + metas[0].len), "usable");
        EXPECT_EQ(metas[0].stride, 6U);
        EXPECT_EQ(infos[0], (RelayRecvInfo{url, src}));

        // Third poll on empty queue returns Pending and must NOT self-wake.
        auto r3 = transport.poll_recv(bufs, metas, infos);
        EXPECT_TRUE(r3.is_pending());
        EXPECT_EQ(wakes, 1U);
    }
}

TEST(RelayTransportTest, WokenSenderWaitsAgainWhenAnotherTakesTheSlot) {
    RelaySendChannel channel(/*capacity=*/1);
    const RelayUrl url = RelayUrl::parse("https://relay.example.invalid").value();
    const EndpointId dest = make_key(1).public_key();
    auto make_item = [&]() {
        return RelaySendItem{dest, url, relay::Datagrams::from_string("datagram")};
    };

    size_t wakes = 0;
    auto wake_fn = [&wakes]() { ++wakes; };

    EXPECT_EQ(channel.try_send(make_item(), wake_fn), ChannelSendStatus::Sent);
    EXPECT_EQ(channel.try_send(make_item(), wake_fn), ChannelSendStatus::Full);
    EXPECT_EQ(channel.try_send(make_item(), wake_fn), ChannelSendStatus::Full);

    auto received = channel.recv();
    ASSERT_TRUE(received.has_value());
    EXPECT_EQ(wakes, 2U);

    // First sender takes the freed slot; second sender must wait again.
    EXPECT_EQ(channel.try_send(make_item(), wake_fn), ChannelSendStatus::Sent);
    EXPECT_EQ(channel.try_send(make_item(), wake_fn), ChannelSendStatus::Full);
}

TEST(RelayTransportTest, WaitingSendersFailOnceReceiverDrops) {
    RelaySendChannel channel(/*capacity=*/1);
    const RelayUrl url = RelayUrl::parse("https://relay.example.invalid").value();
    const EndpointId dest = make_key(1).public_key();
    auto make_item = [&]() {
        return RelaySendItem{dest, url, relay::Datagrams::from_string("datagram")};
    };

    size_t wakes = 0;
    auto wake_fn = [&wakes]() { ++wakes; };

    EXPECT_EQ(channel.try_send(make_item(), wake_fn), ChannelSendStatus::Sent);
    EXPECT_EQ(channel.try_send(make_item(), wake_fn), ChannelSendStatus::Full);
    EXPECT_EQ(channel.try_send(make_item(), wake_fn), ChannelSendStatus::Full);

    channel.close();
    EXPECT_EQ(wakes, 2U);
    EXPECT_EQ(channel.try_send(make_item(), wake_fn), ChannelSendStatus::Closed);
    EXPECT_EQ(channel.try_send(make_item(), wake_fn), ChannelSendStatus::Closed);
}

TEST(RelayTransportTest, EndToEndSendRecvAndOnlineWatch) {
    io::MockEventLoop loop;
    MockWsRelayClient ws(loop);
    const RelayUrl url = RelayUrl::parse("https://relay.example.com/").value();
    ws.add_server(MockRelayEndpointConfig{.relay_url = url});

    RelayActorConfig cfg_a{};
    cfg_a.secret_key = make_key(1);
    cfg_a.relay_map = relay::RelayMap::from_url(url);
    RelayTransport t_a(loop, ws, std::move(cfg_a));

    RelayActorConfig cfg_b{};
    cfg_b.secret_key = make_key(2);
    cfg_b.relay_map = relay::RelayMap::from_url(url);
    RelayTransport t_b(loop, ws, std::move(cfg_b));

    bool a_online = false;
    bool b_online = false;
    t_a.home_relay_watch().wait_online([&]() { a_online = true; });
    t_b.home_relay_watch().wait_online([&]() { b_online = true; });

    t_a.set_home_relay(url);
    t_b.set_home_relay(url);
    loop.drain_ready();

    EXPECT_TRUE(a_online);
    EXPECT_TRUE(b_online);
    EXPECT_TRUE(t_a.is_online());
    EXPECT_TRUE(t_b.is_online());

    const std::string payload_str = "hello over relay transport";
    std::vector<uint8_t> payload_bytes(payload_str.begin(), payload_str.end());
    EXPECT_TRUE(t_a.send(url, t_b.local_endpoint_id(),
                         RelayTransmit{
                             .ecn = relay::EcnCodepoint::Ect0,
                             .segment_size = std::nullopt,
                             .contents = payload_bytes,
                         }));
    loop.drain_ready();

    std::array<uint8_t, 128> buf{};
    std::array<std::span<uint8_t>, 1> bufs = {buf};
    std::array<RelayRecvMeta, 1> metas{};
    std::array<RelayRecvInfo, 1> infos{};

    auto res = t_b.poll_recv(bufs, metas, infos);
    ASSERT_TRUE(res.is_ready());
    ASSERT_EQ(res.count, 1U);
    EXPECT_EQ(std::string(buf.begin(), buf.begin() + metas[0].len), payload_str);
    EXPECT_EQ(metas[0].ecn, relay::EcnCodepoint::Ect0);
    EXPECT_EQ(infos[0], (RelayRecvInfo{url, t_a.local_endpoint_id()}));

    bool closed_done = false;
    t_a.close([&]() { closed_done = true; });
    loop.drain_ready();
    EXPECT_TRUE(closed_done);
    EXPECT_TRUE(t_a.is_closed());
}

TEST(RelayTransportTest, CloseSurvivesReentrantWakerAndPollRecvHandlesShortBatchAndClosed) {
    // 1. RelaySendChannel caps waiters at kMaxChannelWaiters.
    {
        RelaySendChannel ch(/*capacity=*/1);
        const RelayUrl u = RelayUrl::parse("https://ch.relay.example.com/").value();
        const EndpointId peer = make_key(71).public_key();
        EXPECT_EQ(ch.try_send(RelaySendItem{peer, u, relay::Datagrams::from_string("fill")}),
                  ChannelSendStatus::Sent);
        size_t woken = 0;
        for (size_t i = 0; i < kMaxChannelWaiters + 100; ++i) {
            EXPECT_EQ(ch.try_send(RelaySendItem{peer, u, relay::Datagrams::from_string("w")},
                                  [&]() { ++woken; }),
                      ChannelSendStatus::Full);
        }
        ch.close();
        EXPECT_EQ(woken, kMaxChannelWaiters);
    }

    // 2. RelayTransport::poll_recv handles batched datagram with contents.size() < segment_size.
    {
        io::MockEventLoop loop;
        MockWsRelayClient ws(loop);
        const RelayUrl u = RelayUrl::parse("https://short-batch.relay.example.com/").value();
        RelayActorConfig cfg{};
        cfg.secret_key = make_key(72);
        RelayTransport transport(loop, ws, std::move(cfg));

        relay::Datagrams short_batch(relay::EcnCodepoint::None, uint16_t{1200},
                                     std::vector<uint8_t>{'a', 'b', 'c', 'd'});
        ASSERT_TRUE(transport.push_recv_datagram(
            RelayRecvDatagram{u, make_key(73).public_key(), short_batch}));

        std::array<uint8_t, 64> buf{};
        std::array<std::span<uint8_t>, 1> bufs = {buf};
        std::array<RelayRecvMeta, 1> metas{};
        std::array<RelayRecvInfo, 1> infos{};
        auto res = transport.poll_recv(bufs, metas, infos);
        ASSERT_TRUE(res.is_ready());
        ASSERT_EQ(res.count, 1U);
        EXPECT_EQ(metas[0].len, 4U);
    }

    // 3. poll_recv returns Closed without self-waking when closed & empty (even after dropping).
    {
        io::MockEventLoop loop;
        MockWsRelayClient ws(loop);
        const RelayUrl u = RelayUrl::parse("https://close-empty.relay.example.com/").value();
        RelayActorConfig cfg{};
        cfg.secret_key = make_key(74);
        RelayTransport transport(loop, ws, std::move(cfg));
        ASSERT_TRUE(transport.push_recv_datagram(
            RelayRecvDatagram{u, make_key(75).public_key(), relay::Datagrams{}}));
        transport.close();

        int wakes = 0;
        transport.set_recv_waker([&]() { ++wakes; });
        std::array<uint8_t, 16> buf{};
        std::array<std::span<uint8_t>, 1> bufs = {buf};
        std::array<RelayRecvMeta, 1> metas{};
        std::array<RelayRecvInfo, 1> infos{};
        auto res = transport.poll_recv(bufs, metas, infos);
        EXPECT_TRUE(res.is_closed());
        EXPECT_EQ(wakes, 0);
    }

    // 4. RelayTransport::close() survives waker reentrantly deleting the transport.
    {
        io::MockEventLoop loop;
        MockWsRelayClient ws(loop);
        const RelayUrl u = RelayUrl::parse("https://reent-close.relay.example.com/").value();
        RelayActorConfig cfg{};
        cfg.secret_key = make_key(76);
        auto transport = std::make_unique<RelayTransport>(loop, ws, std::move(cfg));
        bool done = false;
        transport->set_recv_waker([&]() { transport.reset(); });
        transport->close([&]() { done = true; });
        loop.drain_ready();
        EXPECT_TRUE(done);
    }
}

}  // namespace
}  // namespace iroh::net::relay_transport
