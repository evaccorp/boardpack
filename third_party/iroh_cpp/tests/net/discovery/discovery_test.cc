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

// Regression tests for DISC-1 (UAF on destruction) & DISC-2 (MergeState <-> on_cancel cycle leak).
TEST(AddressLookupServicesTest, DestructorCancelsInFlightAndPreventsUaf) {
    io::MockEventLoop loop;
    MockPkarrHttpClient http;
    http.auto_respond = false;
    auto sk = SecretKey::generate();
    auto id = sk.public_key();

    // Also include a rogue resolver that ignores cancel() and fires callbacks after destruction.
    struct RogueAsyncLookup final : public AddressLookup {
        std::string_view provenance() const override { return "rogue"; }
        void publish(const EndpointData&) override {}
        bool resolve(const EndpointId&, ResolveCallbacks cbs, ResolveHandle* out) override {
            saved_cbs = std::move(cbs);
            if (out) *out = ResolveHandle(std::make_shared<ResolveHandle::State>());
            return true;
        }
        ResolveCallbacks saved_cbs;
    };

    auto rogue = std::make_shared<RogueAsyncLookup>();
    auto resolver = std::make_shared<PkarrResolver>(&http, PkarrResolverOptions::n0_staging());

    int items_called = 0;
    int done_called = 0;
    ResolveHandle leaked_handle;
    {
        AddressLookupServices services;
        services.add(resolver);
        services.add(std::make_shared<FailingAddressLookup>(&loop, 50));
        services.add(rogue);

        leaked_handle = services.resolve(
            id, [&](AddressLookupItem) { items_called++; }, [&](auto) { done_called++; });
        ASSERT_EQ(http.pending.size(), 1u);
        // Destroy AddressLookupServices WITHOUT cancelling leaked_handle first!
    }

    // In-flight HTTP request must have been cancelled by ~AddressLookupServices().
    EXPECT_TRUE(http.pending.front().state->cancelled.load());

    // Delivering delayed HTTP response, timer tick, and rogue late callbacks must NOT UAF or fire.
    auto valid_pkt = dns::SignedPacket::from_txt_strings(
                         sk, "_iroh", {"relay=https://use1-1.staging-relay.n0.iroh.link./"}, 30)
                         .value();
    io::HttpResponse resp;
    resp.status_code = 200;
    resp.body = valid_pkt.to_relay_payload();
    http.pending.front().cb(std::move(resp));
    loop.advance_ms(100);

    if (rogue->saved_cbs.on_item) {
        rogue->saved_cbs.on_item(AddressLookupItem{EndpointInfo(id), "rogue", std::nullopt});
    }
    if (rogue->saved_cbs.on_error) {
        rogue->saved_cbs.on_error(AddressLookupError{"rogue", "late"});
    }
    if (rogue->saved_cbs.on_complete) {
        rogue->saved_cbs.on_complete();
    }

    EXPECT_EQ(items_called, 0);
    EXPECT_EQ(done_called, 0);
}

TEST(AddressLookupServicesTest, CompletedResolveBreaksReferenceCycleAndReleasesClosures) {
    io::MockEventLoop loop;
    auto backing = std::make_shared<MemoryLookup>("working");
    auto peer = SecretKey::generate().public_key();
    EndpointAddr addr(peer);
    addr.with_relay_url(RelayUrl::parse("https://good.example/").value());
    backing->add_endpoint_info(addr);

    AddressLookupServices services;
    services.add(std::make_shared<DelayedMemoryLookup>(&loop, 50, "working", backing));

    std::weak_ptr<int> weak_item_token;
    std::weak_ptr<int> weak_done_token;
    ResolveHandle kept_handle;
    {
        auto item_tok = std::make_shared<int>(1);
        auto done_tok = std::make_shared<int>(2);
        weak_item_token = item_tok;
        weak_done_token = done_tok;

        kept_handle = services.resolve(
            peer, [item_tok](AddressLookupItem) { (void)*item_tok; },
            [done_tok](Result<void, AddressLookupFailed>) { (void)*done_tok; });
    }

    // Still pending -> closures are alive.
    EXPECT_FALSE(weak_item_token.expired());
    EXPECT_FALSE(weak_done_token.expired());

    // Complete normally WITHOUT calling kept_handle.cancel() -> cycle must NOT keep closures alive!
    loop.advance_ms(100);
    EXPECT_TRUE(weak_item_token.expired());
    EXPECT_TRUE(weak_done_token.expired());
}

