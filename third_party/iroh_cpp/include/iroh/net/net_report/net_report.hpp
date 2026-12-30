#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "iroh/base/relay_url.hpp"
#include "iroh/base/result.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/io/http_client.hpp"
#include "iroh/net/net_report/probes.hpp"
#include "iroh/net/net_report/report.hpp"

namespace iroh::net::net_report {

/// Extracts the TLS SNI / server name from a relay URL (unbracketed for IPv6 literals),
/// matching `iroh::net_report::relay_tls_server_name`.
[[nodiscard]] std::optional<std::string> relay_tls_server_name(const base::RelayUrl& relay);

enum class HttpsProbeErrorKind {
    InvalidUrl,
    HttpRequest,
    InvalidResponse,
    Cancelled,
};

struct HttpsProbeError {
    HttpsProbeErrorKind kind = HttpsProbeErrorKind::HttpRequest;
    std::string message;
    int status_code = 0;

    bool operator==(const HttpsProbeError& other) const = default;
};

/// Maximum number of historical reports retained in `ReportHistory::prev_`.
inline constexpr size_t kMaxReportHistoryEntries = 64;

/// Executes a single HTTPS `GET <relay>/ping` latency probe via `io::HttpClient`.
///
/// Measures latency via `loop->now_monotonic_us()`, accepts 2xx responses whose body
/// fits within `kMaxHttpsProbeBodyBytes` (8 KiB; oversized responses fail closed with
/// an HTTP error), and rejects non-2xx responses with `HttpsProbeErrorKind::InvalidResponse`.
///
/// Dropping the returned `io::RequestHandle` does NOT cancel the probe; call
/// `cancel()` explicitly to abort and suppress the callback.
[[nodiscard]] io::RequestHandle measure_https_latency(
    io::EventLoop* loop,
    io::HttpClient* http_client,
    const base::RelayUrl& relay,
    std::function<void(Result<HttpsProbeReport, HttpsProbeError>)> callback,
    int64_t timeout_ms = kProbesTimeoutMs);

/// Tracks recent network reports (up to 5 minutes) and computes preferred relay
/// selection with 2/3 latency hysteresis (`iroh::net_report::Reports`).
class ReportHistory {
public:
    explicit ReportHistory(int64_t initial_now_us = 0)
        : last_full_us_(initial_now_us) {}

    /// Adds `report` to history at timestamp `now_us`, prunes entries older than
    /// `kReportHistoryMaxAgeMs` (5 min), and sets `report.preferred_relay` using
    /// the best recent latency over currently-reachable relays with 2/3 hysteresis.
    void add_report_history_and_set_preferred_relay(Report& report, int64_t now_us);

    [[nodiscard]] bool should_do_full(bool is_major, int64_t now_us) const noexcept;
    void begin_full_report(int64_t now_us) noexcept;
    void prune_removed_relays(const std::set<base::RelayUrl>& allowed);

    [[nodiscard]] size_t prev_len() const noexcept { return prev_.size(); }
    [[nodiscard]] const std::optional<Report>& last() const noexcept { return last_; }
    [[nodiscard]] bool next_full() const noexcept { return next_full_; }
    void set_next_full(bool value) noexcept { next_full_ = value; }
    [[nodiscard]] int64_t last_full_us() const noexcept { return last_full_us_; }

private:
    bool next_full_ = true;
    std::map<int64_t, Report> prev_;
    std::optional<Report> last_;
    int64_t last_full_us_ = 0;
};

/// Cancellable handle for an in-flight `ReportGen` or `NetReportClient::get_report()` run.
///
/// Dropping a `ReportHandle` does NOT cancel the in-flight report; call `cancel()`
/// explicitly to abort all pending probe timers and HTTP requests and suppress
/// completion callbacks.
class ReportHandle {
public:
    struct Control {
        bool cancelled = false;
        std::function<void()> on_cancel;
    };

