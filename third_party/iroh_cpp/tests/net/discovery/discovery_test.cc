#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "iroh/dns/pkarr.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/io/http_client.hpp"
#include "iroh/net/discovery/address_lookup.hpp"
#include "iroh/net/discovery/defaults.hpp"
#include "iroh/net/discovery/memory_lookup.hpp"
#include "iroh/net/discovery/pkarr_lookup.hpp"

namespace iroh::net {
namespace {

using base::EndpointAddr;
using base::EndpointId;
using base::RelayUrl;
using base::SecretKey;
using base::SocketAddr;
using base::TransportAddr;
using dns::AddrFilter;
using dns::EndpointData;
using dns::EndpointInfo;
using dns::UserData;

// --- Test Helpers ---

class EmptyAddressLookup final : public AddressLookup {
public:
    std::string_view provenance() const override { return "empty"; }
    void publish(const EndpointData&) override {}
    bool resolve(const EndpointId&, ResolveCallbacks, ResolveHandle*) override { return false; }
};

class FailingAddressLookup final : public AddressLookup {
public:
    FailingAddressLookup(io::MockEventLoop* loop, int64_t delay_ms)
        : loop_(loop), delay_ms_(delay_ms) {}

    std::string_view provenance() const override { return "failing-test"; }
    void publish(const EndpointData&) override {}
    bool resolve(const EndpointId&, ResolveCallbacks cbs, ResolveHandle* out_handle) override {
        auto st = std::make_shared<ResolveHandle::State>();
        auto tid = loop_->schedule_after(delay_ms_, [st, cbs = std::move(cbs)]() mutable {
            if (st->cancelled.load()) return;
            if (cbs.on_error) cbs.on_error(AddressLookupError{"failing-test", "boom"});
            if (cbs.on_complete) cbs.on_complete();
        });
        st->on_cancel = [loop = loop_, tid]() { loop->cancel_timer(tid); };
        if (out_handle) *out_handle = ResolveHandle(st);
        return true;
    }

private:
    io::MockEventLoop* loop_;
    int64_t delay_ms_;
};

class DelayedMemoryLookup final : public AddressLookup {
public:
    DelayedMemoryLookup(io::MockEventLoop* loop,
                        int64_t delay_ms,
                        std::string prov,
                        std::shared_ptr<MemoryLookup> backing)
        : loop_(loop), delay_ms_(delay_ms), prov_(std::move(prov)), backing_(std::move(backing)) {}

    std::string_view provenance() const override { return prov_; }
    void publish(const EndpointData& data) override { backing_->publish(data); }
    bool resolve(const EndpointId& id, ResolveCallbacks cbs, ResolveHandle* out_handle) override {
        auto info = backing_->get_endpoint_info(id);
        if (!info.has_value()) return false;
        auto st = std::make_shared<ResolveHandle::State>();
        auto tid = loop_->schedule_after(
            delay_ms_, [st, info = std::move(*info), prov = prov_, cbs = std::move(cbs)]() mutable {
                if (st->cancelled.load()) return;
                if (cbs.on_item) cbs.on_item(AddressLookupItem{std::move(info), prov, std::nullopt});
                if (cbs.on_complete) cbs.on_complete();
            });
        st->on_cancel = [loop = loop_, tid]() { loop->cancel_timer(tid); };
        if (out_handle) *out_handle = ResolveHandle(st);
        return true;
    }

private:
    io::MockEventLoop* loop_;
    int64_t delay_ms_;
    std::string prov_;
    std::shared_ptr<MemoryLookup> backing_;
};

class RecordingLookup final : public AddressLookup {
public:
    std::string_view provenance() const override { return "recording"; }
    void publish(const EndpointData& data) override { published.push_back(data); }
    bool resolve(const EndpointId&, ResolveCallbacks, ResolveHandle*) override { return false; }

    std::vector<EndpointData> published;
};

class MockPkarrHttpClient final : public io::HttpClient {
public:
    struct CapturedRequest {
        io::HttpRequest req;
        std::function<void(io::HttpResponse)> cb;
        std::shared_ptr<io::RequestHandle::State> state;
    };