TEST(AddressLookupServicesTest, HangingLookupThatDropsCallbacksIsCancelledByHandleAndDestructor) {
    struct HangingLookup final : public AddressLookup {
        std::string_view provenance() const override { return "hanging"; }
        void publish(const EndpointData&) override {}
        bool resolve(const EndpointId&, ResolveCallbacks /*dropped*/,
                     ResolveHandle* out_handle) override {
            auto st = std::make_shared<ResolveHandle::State>();
            st->on_cancel = [this]() { ++cancel_count; };
            if (out_handle) *out_handle = ResolveHandle(st);
            return true;
        }
        int cancel_count = 0;
    };

    const auto peer = SecretKey::generate().public_key();

    // 1. Explicit ResolveHandle::cancel() must still reach child HangingLookup even when it
    //    dropped ResolveCallbacks, and must release MergeState + captured closures immediately.
    {
        auto hanging = std::make_shared<HangingLookup>();
        AddressLookupServices services;
        services.add(hanging);

        std::weak_ptr<int> weak_tok;
        ResolveHandle handle;
        {
            auto tok = std::make_shared<int>(42);
            weak_tok = tok;
            handle = services.resolve(
                peer, [tok](AddressLookupItem) { (void)*tok; },
                [tok](Result<void, AddressLookupFailed>) { (void)*tok; });
        }
        EXPECT_FALSE(weak_tok.expired());
        EXPECT_EQ(hanging->cancel_count, 0);

        handle.cancel();
        EXPECT_EQ(hanging->cancel_count, 1);
        EXPECT_TRUE(weak_tok.expired());
    }

    // 2. Destroying AddressLookupServices while HangingLookup is in flight must also cancel it.
    {
        auto hanging = std::make_shared<HangingLookup>();
        std::weak_ptr<int> weak_tok;
        ResolveHandle kept_handle;
        {
            AddressLookupServices services;
            services.add(hanging);
            auto tok = std::make_shared<int>(99);
            weak_tok = tok;
            kept_handle = services.resolve(
                peer, [tok](AddressLookupItem) { (void)*tok; },
                [tok](Result<void, AddressLookupFailed>) { (void)*tok; });
            EXPECT_EQ(hanging->cancel_count, 0);
        }
        EXPECT_EQ(hanging->cancel_count, 1);
        EXPECT_TRUE(weak_tok.expired());
    }
}

// Regression tests for DISC-3 (anti-rollback LRU cache) & DISC-4 (max_response_bytes = 1072).
TEST(PkarrLookupTest, AntiRollbackCacheAndMaxResponseBytesLimit) {
    MockPkarrHttpClient http;
    auto sk = SecretKey::generate();
    auto id = sk.public_key();
    const std::string url = "https://staging-dns.iroh.link/pkarr/" + id.to_z32();

    auto opts = PkarrResolverOptions::n0_staging();
    opts.max_cache_entries = 2;
    PkarrResolver resolver(&http, opts);

    auto make_payload = [](const SecretKey& key, std::string_view relay, uint64_t ts_us) {
        return dns::SignedPacket::from_txt_strings(
                   key, "_iroh", {"relay=" + std::string(relay)}, 30,
                   dns::Timestamp::from_micros(ts_us))
            .value()
            .to_relay_payload();
    };

    auto run_resolve = [&](const EndpointId& target, std::vector<AddressLookupItem>& out_items,
                           std::vector<AddressLookupError>& out_errs) {
        out_items.clear();
        out_errs.clear();
        bool done = false;
        resolver.resolve(
            target,
            ResolveCallbacks{
                .on_item = [&](AddressLookupItem item) { out_items.push_back(std::move(item)); },
                .on_error = [&](AddressLookupError err) { out_errs.push_back(std::move(err)); },
                .on_complete = [&]() { done = true; },
            });
        ASSERT_TRUE(done);
    };

    std::vector<AddressLookupItem> items;
    std::vector<AddressLookupError> errs;

    // 1. Initial resolve at ts=2000 succeeds and requests max_response_bytes == 1072 (DISC-4).
    http.store[url] = make_payload(sk, "https://v2.example/", 2000);
    run_resolve(id, items, errs);
    ASSERT_EQ(items.size(), 1u);
    EXPECT_TRUE(errs.empty());
    ASSERT_FALSE(http.recorded_requests.empty());
    EXPECT_EQ(http.recorded_requests.back().max_response_bytes, dns::kMaxSignedPacketSize - 32);

    // 2. Exact replay of current packet at ts=2000 is permitted.
    run_resolve(id, items, errs);
    ASSERT_EQ(items.size(), 1u);
    EXPECT_TRUE(errs.empty());

    // 3. Rollback to strictly older timestamp ts=1000 is rejected!
    http.store[url] = make_payload(sk, "https://old-v1.example/", 1000);
    run_resolve(id, items, errs);
    EXPECT_TRUE(items.empty());
    ASSERT_EQ(errs.size(), 1u);

    // 4. Advance to ts=3000 with "https://z.example/" succeeds.
    http.store[url] = make_payload(sk, "https://z.example/", 3000);
    run_resolve(id, items, errs);
    ASSERT_EQ(items.size(), 1u);
    EXPECT_TRUE(errs.empty());

    // 5. Same timestamp ts=3000 with lexicographically smaller DNS ("https://a.example/") rejected.
    http.store[url] = make_payload(sk, "https://a.example/", 3000);
    run_resolve(id, items, errs);
    EXPECT_TRUE(items.empty());
    ASSERT_EQ(errs.size(), 1u);

    // 6. Bounded LRU capacity (2): inserting 2 other endpoints evicts `id` cleanly.
    auto sk2 = SecretKey::generate();
    auto sk3 = SecretKey::generate();
    http.store["https://staging-dns.iroh.link/pkarr/" + sk2.public_key().to_z32()] =
        make_payload(sk2, "https://p2.example/", 5000);
    http.store["https://staging-dns.iroh.link/pkarr/" + sk3.public_key().to_z32()] =
        make_payload(sk3, "https://p3.example/", 5000);
    run_resolve(sk2.public_key(), items, errs);
    ASSERT_EQ(items.size(), 1u);
    run_resolve(sk3.public_key(), items, errs);
    ASSERT_EQ(items.size(), 1u);
    // `id` was evicted -> cache does not grow past max_cache_entries.
    http.store[url] = make_payload(sk, "https://after-evict.example/", 1000);
    run_resolve(id, items, errs);
    ASSERT_EQ(items.size(), 1u);
}

