#include "iroh/net/net_report/net_report.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/io/http_client.hpp"

namespace iroh::net::net_report {
namespace {

base::RelayUrl parse_relay(std::string_view s) {
    auto res = base::RelayUrl::parse(s);
    EXPECT_TRUE(res.is_ok()) << "Failed to parse relay URL: " << s;
    return res.value();
}

base::RelayUrl numbered_relay(uint16_t i) {
    return parse_relay("http://" + std::to_string(i) + ".com");
}

struct RecordedRequest {
    io::HttpRequest request;
    int64_t sent_at_us = 0;
    bool cancelled = false;
    bool completed = false;
    std::function<void(io::HttpResponse)> callback;
};

// Deterministic mock HttpClient backed by MockEventLoop timers or manual completion.
class MockHttpClient final : public io::HttpClient {
public:
    using Handler = std::function<void(std::shared_ptr<RecordedRequest>)>;

    explicit MockHttpClient(io::MockEventLoop* loop, Handler handler = {})
        : loop_(loop), handler_(std::move(handler)) {}

    void set_handler(Handler handler) { handler_ = std::move(handler); }

    io::RequestHandle send(io::HttpRequest request,
                           std::function<void(io::HttpResponse)> callback) override {
        auto rec = std::make_shared<RecordedRequest>();
        rec->request = std::move(request);
        rec->sent_at_us = loop_ ? loop_->now_monotonic_us() : 0;
        rec->callback = std::move(callback);
        requests_.push_back(rec);

        auto state = std::make_shared<io::RequestHandle::State>();
        state->on_cancel = [rec]() {
            rec->cancelled = true;
            rec->callback = {};
        };

        if (handler_) {
            handler_(rec);
        }
        return io::RequestHandle(state);
    }

    // Helper: schedules an HTTP response after `delay_ms` on `loop_`.
    void respond_after(const std::shared_ptr<RecordedRequest>& rec,
                       int64_t delay_ms,
                       io::HttpResponse resp) {
        ASSERT_NE(loop_, nullptr);
        loop_->schedule_after(delay_ms, [rec, resp = std::move(resp)]() mutable {
            if (rec->cancelled || rec->completed) {
                return;
            }
            rec->completed = true;
            auto cb = std::move(rec->callback);
            if (cb) {
                cb(std::move(resp));
            }
        });
    }

    const std::vector<std::shared_ptr<RecordedRequest>>& requests() const {
        return requests_;
    }

    size_t count_for_url(std::string_view url) const {
        size_t n = 0;
        for (const auto& r : requests_) {
            if (r->request.url == url) {
                ++n;
            }
        }
        return n;
    }