    ReportHandle() = default;
    explicit ReportHandle(std::shared_ptr<Control> control)
        : control_(std::move(control)) {}

    void cancel();
    [[nodiscard]] bool is_cancelled() const noexcept;

private:
    std::shared_ptr<Control> control_;
};

/// Executes a `ProbePlan` asynchronously on `io::EventLoop` + `io::HttpClient`.
///
/// For each `ProbeSet`, schedules staggered attempts at their configured delays.
/// The first successful attempt in a `ProbeSet` cancels all remaining pending timers
/// and in-flight HTTP requests in that `ProbeSet`. Enforces both `probes_timeout_ms`
/// (default 3s) and `overall_timeout_ms` (default 5s), finishing early as soon as
/// every `ProbeSet` completes.
class ReportGen {
public:
    [[nodiscard]] static ReportHandle run(
        io::EventLoop* loop,
        io::HttpClient* http_client,
        const ProbePlan& plan,
        std::function<void(Report)> on_complete,
        int64_t probes_timeout_ms = kProbesTimeoutMs,
        int64_t overall_timeout_ms = kOverallReportTimeoutMs);
};

/// Cooperative single-threaded `net_report` client supporting HTTPS `/ping` probing,
/// 5-minute report history with 2/3 preferred-relay hysteresis, and report watchers.
class NetReportClient {
public:
    using WatcherId = uint64_t;
    using ReportCallback = std::function<void(Report)>;
    using WatchCallback = std::function<void(const Report&)>;

    NetReportClient(io::EventLoop* loop,
                    io::HttpClient* http_client,
                    std::vector<base::RelayUrl> relays,
                    NetReportConfig config = {});

    /// Constructs a `NetReportClient` configured with `iroh::net::defaults::default_relay_urls()`.
    [[nodiscard]] static NetReportClient with_default_relays(
        io::EventLoop* loop,
        io::HttpClient* http_client,
        NetReportConfig config = {});

    ~NetReportClient();

    NetReportClient(const NetReportClient&) = delete;
    NetReportClient& operator=(const NetReportClient&) = delete;
    NetReportClient(NetReportClient&&) noexcept = default;
    NetReportClient& operator=(NetReportClient&& other) noexcept;

    /// Generates a network report asynchronously, updates history & preferred relay,
    /// notifies all `watch_report` subscribers, and invokes `on_complete`.
    ///
    /// When `is_major` is true (or on the first run / after 5 minutes), forces a full
    /// `ProbePlan::initial` scan across all configured relays.
    ReportHandle get_report(bool is_major, ReportCallback on_complete);
    ReportHandle get_report(ReportCallback on_complete) {
        return get_report(false, std::move(on_complete));
    }

    /// Registers a subscriber notified whenever a report finishes.
    WatcherId watch_report(WatchCallback callback);

    /// Unregisters a previously registered watcher (safe to call from inside a callback).
    void unwatch_report(WatcherId id);

    /// Replaces the relay list and marks the next report as a full scan.
    void set_relays(std::vector<base::RelayUrl> relays);

    [[nodiscard]] const std::vector<base::RelayUrl>& relays() const noexcept;
    [[nodiscard]] const NetReportConfig& config() const noexcept;
    [[nodiscard]] std::set<Probe> protocols() const;
    [[nodiscard]] const std::optional<Report>& last_report() const noexcept;

    [[nodiscard]] ReportHistory& history() noexcept;
    [[nodiscard]] const ReportHistory& history() const noexcept;

    /// Directly records `report` into history at `loop->now_monotonic_us()` and updates
    /// `report.preferred_relay` (useful for testing and external probe integration).
    void add_report_history_and_set_preferred_relay(Report& report);

    /// Cancels all in-flight report runs and suppresses future callbacks.
    void stop();

private:
    struct State;
    std::shared_ptr<State> state_;
};

}  // namespace iroh::net::net_report
