#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <variant>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/net/net_report/probes.hpp"

namespace iroh::net::net_report {

// Timeouts matching `iroh/src/net_report/defaults.rs` and `iroh/src/defaults.rs`.

/// Maximum time, in seconds, net_report spends gathering a single report (`TIMEOUT`).
inline constexpr int64_t kTimeoutSeconds = 5;

/// Maximum time, in ms, net_report spends gathering a single report (`OVERALL_REPORT_TIMEOUT`).
inline constexpr int64_t kOverallReportTimeoutMs = kTimeoutSeconds * 1'000;

/// Maximum time, in ms, we wait for all probes (`PROBES_TIMEOUT`).
inline constexpr int64_t kProbesTimeoutMs = 3'000;

/// Captive portal probe delay (`CAPTIVE_PORTAL_DELAY`, deferred in WASM/relay-only mode).
inline constexpr int64_t kCaptivePortalDelayMs = 200;

/// Captive portal probe timeout (`CAPTIVE_PORTAL_TIMEOUT`, deferred in WASM/relay-only mode).
inline constexpr int64_t kCaptivePortalTimeoutMs = 2'000;

/// DNS lookup timeout in net_report (`DNS_TIMEOUT`).
inline constexpr int64_t kDnsTimeoutMs = 3'000;

/// Outer caller timeout for net_report (`iroh/src/defaults.rs::timeouts::NET_REPORT_TIMEOUT`).
inline constexpr int64_t kNetReportTimeoutMs = 10'000;

/// Interval after which a full (non-incremental) report is forced (`FULL_REPORT_INTERVAL`, 5 min).
inline constexpr int64_t kFullReportIntervalMs = 5 * 60 * 1'000;

/// Maximum age of historical reports retained for preferred-relay selection (5 min).
inline constexpr int64_t kReportHistoryMaxAgeMs = 5 * 60 * 1'000;

/// Maximum response body bytes accepted on an HTTPS `/ping` probe (8 KiB, fail-closed limit).
inline constexpr size_t kMaxHttpsProbeBodyBytes = 8 * 1024;

/// Target number of relay endpoints probed (`ENOUGH_ENDPOINTS`).
inline constexpr size_t kEnoughEndpoints = 3;

/// Result of a single HTTPS `/ping` probe.
struct HttpsProbeReport {
    base::RelayUrl relay;
    int64_t latency_us = 0;

    bool operator==(const HttpsProbeReport& other) const = default;
};

/// Result of a single QUIC Address Discovery (QAD) probe.
struct QadProbeReport {
    base::RelayUrl relay;
    int64_t latency_us = 0;
    base::SocketAddr addr;

    bool operator==(const QadProbeReport& other) const = default;
};

/// Tagged result of a single probe execution (`reportgen::ProbeReport`).
class ProbeReport {
public:
    [[nodiscard]] static ProbeReport https(HttpsProbeReport report) {
        return ProbeReport(Probe::Https, std::move(report));
    }
    [[nodiscard]] static ProbeReport qad_ipv4(QadProbeReport report) {
        return ProbeReport(Probe::QadIpv4, std::move(report));
    }
    [[nodiscard]] static ProbeReport qad_ipv6(QadProbeReport report) {
        return ProbeReport(Probe::QadIpv6, std::move(report));
    }

    [[nodiscard]] Probe probe() const noexcept { return probe_; }
    [[nodiscard]] bool is_udp() const noexcept {
        return probe_ == Probe::QadIpv4 || probe_ == Probe::QadIpv6;
    }

    [[nodiscard]] const HttpsProbeReport& as_https() const {
        return std::get<HttpsProbeReport>(data_);
    }
    [[nodiscard]] const QadProbeReport& as_qad() const {
        return std::get<QadProbeReport>(data_);
    }

    bool operator==(const ProbeReport& other) const = default;

private:
    ProbeReport(Probe probe, HttpsProbeReport data)
        : probe_(probe), data_(std::move(data)) {}
    ProbeReport(Probe probe, QadProbeReport data)
        : probe_(probe), data_(std::move(data)) {}