    size_t cancelled_count_for_url(std::string_view url) const {
        size_t n = 0;
        for (const auto& r : requests_) {
            if (r->request.url == url && r->cancelled) {
                ++n;
            }
        }
        return n;
    }

private:
    io::MockEventLoop* loop_ = nullptr;
    Handler handler_;
    std::vector<std::shared_ptr<RecordedRequest>> requests_;
};

std::set<Probe> default_protocols() {
    return {Probe::QadIpv4, Probe::QadIpv6, Probe::Https};
}

// --- 1. Port of probes.rs::test_initial_probeplan ---

TEST(NetReportProbesTest, TestInitialProbeplan) {
    const auto relay_1 = parse_relay("https://relay1.example.test/");
    const auto relay_2 = parse_relay("https://relay2.example.test/");
    const std::vector<base::RelayUrl> relays = {relay_1, relay_2};

    const ProbePlan plan = ProbePlan::initial(relays, default_protocols());

    const ProbePlan expected_plan = ProbePlan::from_sets({
        ProbeSet(Probe::Https,
                 {
                     ProbeEntry{200, relay_1},
                     ProbeEntry{300, relay_1},
                     ProbeEntry{400, relay_1},
                 }),
        ProbeSet(Probe::Https,
                 {
                     ProbeEntry{200, relay_2},
                     ProbeEntry{300, relay_2},
                     ProbeEntry{400, relay_2},
                 }),
    });

    EXPECT_EQ(plan.to_string(), expected_plan.to_string());
    EXPECT_EQ(plan, expected_plan);
}

// --- 2. Port of probes.rs::test_initial_probeplan_some_protocols ---

TEST(NetReportProbesTest, TestInitialProbeplanSomeProtocols) {
    const auto relay_1 = parse_relay("https://relay1.example.test/");
    const auto relay_2 = parse_relay("https://relay2.example.test/");
    const std::vector<base::RelayUrl> relays = {relay_1, relay_2};

    const ProbePlan plan = ProbePlan::initial(relays, {Probe::Https});

    const ProbePlan expected_plan = ProbePlan::from_sets({
        ProbeSet(Probe::Https,
                 {
                     ProbeEntry{200, relay_1},
                     ProbeEntry{300, relay_1},
                     ProbeEntry{400, relay_1},
                 }),
        ProbeSet(Probe::Https,
                 {
                     ProbeEntry{200, relay_2},
                     ProbeEntry{300, relay_2},
                     ProbeEntry{400, relay_2},
                 }),
    });

    EXPECT_EQ(plan.to_string(), expected_plan.to_string());
    EXPECT_EQ(plan, expected_plan);

    // Without Probe::Https enabled, initial plan is empty.
    const ProbePlan no_https_plan = ProbePlan::initial(relays, {Probe::QadIpv4, Probe::QadIpv6});
    EXPECT_TRUE(no_https_plan.is_empty());

    // with_last_report falls back to initial when previous relay_latency is empty.
    Report empty_last;
    EXPECT_EQ(ProbePlan::with_last_report(relays, empty_last, {Probe::Https}), expected_plan);

    // with_last_report returns empty plan when previous relay_latency is non-empty.
    Report populated_last;
    populated_last.relay_latency.update_relay(relay_1, 25'000, Probe::Https);
    EXPECT_TRUE(
        ProbePlan::with_last_report(relays, populated_last, {Probe::Https}).is_empty());
}

// --- 3. Port of reportgen.rs::test_measure_https_latency ---

TEST(NetReportHttpsProbeTest, TestMeasureHttpsLatency) {
    io::MockEventLoop loop;
    MockHttpClient http(&loop);
    const auto relay = parse_relay("https://use1-1.relay.n0.iroh.link./");

    // 3a. Successful 200 OK with >8 KiB response body and exact latency measurement.
    http.set_handler([&](std::shared_ptr<RecordedRequest> rec) {
        EXPECT_EQ(rec->request.method, io::HttpMethod::kGet);
        EXPECT_EQ(rec->request.url, "https://use1-1.relay.n0.iroh.link./ping");
        io::HttpResponse resp;
        resp.status_code = 200;
        resp.body.assign(kMaxHttpsProbeBodyBytes * 2, static_cast<uint8_t>('x'));
        http.respond_after(rec, 42, std::move(resp));
    });

    std::optional<Result<HttpsProbeReport, HttpsProbeError>> probe_res;
    auto handle = measure_https_latency(
        &loop, &http, relay,
        [&](Result<HttpsProbeReport, HttpsProbeError> res) {
            probe_res = std::move(res);
        });

    loop.advance_ms(42);
    ASSERT_TRUE(probe_res.has_value());
    ASSERT_TRUE(probe_res->is_ok());
    EXPECT_EQ(probe_res->value().relay, relay);
    EXPECT_EQ(probe_res->value().latency_us, 42'000);

    // 3b. Non-2xx status fails with InvalidResponse.
    http.set_handler([&](std::shared_ptr<RecordedRequest> rec) {
        io::HttpResponse resp;
        resp.status_code = 503;
        http.respond_after(rec, 10, std::move(resp));
    });
    probe_res.reset();
    auto handle2 = measure_https_latency(
        &loop, &http, relay,
        [&](Result<HttpsProbeReport, HttpsProbeError> res) {
            probe_res = std::move(res);
        });
    loop.advance_ms(10);
    ASSERT_TRUE(probe_res.has_value());
    ASSERT_TRUE(probe_res->is_err());
    EXPECT_EQ(probe_res->error().kind, HttpsProbeErrorKind::InvalidResponse);
    EXPECT_EQ(probe_res->error().status_code, 503);

    // 3c. Transport error fails with HttpRequest.
    http.set_handler([&](std::shared_ptr<RecordedRequest> rec) {
        io::HttpResponse resp;
        resp.error = io::IoError::Make(io::IoErrorCode::kConnectFailed, "refused");
        http.respond_after(rec, 5, std::move(resp));
    });
    probe_res.reset();
    auto handle3 = measure_https_latency(
        &loop, &http, relay,
        [&](Result<HttpsProbeReport, HttpsProbeError> res) {
            probe_res = std::move(res);
        });
    loop.advance_ms(5);
    ASSERT_TRUE(probe_res.has_value());
    ASSERT_TRUE(probe_res->is_err());
    EXPECT_EQ(probe_res->error().kind, HttpsProbeErrorKind::HttpRequest);

    // 3d. Cancellation aborts in-flight HTTP request and suppresses callback.
    http.set_handler([&](std::shared_ptr<RecordedRequest> rec) {
        io::HttpResponse resp;
        resp.status_code = 200;
        http.respond_after(rec, 100, std::move(resp));
    });
    bool called_after_cancel = false;
    auto handle4 = measure_https_latency(
        &loop, &http, relay,
        [&](Result<HttpsProbeReport, HttpsProbeError>) {
            called_after_cancel = true;
        });
    handle4.cancel();
    EXPECT_TRUE(handle4.is_cancelled());
    EXPECT_TRUE(http.requests().back()->cancelled);
    loop.advance_ms(150);
    EXPECT_FALSE(called_after_cancel);
}

// --- 4. Port of net_report.rs::test_add_report_history_set_preferred_relay (all 7 subcases) ---

TEST(NetReportHistoryTest, TestAddReportHistorySetPreferredRelay) {
    auto make_report = [](std::initializer_list<std::pair<const char*, int64_t>> pairs) {
        Report r;
        for (const auto& [label, secs] : pairs) {
            EXPECT_EQ(label[0], 'd');
            const uint16_t id = static_cast<uint16_t>(std::stoi(label + 1));
            r.relay_latency.update_relay(numbered_relay(id), secs * 1'000'000, Probe::QadIpv4);
        }
        return r;
    };

    struct Step {
        int64_t after_secs = 0;
        Report r;
    };
    struct TestCase {
        const char* name = nullptr;
        std::vector<Step> steps;
        std::optional<base::RelayUrl> want_relay;
        size_t want_prev_len = 0;
    };

    std::vector<TestCase> cases = {
        {
            "first_reading",
            {
                {0, make_report({{"d1", 2}, {"d2", 3}})},
            },
            numbered_relay(1),
            1,
        },
        {
            "with_two",
            {
                {0, make_report({{"d1", 2}, {"d2", 3}})},
                {1, make_report({{"d1", 4}, {"d2", 3}})},
            },
            numbered_relay(1),  // t0's d1 of 2 is still best
            2,
        },
        {
            "but_now_d1_gone",
            {
                {0, make_report({{"d1", 2}, {"d2", 3}})},
                {1, make_report({{"d1", 4}, {"d2", 3}})},
                {2, make_report({{"d2", 3}})},
            },
            numbered_relay(2),  // only option
            3,
        },
        {
            "d1_is_back",
            {
                {0, make_report({{"d1", 2}, {"d2", 3}})},
                {1, make_report({{"d1", 4}, {"d2", 3}})},
                {2, make_report({{"d2", 3}})},
                {3, make_report({{"d1", 4}, {"d2", 3}})},
            },
            numbered_relay(1),  // t0's d1 of 2 is still best
            4,
        },
        {
            "things_clean_up",
            {
                {0, make_report({{"d1", 1}, {"d2", 2}})},
                {1, make_report({{"d1", 1}, {"d2", 2}})},
                {2, make_report({{"d1", 1}, {"d2", 2}})},
                {3, make_report({{"d1", 1}, {"d2", 2}})},
                {10 * 60, make_report({{"d3", 3}})},
            },
            numbered_relay(3),  // older entries (> 5 min) pruned
            1,
        },
        {
            "preferred_relay_hysteresis_no_switch",
            {
                {0, make_report({{"d1", 4}, {"d2", 5}})},
                {1, make_report({{"d1", 4}, {"d2", 3}})},
            },
            numbered_relay(1),  // d2 (3s) > 2/3 * d1 (4s), stay on d1
            2,
        },
        {
            "preferred_relay_hysteresis_do_switch",
            {
                {0, make_report({{"d1", 4}, {"d2", 5}})},
                {1, make_report({{"d1", 4}, {"d2", 1}})},
            },
            numbered_relay(2),  // d2 (1s) <= 2/3 * d1 (4s), switch to d2
            2,
        },
    };

    for (auto& tc : cases) {
        SCOPED_TRACE(tc.name);
        io::MockEventLoop loop;
        MockHttpClient http(&loop);
        NetReportClient client(&loop, &http, {});

        for (auto& step : tc.steps) {
            loop.advance_ms(step.after_secs * 1'000);
            client.add_report_history_and_set_preferred_relay(step.r);
        }

        const Report& last_report = tc.steps.back().r;
        EXPECT_EQ(client.history().prev_len(), tc.want_prev_len);
        EXPECT_EQ(last_report.preferred_relay, tc.want_relay);
    }
}

TEST(NetReportHistoryTest, ReportUpdateAndMappingInheritance) {
    const auto r1 = parse_relay("https://r1.example.test/");
    const auto r2 = parse_relay("https://r2.example.test/");
    const auto addr1 = base::SocketAddr::parse("198.51.100.1:40000").value();
    const auto addr2 = base::SocketAddr::parse("198.51.100.2:40001").value();
    const auto addr6 = base::SocketAddr::parse("[2001:db8::1]:40000").value();

    Report rep;
    EXPECT_FALSE(rep.has_udp());
    EXPECT_EQ(rep.mapping_varies_by_dest(), std::nullopt);

    rep.update(ProbeReport::qad_ipv4(QadProbeReport{r1, 20'000, addr1}));
    EXPECT_TRUE(rep.has_udp());
    EXPECT_TRUE(rep.udp_v4);
    EXPECT_EQ(rep.global_v4, addr1);
    EXPECT_EQ(rep.mapping_varies_by_dest_ipv4, std::nullopt);

    // Same address sets mapping_varies_by_dest_ipv4 = false.
    rep.update(ProbeReport::qad_ipv4(QadProbeReport{r2, 15'000, addr1}));
    EXPECT_EQ(rep.mapping_varies_by_dest_ipv4, std::optional<bool>(false));
    EXPECT_EQ(rep.mapping_varies_by_dest(), std::optional<bool>(false));

    // Different address sets mapping_varies_by_dest_ipv4 = true.
    rep.update(ProbeReport::qad_ipv4(QadProbeReport{r2, 12'000, addr2}));
    EXPECT_EQ(rep.mapping_varies_by_dest_ipv4, std::optional<bool>(true));
    EXPECT_EQ(rep.mapping_varies_by_dest(), std::optional<bool>(true));

    // IPv6 probe sets udp_v6 and global_v6.
    rep.update(ProbeReport::qad_ipv6(QadProbeReport{r1, 18'000, addr6}));
    EXPECT_TRUE(rep.udp_v6);
    EXPECT_EQ(rep.global_v6, addr6);

    // History inherits mapping_varies_by_dest flags when absent in next report.
    ReportHistory hist(0);
    hist.add_report_history_and_set_preferred_relay(rep, 0);

    Report next_rep;
    next_rep.update(ProbeReport::https(HttpsProbeReport{r1, 30'000}));
    hist.add_report_history_and_set_preferred_relay(next_rep, 1'000'000);
    EXPECT_EQ(next_rep.mapping_varies_by_dest_ipv4, std::optional<bool>(true));
}

// --- 5. Port of net_report.rs::relay_tls_server_names ---

TEST(NetReportTlsNameTest, RelayTlsServerNames) {
    struct Case {
        const char* url;
        const char* expected;
    };
    const Case cases[] = {
        {"https://relay.example.test", "relay.example.test"},
        {"https://192.0.2.10", "192.0.2.10"},
        {"https://[2001:db8::10]", "2001:db8::10"},
    };
    for (const auto& c : cases) {
        const auto relay = parse_relay(c.url);
        EXPECT_EQ(relay_tls_server_name(relay), std::optional<std::string>(c.expected));
    }

    // Default-constructed (empty) RelayUrl yields nullopt.
    EXPECT_EQ(relay_tls_server_name(base::RelayUrl{}), std::nullopt);
}

// --- 6. Port of net_report.rs::test_basic (5 consecutive rounds + watch_report) ---

TEST(NetReportClientTest, TestBasic) {
    io::MockEventLoop loop;
    const auto relay_fast = parse_relay("https://fast.relay.example.test/");
    const auto relay_slow = parse_relay("https://slow.relay.example.test/");

    MockHttpClient http(&loop);
    http.set_handler([&](std::shared_ptr<RecordedRequest> rec) {
        io::HttpResponse resp;
        resp.status_code = 200;
        const int64_t delay_ms = (rec->request.url == "https://fast.relay.example.test/ping")
                                     ? 15
                                     : 80;
        http.respond_after(rec, delay_ms, std::move(resp));
    });

    NetReportClient client(&loop, &http, {relay_slow, relay_fast});

    std::vector<Report> watched_reports;
    const auto watcher_id = client.watch_report([&](const Report& r) {
        watched_reports.push_back(r);
    });

    // 5 consecutive full HTTPS probe rounds.
    for (int i = 0; i < 5; ++i) {
        std::optional<Report> result;
        auto handle = client.get_report(/*is_major=*/true, [&](Report r) {
            result = std::move(r);
        });
        // Probe starts at 200ms, slowest relay replies at +80ms => finishes at +280ms.
        loop.advance_ms(300);
        ASSERT_TRUE(result.has_value()) << "Round " << i << " did not finish";
        EXPECT_FALSE(result->relay_latency.is_empty());
        ASSERT_FALSE(result->relay_latency.entries().empty());
        EXPECT_EQ(result->relay_latency.get(relay_fast), std::optional<int64_t>(15'000));
        EXPECT_EQ(result->relay_latency.get(relay_slow), std::optional<int64_t>(80'000));
        EXPECT_EQ(result->preferred_relay, std::optional<base::RelayUrl>(relay_fast));
        handle.cancel();
        // Advance time slightly between rounds so timestamps are distinct in history.
        loop.advance_ms(1'000);
    }

    EXPECT_EQ(watched_reports.size(), 5u);
    EXPECT_EQ(client.history().prev_len(), 5u);
    ASSERT_TRUE(client.last_report().has_value());
    EXPECT_EQ(client.last_report()->preferred_relay, std::optional<base::RelayUrl>(relay_fast));

    // Unwatching stops further notifications.
    client.unwatch_report(watcher_id);
    std::optional<Report> extra_report;
    (void)client.get_report(/*is_major=*/true, [&](Report r) { extra_report = std::move(r); });
    loop.advance_ms(300);
    ASSERT_TRUE(extra_report.has_value());
    EXPECT_EQ(watched_reports.size(), 5u);
}

// --- 7. Staggered retries & first-success cancellation within each ProbeSet ---

TEST(NetReportReportGenTest, StaggeredRetryAndFirstSuccessCancelsRemaining) {
    io::MockEventLoop loop;
    const auto relay_a = parse_relay("https://a.relay.example.test/");
    const auto relay_b = parse_relay("https://b.relay.example.test/");
    int b_attempt = 0;

    MockHttpClient http(&loop);
    http.set_handler([&](std::shared_ptr<RecordedRequest> rec) {
        if (rec->request.url == "https://a.relay.example.test/ping") {
            // Attempt 0 succeeds quickly at 200ms + 25ms = 225ms.
            io::HttpResponse resp;
            resp.status_code = 200;
            http.respond_after(rec, 25, std::move(resp));
            return;
        }
        if (rec->request.url == "https://b.relay.example.test/ping") {
            const int cur = b_attempt++;
            if (cur == 0) {
                // Attempt 0 (at 200ms) fails with HTTP 503 after 30ms.
                io::HttpResponse resp;
                resp.status_code = 503;
                http.respond_after(rec, 30, std::move(resp));
            } else if (cur == 1) {
                // Attempt 1 (at 300ms) is slow (500ms) so attempt 2 starts at 400ms.
                io::HttpResponse resp;
                resp.status_code = 200;
                http.respond_after(rec, 500, std::move(resp));
            } else {
                // Attempt 2 (at 400ms) wins rapidly in 10ms (at 410ms), cancelling attempt 1!
                io::HttpResponse resp;
                resp.status_code = 200;
                http.respond_after(rec, 10, std::move(resp));
            }
        }
    });

    NetReportClient client(&loop, &http, {relay_a, relay_b});
    std::optional<Report> result;
    (void)client.get_report(/*is_major=*/true, [&](Report r) { result = std::move(r); });

    // Advance to 415ms — should already be complete, long before 3000ms timeout.
    loop.advance_ms(415);
    ASSERT_TRUE(result.has_value());

    // Relay A succeeded on attempt 0 => attempts 1 and 2 were cancelled before firing.
    EXPECT_EQ(http.count_for_url("https://a.relay.example.test/ping"), 1u);
    // Relay B tried 3 times, and slow attempt 1 was cancelled when attempt 2 won.
    EXPECT_EQ(http.count_for_url("https://b.relay.example.test/ping"), 3u);
    EXPECT_EQ(http.cancelled_count_for_url("https://b.relay.example.test/ping"), 1u);

    EXPECT_EQ(result->relay_latency.get(relay_a), std::optional<int64_t>(25'000));
    EXPECT_EQ(result->relay_latency.get(relay_b), std::optional<int64_t>(10'000));
    EXPECT_EQ(result->preferred_relay, std::optional<base::RelayUrl>(relay_b));

    // All internal timers (including 3s probes_timer and 5s overall_timer) must be cleaned up.
    loop.advance_ms(10'000);
    EXPECT_EQ(http.count_for_url("https://a.relay.example.test/ping"), 1u);
}

// --- 8. Probes timeout (3s) returns partial report and cancels hung requests ---

TEST(NetReportReportGenTest, ProbesTimeoutCancelsHungRequestsAndReturnsPartial) {
    io::MockEventLoop loop;
    const auto relay_ok = parse_relay("https://ok.relay.example.test/");
    const auto relay_hung = parse_relay("https://hung.relay.example.test/");

    MockHttpClient http(&loop);
    http.set_handler([&](std::shared_ptr<RecordedRequest> rec) {
        if (rec->request.url == "https://ok.relay.example.test/ping") {
            io::HttpResponse resp;
            resp.status_code = 200;
            http.respond_after(rec, 20, std::move(resp));
        }
        // relay_hung never replies.
    });

    NetReportClient client(&loop, &http, {relay_ok, relay_hung});
    std::optional<Report> result;
    (void)client.get_report(/*is_major=*/true, [&](Report r) { result = std::move(r); });

    // Before 3000ms probes timeout, report is still waiting on relay_hung.
    loop.advance_ms(2'999);
    EXPECT_FALSE(result.has_value());
    EXPECT_EQ(http.count_for_url("https://hung.relay.example.test/ping"), 3u);
    EXPECT_EQ(http.cancelled_count_for_url("https://hung.relay.example.test/ping"), 0u);

    // At 3000ms, probes_timeout fires, cancels all 3 hung requests, and delivers partial report.
    loop.advance_ms(1);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(http.cancelled_count_for_url("https://hung.relay.example.test/ping"), 3u);
    EXPECT_EQ(result->relay_latency.get(relay_ok), std::optional<int64_t>(20'000));
    EXPECT_EQ(result->relay_latency.get(relay_hung), std::nullopt);
    EXPECT_EQ(result->preferred_relay, std::optional<base::RelayUrl>(relay_ok));
}

// --- 9. Incremental report behavior and automatic 5-minute full refresh ---

TEST(NetReportClientTest, IncrementalAndFiveMinuteFullRefresh) {
    io::MockEventLoop loop;
    const auto relay = parse_relay("https://euc1-1.relay.n0.iroh.link./");

    MockHttpClient http(&loop);
    http.set_handler([&](std::shared_ptr<RecordedRequest> rec) {
        io::HttpResponse resp;
        resp.status_code = 200;
        http.respond_after(rec, 12, std::move(resp));
    });

    NetReportClient client(&loop, &http, {relay});

    // First call (is_major = false): next_full starts true => runs ProbePlan::initial.
    std::optional<Report> r0;
    (void)client.get_report(false, [&](Report r) { r0 = std::move(r); });
    loop.advance_ms(250);
    ASSERT_TRUE(r0.has_value());
    EXPECT_EQ(r0->preferred_relay, std::optional<base::RelayUrl>(relay));
    EXPECT_EQ(http.requests().size(), 1u);

    // Immediate incremental call (within 5 min): with_last_report yields empty plan => 0 probes.
    loop.advance_ms(1'000);
    std::optional<Report> r1;
    (void)client.get_report(false, [&](Report r) { r1 = std::move(r); });
    loop.drain_ready();
    ASSERT_TRUE(r1.has_value());
    EXPECT_EQ(http.requests().size(), 1u);

    // Advance past 5-minute FULL_REPORT_INTERVAL => automatically forces full probe scan.
    loop.advance_ms(kFullReportIntervalMs + 1'000);
    std::optional<Report> r2;
    (void)client.get_report(false, [&](Report r) { r2 = std::move(r); });
    loop.advance_ms(250);
    ASSERT_TRUE(r2.has_value());
    EXPECT_EQ(r2->preferred_relay, std::optional<base::RelayUrl>(relay));
    EXPECT_EQ(http.requests().size(), 2u);
}

// --- 10. Cancel, destruction mid-flight, re-entrant unwatch, and defaults ---

TEST(NetReportClientTest, CancelAndDestroyMidFlightAndReentrantWatch) {
    io::MockEventLoop loop;
    const auto relay = parse_relay("https://aps1-1.relay.n0.iroh.link./");
    MockHttpClient http(&loop);
    http.set_handler([&](std::shared_ptr<RecordedRequest> rec) {
        io::HttpResponse resp;
        resp.status_code = 200;
        http.respond_after(rec, 50, std::move(resp));
    });

    // 10a. Cancel mid-flight suppresses callbacks and cancels in-flight HTTP request.
    {
        NetReportClient client(&loop, &http, {relay});
        bool cb_called = false;
        bool watch_called = false;
        (void)client.watch_report([&](const Report&) { watch_called = true; });
        auto handle = client.get_report(true, [&](Report) { cb_called = true; });

        loop.advance_ms(210);  // Attempt 0 sent at 200ms, response pending at 250ms.
        EXPECT_EQ(http.requests().size(), 1u);
        handle.cancel();
        EXPECT_TRUE(handle.is_cancelled());
        EXPECT_TRUE(http.requests().back()->cancelled);

        loop.advance_ms(1'000);
        EXPECT_FALSE(cb_called);
        EXPECT_FALSE(watch_called);
    }

    // 10b. Destroying NetReportClient mid-flight cancels requests and never UAFs.
    bool destroyed_cb_called = false;
    {
        auto client = std::make_unique<NetReportClient>(&loop, &http, std::vector{relay});
        (void)client->get_report(true, [&](Report) { destroyed_cb_called = true; });
        loop.advance_ms(210);
        client.reset();
    }
    EXPECT_TRUE(http.requests().back()->cancelled);
    loop.advance_ms(5'000);
    EXPECT_FALSE(destroyed_cb_called);

    // 10c. Re-entrant unwatch inside watcher callback is safe.
    {
        NetReportClient client(&loop, &http, {relay});
        NetReportClient::WatcherId id1 = 0;
        NetReportClient::WatcherId id2 = 0;
        int count1 = 0;
        int count2 = 0;
        id1 = client.watch_report([&](const Report&) {
            ++count1;
            client.unwatch_report(id2);
        });
        id2 = client.watch_report([&](const Report&) { ++count2; });
        (void)id1;

        std::optional<Report> out;
        (void)client.get_report(true, [&](Report r) { out = std::move(r); });
        loop.advance_ms(300);
        ASSERT_TRUE(out.has_value());
        EXPECT_EQ(count1, 1);
        EXPECT_EQ(count2, 0);
    }

    // 10d. with_default_relays populates official n0 relays; minimal config skips HTTPS.
    auto default_client = NetReportClient::with_default_relays(&loop, &http);
    EXPECT_FALSE(default_client.relays().empty());
    EXPECT_EQ(default_client.protocols(), std::set<Probe>{Probe::Https});

    auto minimal_client =
        NetReportClient(&loop, &http, {relay}, NetReportConfig::minimal());
    EXPECT_TRUE(minimal_client.protocols().empty());
    const size_t reqs_before = http.requests().size();
    std::optional<Report> min_out;
    (void)minimal_client.get_report(true, [&](Report r) { min_out = std::move(r); });
    loop.drain_ready();
    ASSERT_TRUE(min_out.has_value());
    EXPECT_TRUE(min_out->relay_latency.is_empty());
    EXPECT_EQ(http.requests().size(), reqs_before);
}

// --- 11. Security regression tests (RELAY-1, NET-4) ---

TEST(NetReportHttpsProbeTest, EnforcesMaxResponseBytesAndRejectsUnsafeUrls) {
    io::MockEventLoop loop;
    MockHttpClient http(&loop);
    const auto relay = parse_relay("https://use1-1.relay.n0.iroh.link./");

    http.set_handler([&](std::shared_ptr<RecordedRequest> rec) {
        EXPECT_EQ(rec->request.max_response_bytes, kMaxHttpsProbeBodyBytes);
        io::HttpResponse resp;
        resp.status_code = 200;
        http.respond_after(rec, 10, std::move(resp));
    });

    std::optional<Result<HttpsProbeReport, HttpsProbeError>> ok_res;
    (void)measure_https_latency(
        &loop, &http, relay,
        [&](Result<HttpsProbeReport, HttpsProbeError> r) { ok_res = std::move(r); });
    loop.advance_ms(10);
    ASSERT_TRUE(ok_res.has_value());
    ASSERT_TRUE(ok_res->is_ok());
    ASSERT_EQ(http.requests().size(), 1u);
    EXPECT_EQ(http.requests().back()->request.max_response_bytes, kMaxHttpsProbeBodyBytes);

    // Non-HTTP(S) schemes and empty RelayUrl must fail with InvalidUrl and issue 0 HTTP requests.
    const size_t reqs_before = http.requests().size();
    for (std::string_view bad : {
             "ws://relay.example.test/",
             "wss://relay.example.test/",
             "ftp://relay.example.test/",
         }) {
        auto parsed = base::RelayUrl::parse(bad);
        if (parsed.is_err()) continue;
        std::optional<Result<HttpsProbeReport, HttpsProbeError>> err_res;
        (void)measure_https_latency(
            &loop, &http, parsed.value(),
            [&](Result<HttpsProbeReport, HttpsProbeError> r) { err_res = std::move(r); });
        loop.drain_ready();
        ASSERT_TRUE(err_res.has_value()) << bad;
        ASSERT_TRUE(err_res->is_err()) << bad;
        EXPECT_EQ(err_res->error().kind, HttpsProbeErrorKind::InvalidUrl) << bad;
    }

    std::optional<Result<HttpsProbeReport, HttpsProbeError>> empty_res;
    (void)measure_https_latency(
        &loop, &http, base::RelayUrl{},
        [&](Result<HttpsProbeReport, HttpsProbeError> r) { empty_res = std::move(r); });
    loop.drain_ready();
    ASSERT_TRUE(empty_res.has_value());
    ASSERT_TRUE(empty_res->is_err());
    EXPECT_EQ(empty_res->error().kind, HttpsProbeErrorKind::InvalidUrl);
    EXPECT_EQ(http.requests().size(), reqs_before);
}

TEST(NetReportClientTest, IncrementalEmptyPlanPreservesLastReportAndMoveAssignStopsOld) {
    io::MockEventLoop loop;
    const auto relay_a = parse_relay("https://a.preserve.example.test/");
    MockHttpClient http(&loop);
    http.set_handler([&](std::shared_ptr<RecordedRequest> rec) {
        io::HttpResponse resp;
        resp.status_code = 200;
        http.respond_after(rec, 15, std::move(resp));
    });

    NetReportClient client(&loop, &http, {relay_a});
    std::optional<Report> r0;
    (void)client.get_report(false, [&](Report r) { r0 = std::move(r); });
    loop.advance_ms(250);
    ASSERT_TRUE(r0.has_value());
    EXPECT_EQ(r0->preferred_relay, std::optional<base::RelayUrl>(relay_a));

    // Incremental call returns copy of last report without wiping preferred_relay.
    loop.advance_ms(1'000);
    std::optional<Report> r1;
    (void)client.get_report(false, [&](Report r) { r1 = std::move(r); });
    loop.drain_ready();
    ASSERT_TRUE(r1.has_value());
    EXPECT_EQ(r1->preferred_relay, std::optional<base::RelayUrl>(relay_a));
    EXPECT_EQ(r1->relay_latency.get(relay_a), std::optional<int64_t>(15'000));
    ASSERT_TRUE(client.last_report().has_value());
    EXPECT_EQ(client.last_report()->preferred_relay, std::optional<base::RelayUrl>(relay_a));

    // Move-assignment stops the old client's in-flight run.
    bool old_cb_called = false;
    bool old_watch_called = false;
    (void)client.watch_report([&](const Report&) { old_watch_called = true; });
    (void)client.get_report(true, [&](Report) { old_cb_called = true; });
    NetReportClient replacement(&loop, &http, {});
    client = std::move(replacement);
    loop.advance_ms(500);
    EXPECT_FALSE(old_cb_called);
    EXPECT_FALSE(old_watch_called);
}

TEST(NetReportClientTest, SetRelaysSettlesPendingAndSelectivelyPrunesHistory) {
    io::MockEventLoop loop;
    const auto relay_keep = parse_relay("https://keep.relay.example.test/");
    const auto relay_drop = parse_relay("https://drop.relay.example.test/");
    const auto relay_new = parse_relay("https://new.relay.example.test/");
    MockHttpClient http(&loop);
    bool hang_requests = false;
    http.set_handler([&](std::shared_ptr<RecordedRequest> rec) {
        if (hang_requests) return;
        io::HttpResponse resp;
        resp.status_code = 200;
        const int64_t d = (rec->request.url.find("drop") != std::string::npos) ? 10 : 20;
        http.respond_after(rec, d, std::move(resp));
    });

    NetReportClient client(&loop, &http, {relay_keep, relay_drop});
    std::optional<Report> initial;
    (void)client.get_report(true, [&](Report r) { initial = std::move(r); });
    loop.advance_ms(300);
    ASSERT_TRUE(initial.has_value());
    EXPECT_EQ(initial->preferred_relay, std::optional<base::RelayUrl>(relay_drop));

    // Remove relay_drop while keeping relay_keep: surviving relay history preserved,
    // removed relay pruned and preferred_relay cleared.
    client.set_relays({relay_keep, relay_new});
    ASSERT_TRUE(client.last_report().has_value());
    EXPECT_EQ(client.last_report()->relay_latency.get(relay_keep), std::optional<int64_t>(20'000));
    EXPECT_FALSE(client.last_report()->relay_latency.get(relay_drop).has_value());
    EXPECT_FALSE(client.last_report()->preferred_relay.has_value());

    // Start a hanging report, then call set_relays(): pending callback must settle without
    // updating watchers or history.
    hang_requests = true;
    int watch_calls = 0;
    (void)client.watch_report([&](const Report&) { ++watch_calls; });
    std::optional<Report> settled;
    (void)client.get_report(true, [&](Report r) { settled = std::move(r); });
    loop.advance_ms(250);
    EXPECT_FALSE(settled.has_value());
    client.set_relays({relay_keep});
    loop.drain_ready();
    EXPECT_TRUE(settled.has_value());
    EXPECT_EQ(watch_calls, 0);
}

TEST(NetReportHistoryTest, CapsPrevPrunesFutureAndUsesExactTwoThirdsHysteresis) {
    ReportHistory hist(0);
    const auto r1 = parse_relay("https://r1.hist.example.test/");
    const auto r2 = parse_relay("https://r2.hist.example.test/");

    // Future-dated report is pruned when adding an earlier timestamp report.
    Report future;
    future.relay_latency.update_relay(r2, 1'000, Probe::Https);
    hist.add_report_history_and_set_preferred_relay(future, 100'000'000);
    EXPECT_EQ(hist.prev_len(), 1u);

    Report cur;
    cur.relay_latency.update_relay(r1, 50'000, Probe::Https);
    hist.add_report_history_and_set_preferred_relay(cur, 1'000);
    EXPECT_EQ(cur.preferred_relay, std::optional<base::RelayUrl>(r1));

    // Hysteresis with exact 2/3 floor on QAD/lowest latency across probes.
    Report next;
    next.relay_latency.update_relay(r1, 90'000, Probe::Https);
    next.relay_latency.update_relay(r1, 30'000, Probe::QadIpv4);  // best for r1 is 30ms
    next.relay_latency.update_relay(r2, 25'000, Probe::Https);    // > floor(30ms * 2 / 3) = 20ms
    hist.add_report_history_and_set_preferred_relay(next, 2'000);
    EXPECT_EQ(next.preferred_relay, std::optional<base::RelayUrl>(r1));

    // Cap prev_ at kMaxReportHistoryEntries.
    for (size_t i = 0; i < kMaxReportHistoryEntries + 20; ++i) {
        Report r;
        r.relay_latency.update_relay(r1, 10'000, Probe::Https);
        hist.add_report_history_and_set_preferred_relay(r, static_cast<int64_t>(10'000 + i));
    }
    EXPECT_LE(hist.prev_len(), kMaxReportHistoryEntries);
}

}  // namespace
}  // namespace iroh::net::net_report