    io::RequestHandle send(io::HttpRequest req,
                           std::function<void(io::HttpResponse)> cb) override {
        auto st = std::make_shared<io::RequestHandle::State>();
        if (auto_respond) {
            auto resp = handle_auto(req);
            if (!st->cancelled.load()) cb(std::move(resp));
            return io::RequestHandle(st);
        }
        pending.push_back(CapturedRequest{std::move(req), std::move(cb), st});
        return io::RequestHandle(st);
    }

    io::HttpResponse handle_auto(const io::HttpRequest& req) {
        recorded_requests.push_back(req);
        io::HttpResponse resp;
        if (force_error_count > 0) {
            force_error_count--;
            resp.status_code = 503;
            return resp;
        }
        if (req.method == io::HttpMethod::kPut) {
            store[req.url] = req.body;
            resp.status_code = 200;
            return resp;
        }
        if (req.method == io::HttpMethod::kGet) {
            auto it = store.find(req.url);
            if (it == store.end()) {
                resp.status_code = 404;
                return resp;
            }
            resp.status_code = 200;
            resp.body = it->second;
            return resp;
        }
        resp.status_code = 405;
        return resp;
    }

    bool auto_respond = true;
    int force_error_count = 0;
    std::map<std::string, std::vector<uint8_t>> store;
    std::vector<io::HttpRequest> recorded_requests;
    std::deque<CapturedRequest> pending;
};

// --- Defaults Tests ---

TEST(DefaultsTest, OfficialN0ProdAndStagingRelaysAndPkarr) {
    auto prod_urls = defaults::prod::default_relay_urls();
    ASSERT_EQ(prod_urls.size(), 4u);
    EXPECT_EQ(prod_urls[0].as_str(), "https://use1-1.relay.n0.iroh.link./");
    EXPECT_EQ(prod_urls[1].as_str(), "https://usw1-1.relay.n0.iroh.link./");
    EXPECT_EQ(prod_urls[2].as_str(), "https://euc1-1.relay.n0.iroh.link./");
    EXPECT_EQ(prod_urls[3].as_str(), "https://aps1-1.relay.n0.iroh.link./");

    auto staging_urls = defaults::staging::default_relay_urls();
    ASSERT_EQ(staging_urls.size(), 2u);
    EXPECT_EQ(staging_urls[0].as_str(), "https://use1-1.staging-relay.n0.iroh.link./");
    EXPECT_EQ(staging_urls[1].as_str(), "https://euc1-1.staging-relay.n0.iroh.link./");

    EXPECT_EQ(defaults::kN0DnsPkarrRelayProd, "https://dns.iroh.link/pkarr");
    EXPECT_EQ(defaults::kN0DnsPkarrRelayStaging, "https://staging-dns.iroh.link/pkarr");
}

// --- MemoryLookup Tests (mirroring iroh/src/address_lookup/memory.rs) ---

TEST(MemoryLookupTest, BasicAddGetRemove) {
    MemoryLookup lookup;
    std::array<uint8_t, 32> seed{};
    auto sk = SecretKey::from_bytes(seed);
    auto id = sk.public_key();

    EndpointAddr addr(id);
    addr.with_relay_url(RelayUrl::parse("https://example.com").value());
    auto user_data = UserData::from_str("foobar").value();
    auto info = EndpointInfo::from_endpoint_addr(addr);
    info.with_user_data(user_data);

    lookup.add_endpoint_info(info);

    auto back = lookup.get_endpoint_info(id);
    ASSERT_TRUE(back.has_value());
    EXPECT_EQ(*back, info);
    EXPECT_EQ(back->user_data(), std::optional<UserData>(user_data));
    EXPECT_EQ(back->to_endpoint_addr(), addr);

    auto removed = lookup.remove_endpoint_info(id);
    ASSERT_TRUE(removed.has_value());
    EXPECT_EQ(*removed, info);
    EXPECT_FALSE(lookup.get_endpoint_info(id).has_value());
}

TEST(MemoryLookupTest, CustomProvenance) {
    MemoryLookup lookup("foo");
    std::array<uint8_t, 32> seed{};
    auto id = SecretKey::from_bytes(seed).public_key();

    EndpointAddr addr(id);
    addr.with_relay_url(RelayUrl::parse("https://example.com").value());
    lookup.add_endpoint_info(addr);

    std::vector<AddressLookupItem> items;
    bool completed = false;
    bool started = lookup.resolve(
        id,
        ResolveCallbacks{
            .on_item = [&](AddressLookupItem item) { items.push_back(std::move(item)); },
            .on_error = nullptr,
            .on_complete = [&]() { completed = true; },
        });
    ASSERT_TRUE(started);
    ASSERT_TRUE(completed);
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items[0].provenance, "foo");
    ASSERT_EQ(items[0].relay_urls().size(), 1u);
    EXPECT_EQ(items[0].relay_urls()[0].as_str(), "https://example.com/");
}

// --- AddressLookupServices Tests (mirroring iroh/src/address_lookup.rs) ---

TEST(AddressLookupServicesTest, CombinedWithEmptyAndRightAndLying) {
    auto shared = std::make_shared<MemoryLookup>("shared");
    auto lying = std::make_shared<MemoryLookup>("lying");
    auto peer = SecretKey::generate().public_key();

    EndpointAddr right_addr(peer);
    right_addr.with_relay_url(RelayUrl::parse("https://good.example/").value());
    shared->add_endpoint_info(right_addr);

    EndpointAddr wrong_addr(peer);
    wrong_addr.with_ip_addr(SocketAddr::parse("240.0.0.1:1000").value());
    lying->add_endpoint_info(wrong_addr);

    AddressLookupServices services;
    services.add(std::make_shared<EmptyAddressLookup>());
    services.add(lying);
    services.add(shared);
    EXPECT_EQ(services.size(), 3u);

    std::vector<AddressLookupItem> items;
    std::optional<Result<void, AddressLookupFailed>> done;
    services.resolve(
        peer,
        [&](AddressLookupItem item) { items.push_back(std::move(item)); },
        [&](Result<void, AddressLookupFailed> r) { done = std::move(r); });

    ASSERT_TRUE(done.has_value());
    EXPECT_TRUE(done->is_ok());
    ASSERT_EQ(items.size(), 2u);
    EXPECT_EQ(items[0].provenance, "lying");
    EXPECT_EQ(items[1].provenance, "shared");
}

// Regression test for iroh#4125: early failing resolver must NOT hide later succeeding resolver.
TEST(AddressLookupServicesTest, SucceedsAfterOtherResolverErrors) {
    io::MockEventLoop loop;
    auto backing = std::make_shared<MemoryLookup>("working");
    auto peer = SecretKey::generate().public_key();
    EndpointAddr right_addr(peer);
    right_addr.with_relay_url(RelayUrl::parse("https://use1-1.relay.n0.iroh.link.").value());
    backing->add_endpoint_info(right_addr);

    AddressLookupServices services;
    services.add(std::make_shared<FailingAddressLookup>(&loop, 50));
    services.add(std::make_shared<DelayedMemoryLookup>(&loop, 200, "working", backing));

    std::vector<AddressLookupItem> items;
    std::optional<Result<void, AddressLookupFailed>> done;
    services.resolve(
        peer,
        [&](AddressLookupItem item) { items.push_back(std::move(item)); },
        [&](Result<void, AddressLookupFailed> r) { done = std::move(r); });

    // At 50ms failing resolver errors, but merged resolve MUST stay open!
    loop.advance_ms(60);
    EXPECT_FALSE(done.has_value());
    EXPECT_TRUE(items.empty());

    // At 200ms working resolver delivers its item and completes with Ok!
    loop.advance_ms(200);
    ASSERT_TRUE(done.has_value());
    EXPECT_TRUE(done->is_ok());
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items[0].provenance, "working");
    EXPECT_EQ(services.metrics().lookups, 1u);
    EXPECT_EQ(services.metrics().lookups_failed, 0u);
    EXPECT_EQ(services.metrics().service_errors.at("failing-test"), 1u);
    EXPECT_EQ(services.metrics().service_results.at("working"), 1u);
}