    Probe probe_ = Probe::Https;
    std::variant<HttpsProbeReport, QadProbeReport> data_;
};

/// One entry yielded by `RelayLatencies::entries()`.
struct RelayLatencyEntry {
    Probe probe = Probe::Https;
    base::RelayUrl url;
    int64_t latency_us = 0;

    bool operator==(const RelayLatencyEntry& other) const = default;
};

/// Latencies per relay endpoint, partitioned by probe protocol (`iroh::net_report::RelayLatencies`).
class RelayLatencies {
public:
    /// Records `latency_us` for `url` under `probe`, keeping the minimum observed latency.
    void update_relay(const base::RelayUrl& url, int64_t latency_us, Probe probe);

    /// Merges all entries from `other` via `update_relay`.
    void merge(const RelayLatencies& other);

    /// Removes all entries whose relay URL is not present in `allowed`.
    void retain_relays(const std::set<base::RelayUrl>& allowed);

    /// Returns the lowest latency across all probe protocols for `url`, if present.
    [[nodiscard]] std::optional<int64_t> get(const base::RelayUrl& url) const;

    [[nodiscard]] bool is_empty() const noexcept {
        return https_.empty() && ipv4_.empty() && ipv6_.empty();
    }

    [[nodiscard]] size_t size() const noexcept {
        return https_.size() + ipv4_.size() + ipv6_.size();
    }

    /// Returns all entries ordered `Https` -> `QadIpv4` -> `QadIpv6`, sorted by `RelayUrl`
    /// within each probe type (matching Rust's `RelayLatencies::iter()`).
    [[nodiscard]] std::vector<RelayLatencyEntry> entries() const;

    [[nodiscard]] const std::map<base::RelayUrl, int64_t>& https() const noexcept {
        return https_;
    }
    [[nodiscard]] const std::map<base::RelayUrl, int64_t>& ipv4() const noexcept {
        return ipv4_;
    }
    [[nodiscard]] const std::map<base::RelayUrl, int64_t>& ipv6() const noexcept {
        return ipv6_;
    }

    bool operator==(const RelayLatencies& other) const = default;

private:
    std::map<base::RelayUrl, int64_t> https_;
    std::map<base::RelayUrl, int64_t> ipv4_;
    std::map<base::RelayUrl, int64_t> ipv6_;
};

/// Network diagnostics report (`iroh::net_report::Report`).
struct Report {
    bool udp_v4 = false;
    bool udp_v6 = false;
    std::optional<bool> mapping_varies_by_dest_ipv4;
    std::optional<bool> mapping_varies_by_dest_ipv6;
    std::optional<base::RelayUrl> preferred_relay;
    RelayLatencies relay_latency;
    std::optional<base::SocketAddr> global_v4;
    std::optional<base::SocketAddr> global_v6;
    std::optional<bool> captive_portal;

    [[nodiscard]] bool has_udp() const noexcept { return udp_v4 || udp_v6; }
    [[nodiscard]] std::optional<bool> mapping_varies_by_dest() const noexcept;

    /// Incorporates `probe_report` into this report.
    void update(const ProbeReport& probe_report);

    bool operator==(const Report& other) const = default;
};

/// Configuration controlling which probes are enabled (`iroh::net_report::NetReportConfig`).
struct NetReportConfig {
    /// Run HTTPS `/ping` latency probes against relay servers.
    bool https_probes = true;
    /// Check for captive portals (deferred in WASM / relay-only mode).
    bool captive_portal_check = false;

    [[nodiscard]] static NetReportConfig minimal() noexcept {
        return NetReportConfig{false, false};
    }

    /// Converts enabled probe options into the active `Probe` set.
    [[nodiscard]] std::set<Probe> as_protocols() const;

    bool operator==(const NetReportConfig& other) const = default;
};

}  // namespace iroh::net::net_report