TEST(AddressLookupServicesTest, ReentrantPublishAndResolveDestructionAreSafe) {
    // ASTRA6-BASE-1 + CROSS-8: mutating services_ during publish() must not invalidate iteration.
    struct ReentrantPublisher final : public AddressLookup {
        explicit ReentrantPublisher(AddressLookupServices* owner) : owner_(owner) {}
        std::string_view provenance() const override { return "reentrant-pub"; }
        void publish(const EndpointData&) override {
            calls++;
            if (calls == 1) {
                for (int i = 0; i < 32; ++i) {
                    owner_->add(std::make_shared<RecordingLookup>());
                }
            }
        }
        bool resolve(const EndpointId&, ResolveCallbacks, ResolveHandle*) override { return false; }
        AddressLookupServices* owner_;
        int calls = 0;
    };

    AddressLookupServices services;
    auto first = std::make_shared<ReentrantPublisher>(&services);
    auto second = std::make_shared<RecordingLookup>();
    services.add(first);
    services.add(second);

    EndpointData data({TransportAddr::relay(RelayUrl::parse("https://r.example/").value())});
    services.publish(data);
    EXPECT_EQ(first->calls, 1);
    EXPECT_EQ(second->published.size(), 1u);

    // ASTRA6-BASE-3: destroying AddressLookupServices inside a child resolve() cancels cleanly
    // and never starts subsequent services.
    struct DestroyOwnerOnResolve final : public AddressLookup {
        std::string_view provenance() const override { return "destroy-owner"; }
        void publish(const EndpointData&) override {}
        bool resolve(const EndpointId&, ResolveCallbacks, ResolveHandle* out_handle) override {
            auto st = std::make_shared<ResolveHandle::State>();
            st->on_cancel = [this]() { ++cancelled_count; };
            if (out_handle) *out_handle = ResolveHandle(st);
            if (owner) owner->reset();
            return true;
        }
        std::unique_ptr<AddressLookupServices>* owner = nullptr;
        int cancelled_count = 0;
    };
    struct NeverCalledLookup final : public AddressLookup {
        std::string_view provenance() const override { return "never"; }
        void publish(const EndpointData&) override {}
        bool resolve(const EndpointId&, ResolveCallbacks, ResolveHandle*) override {
            ++started_count;
            return true;
        }
        int started_count = 0;
    };

    auto svc_ptr = std::make_unique<AddressLookupServices>();
    auto killer = std::make_shared<DestroyOwnerOnResolve>();
    auto never = std::make_shared<NeverCalledLookup>();
    killer->owner = &svc_ptr;
    svc_ptr->add(killer);
    svc_ptr->add(never);

    auto peer = SecretKey::generate().public_key();
    auto handle = svc_ptr->resolve(peer, [](AddressLookupItem) {}, [](auto) {});
    EXPECT_EQ(svc_ptr, nullptr);
    EXPECT_EQ(never->started_count, 0);
    EXPECT_GE(killer->cancelled_count, 1);
    (void)handle;

    // ASTRA6-BASE-2 hygiene: cancel() clears on_cancel immediately.
    auto tok = std::make_shared<int>(7);
    std::weak_ptr<int> weak_tok = tok;
    auto hstate = std::make_shared<ResolveHandle::State>();
    hstate->on_cancel = [tok]() { (void)*tok; };
    tok.reset();
    ResolveHandle h(hstate);
    EXPECT_FALSE(weak_tok.expired());
    h.cancel();
    EXPECT_TRUE(weak_tok.expired());
}