TEST(AddressLookupServicesTest, AddressLookupMetrics) {
    io::MockEventLoop loop;
    auto peer = SecretKey::generate().public_key();

    // 1. One succeeding + one failing service.
    {
        auto succeeding = std::make_shared<MemoryLookup>("static-test");
        EndpointData data({TransportAddr::ip(SocketAddr::parse("127.0.0.1:1").value())});
        succeeding->add_endpoint_info(EndpointInfo::from_parts(peer, data));

        AddressLookupServices services;
        services.add(succeeding);
        services.add(std::make_shared<FailingAddressLookup>(&loop, 10));

        bool done = false;
        services.resolve(peer, [](AddressLookupItem) {}, [&](auto) { done = true; });
        loop.advance_ms(20);
        ASSERT_TRUE(done);

        EXPECT_EQ(services.metrics().lookups, 1u);
        EXPECT_EQ(services.metrics().lookups_failed, 0u);
        EXPECT_EQ(services.metrics().service_results.at("static-test"), 1u);
        EXPECT_EQ(services.metrics().service_errors.at("failing-test"), 1u);
    }

    // 2. Only failing service -> lookups_failed == 1.
    {
        AddressLookupServices services;
        services.add(std::make_shared<FailingAddressLookup>(&loop, 10));

        std::optional<Result<void, AddressLookupFailed>> done;
        services.resolve(peer, [](AddressLookupItem) {}, [&](auto r) { done = std::move(r); });
        loop.advance_ms(20);
        ASSERT_TRUE(done.has_value());
        EXPECT_TRUE(done->is_err());
        EXPECT_EQ(services.metrics().lookups_failed, 1u);
    }

    // 3. No services configured -> lookups == 1, lookups_failed == 1.
    {
        AddressLookupServices services;
        std::optional<Result<void, AddressLookupFailed>> done;
        services.resolve(peer, [](AddressLookupItem) {}, [&](auto r) { done = std::move(r); });
        ASSERT_TRUE(done.has_value());
        EXPECT_TRUE(done->is_err());
        EXPECT_EQ(services.metrics().lookups, 1u);
        EXPECT_EQ(services.metrics().lookups_failed, 1u);
    }
}