TEST(PkarrLookupTest, BaseUrlValidationSplicingReentrantStopAndRetryCap) {
    io::MockEventLoop loop;
    MockPkarrHttpClient http;
    auto sk = SecretKey::generate();
    auto id = sk.public_key();

    // ASTRA6-BASE-10: splice /<z32> before ? or #.
    EXPECT_EQ(PkarrResolver::build_pkarr_url("https://dns.example/pkarr?foo=1", id),
              "https://dns.example/pkarr/" + id.to_z32() + "?foo=1");
    EXPECT_EQ(PkarrResolver::build_pkarr_url("https://dns.example/pkarr/#frag", id),
              "https://dns.example/pkarr/" + id.to_z32() + "#frag");

    // Reject invalid base URLs (query, fragment, control chars, userinfo) before send().
    for (const char* bad_base : {
             "https://dns.example/pkarr?x=1",
             "https://dns.example/pkarr#frag",
             "https://dns.example/pkarr\r\n",
             "https://user:pass@dns.example/pkarr",
         }) {
        PkarrPublisherOptions pub_opts;
        pub_opts.pkarr_relay_url = bad_base;
        PkarrPublisher bad_pub(sk, &http, &loop, pub_opts);
        EndpointData d({TransportAddr::relay(RelayUrl::parse("https://r.example/").value())});
        bad_pub.publish(d);
        EXPECT_EQ(http.recorded_requests.size(), 0u) << bad_base;

        PkarrResolverOptions res_opts;
        res_opts.pkarr_relay_url = bad_base;
        PkarrResolver bad_res(&http, res_opts);
        int errs = 0;
        bool done = false;
        bad_res.resolve(id, ResolveCallbacks{
                                .on_item = nullptr,
                                .on_error = [&](AddressLookupError) { ++errs; },
                                .on_complete = [&]() { done = true; },
                            });
        EXPECT_TRUE(done) << bad_base;
        EXPECT_EQ(errs, 1) << bad_base;
        EXPECT_EQ(http.recorded_requests.size(), 0u) << bad_base;
    }

    // ASTRA6-CROSS-8: reentrant stop() inside AddrFilter does not UAF or send.
    PkarrPublisher* pub_raw = nullptr;
    PkarrPublisherOptions stop_opts = PkarrPublisherOptions::n0_staging();
    stop_opts.addr_filter = AddrFilter([&](const std::vector<TransportAddr>& addrs) {
        if (pub_raw) pub_raw->stop();
        return addrs;
    });
    PkarrPublisher stopping_pub(sk, &http, &loop, stop_opts);
    pub_raw = &stopping_pub;
    EndpointData d({TransportAddr::relay(RelayUrl::parse("https://r.example/").value())});
    stopping_pub.publish(d);
    EXPECT_EQ(http.recorded_requests.size(), 0u);

    // VERIFY-BASE-2: retry backoff caps at republish_interval_ms.
    http.force_error_count = 10;
    PkarrPublisherOptions cap_opts = PkarrPublisherOptions::n0_staging();
    cap_opts.republish_interval_ms = 2500;
    PkarrPublisher capped_pub(sk, &http, &loop, cap_opts);
    capped_pub.publish(d);  // attempt 1 fails -> retry in 1000ms
    loop.advance_ms(1000);  // attempt 2 fails -> retry in 2000ms
    loop.advance_ms(2000);  // attempt 3 fails -> retry capped at 2500ms (not 3000ms!)
    EXPECT_EQ(capped_pub.failed_attempts(), 3u);
    loop.advance_ms(2400);
    EXPECT_EQ(capped_pub.failed_attempts(), 3u);
    loop.advance_ms(100);
    EXPECT_EQ(capped_pub.failed_attempts(), 4u);

    // VERIFY-BASE-2: deterministic local build error (PacketTooLarge) does not schedule retries.
    PkarrPublisherOptions big_opts = PkarrPublisherOptions::n0_staging();
    big_opts.addr_filter = AddrFilter::unfiltered();
    PkarrPublisher big_pub(sk, &http, &loop, big_opts);
    EndpointData big_data;
    for (int i = 0; i < 40; ++i) {
        big_data.add_relay_url(
            RelayUrl::parse("https://very-long-relay-host-" + std::to_string(i) + ".example.com/")
                .value());
    }
    big_pub.publish(big_data);
    EXPECT_EQ(big_pub.failed_attempts(), 1u);
    loop.advance_ms(60000);
    EXPECT_EQ(big_pub.failed_attempts(), 1u);
}

}  // namespace
}  // namespace iroh::net