TEST(AddressLookupServicesTest, ConcurrentAddressLookupAddrFilter) {
    auto recorder = std::make_shared<RecordingLookup>();
    AddressLookupServices lookup;
    lookup.set_addr_filter(AddrFilter::relay_only());
    lookup.add(recorder);

    auto relay_url = RelayUrl::parse("https://relay.example.com").value();
    auto ip_addr = SocketAddr::parse("1.2.3.4:1234").value();
    EndpointData data({
        TransportAddr::relay(relay_url),
        TransportAddr::ip(ip_addr),
    });
    lookup.publish(data);

    ASSERT_EQ(recorder->published.size(), 1u);
    EXPECT_EQ(recorder->published[0].addrs(),
              std::vector<TransportAddr>{TransportAddr::relay(relay_url)});
}

// --- PkarrPublisher & PkarrResolver Tests ---

TEST(PkarrLookupTest, PublishAndResolveRoundtripWithRelayOnlyDefaultFilter) {
    io::MockEventLoop loop;
    MockPkarrHttpClient http;
    auto sk = SecretKey::generate();
    auto id = sk.public_key();

    PkarrPublisher publisher(sk, &http, &loop, PkarrPublisherOptions::n0_staging());
    PkarrResolver resolver(&http, PkarrResolverOptions::n0_staging());

    auto relay_url = RelayUrl::parse("https://use1-1.staging-relay.n0.iroh.link.").value();
    auto ip_addr = SocketAddr::parse("192.0.2.5:7842").value();
    EndpointData data({TransportAddr::relay(relay_url), TransportAddr::ip(ip_addr)});
    data.with_user_data(UserData::from_str("hello-pkarr").value());

    publisher.publish(data);
    EXPECT_EQ(publisher.successful_publishes(), 1u);
    ASSERT_EQ(http.recorded_requests.size(), 1u);
    EXPECT_EQ(http.recorded_requests[0].method, io::HttpMethod::kPut);
    EXPECT_EQ(http.recorded_requests[0].url,
              "https://staging-dns.iroh.link/pkarr/" + id.to_z32());

    // Resolve back via PkarrResolver and verify Ed25519 signature + relay-only filtering!
    std::vector<AddressLookupItem> resolved;
    bool completed = false;
    resolver.resolve(
        id,
        ResolveCallbacks{
            .on_item = [&](AddressLookupItem item) { resolved.push_back(std::move(item)); },
            .on_error = nullptr,
            .on_complete = [&]() { completed = true; },
        });
    ASSERT_TRUE(completed);
    ASSERT_EQ(resolved.size(), 1u);
    EXPECT_EQ(resolved[0].provenance, "pkarr");
    EXPECT_EQ(resolved[0].endpoint_id(), id);
    ASSERT_EQ(resolved[0].relay_urls().size(), 1u);
    EXPECT_EQ(resolved[0].relay_urls()[0], relay_url);
    EXPECT_TRUE(resolved[0].ip_addrs().empty());  // Default relay_only() filter excluded IP!
    EXPECT_EQ(resolved[0].endpoint_info.user_data()->as_str(), "hello-pkarr");

    // Advance 5 minutes -> automatic republish fires.
    loop.advance_ms(kDefaultPkarrRepublishIntervalMs);
    EXPECT_EQ(publisher.successful_publishes(), 2u);
}

TEST(PkarrLookupTest, PublisherLinearBackoffRetryAndResolverRejectsTamper) {
    io::MockEventLoop loop;
    MockPkarrHttpClient http;
    http.force_error_count = 2;  // Fail first 2 PUTs, succeed on 3rd.
    auto sk = SecretKey::generate();
    auto id = sk.public_key();

    PkarrPublisher publisher(sk, &http, &loop, PkarrPublisherOptions::n0_staging());
    EndpointData data({TransportAddr::relay(
        RelayUrl::parse("https://use1-1.staging-relay.n0.iroh.link.").value())});

    // Attempt 1 fails immediately -> schedules retry in 1s.
    publisher.publish(data);
    EXPECT_EQ(publisher.failed_attempts(), 1u);
    EXPECT_EQ(publisher.successful_publishes(), 0u);

    // At 900ms not retried yet; at 1000ms attempt 2 fails -> schedules retry in 2s.
    loop.advance_ms(900);
    EXPECT_EQ(publisher.failed_attempts(), 1u);
    loop.advance_ms(100);
    EXPECT_EQ(publisher.failed_attempts(), 2u);

    // At +1900ms not retried yet; at +2000ms attempt 3 succeeds!
    loop.advance_ms(1900);
    EXPECT_EQ(publisher.failed_attempts(), 2u);
    loop.advance_ms(100);
    EXPECT_EQ(publisher.failed_attempts(), 0u);
    EXPECT_EQ(publisher.successful_publishes(), 1u);

    // Tamper stored relay payload -> PkarrResolver must emit on_error and NO item.
    std::string key_url = "https://staging-dns.iroh.link/pkarr/" + id.to_z32();
    ASSERT_TRUE(http.store.count(key_url) == 1u);
    http.store[key_url][0] ^= 0xFF;

    PkarrResolver resolver(&http, PkarrResolverOptions::n0_staging());
    int items = 0;
    int errors = 0;
    bool completed = false;
    resolver.resolve(
        id,
        ResolveCallbacks{
            .on_item = [&](AddressLookupItem) { items++; },
            .on_error = [&](AddressLookupError) { errors++; },
            .on_complete = [&]() { completed = true; },
        });
    EXPECT_TRUE(completed);
    EXPECT_EQ(items, 0);
    EXPECT_EQ(errors, 1);
}

}  // namespace
}  // namespace iroh::net
