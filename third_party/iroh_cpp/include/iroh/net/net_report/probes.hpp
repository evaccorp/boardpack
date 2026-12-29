#pragma once

#include <compare>
#include <cstdint>
#include <ostream>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/relay_url.hpp"

namespace iroh::net::net_report {

struct Report;

/// The retransmit interval between staggered probe attempts (100 ms).
inline constexpr int64_t kDefaultInitialRetransmitMs = 100;

/// The initial delay before starting HTTPS probes (200 ms).
inline constexpr int64_t kHttpsProbeOffsetMs = 200;

/// Number of staggered HTTPS probe attempts per relay in an initial ProbePlan.
inline constexpr uint32_t kHttpsProbeAttempts = 3;

/// Relative path appended to a relay URL for HTTPS latency probes ("ping").
inline constexpr std::string_view kRelayProbeRelativePath = "ping";

/// The protocol used to time an endpoint's latency (`iroh::net_report::Probe`).
///
/// Only `Probe::Https` is executed in relay-only / WASM mode; `QadIpv4` and
/// `QadIpv6` are retained for `ProbePlan` and `RelayLatencies` parity with
/// upstream `iroh` v1.7.0.
enum class Probe : uint8_t {
    Https = 0,
    QadIpv4 = 1,
    QadIpv6 = 2,
};

[[nodiscard]] std::string_view to_string(Probe probe) noexcept;
std::ostream& operator<<(std::ostream& os, Probe probe);

/// A single scheduled probe attempt inside a `ProbeSet`.
struct ProbeEntry {
    int64_t delay_ms = 0;
    base::RelayUrl relay;

    auto operator<=>(const ProbeEntry& other) const = default;
};

/// A sequence of similar `Probe`s to the same relay with staggered delays.
///
/// The delays act as staggered retries without waiting for the previous attempt
/// to finish. The first successful probe cancels all remaining attempts in the
/// set.
class ProbeSet {
public:
    explicit ProbeSet(Probe proto) : proto_(proto) {}
    ProbeSet(Probe proto, std::vector<ProbeEntry> probes)
        : proto_(proto), probes_(std::move(probes)) {}

    [[nodiscard]] Probe proto() const noexcept { return proto_; }
    void push(int64_t delay_ms, base::RelayUrl relay);
    [[nodiscard]] bool is_empty() const noexcept { return probes_.empty(); }
    [[nodiscard]] const std::vector<ProbeEntry>& params() const noexcept { return probes_; }

    auto operator<=>(const ProbeSet& other) const = default;

private:
    Probe proto_ = Probe::Https;
    std::vector<ProbeEntry> probes_;
};

/// A probe plan containing a sorted set of `ProbeSet`s to execute.
class ProbePlan {
public:
    ProbePlan() = default;

    /// Creates an initial probe plan for `relays` filtered by `protocols`.
    ///
    /// For each relay, schedules 3 HTTPS attempts at delays 200ms, 300ms, 400ms
    /// when `protocols` contains `Probe::Https`.
    [[nodiscard]] static ProbePlan initial(const std::vector<base::RelayUrl>& relays,
                                           const std::set<Probe>& protocols);

    /// Creates a follow-up probe plan using a previous `Report`.
    ///
    /// Mirrors upstream `ProbePlan::with_last_report`: if `last_report.relay_latency`
    /// is empty, falls back to `ProbePlan::initial`; otherwise returns an empty plan.
    [[nodiscard]] static ProbePlan with_last_report(const std::vector<base::RelayUrl>& relays,
                                                    const Report& last_report,
                                                    const std::set<Probe>& protocols);

    /// Constructs a `ProbePlan` directly from a collection of `ProbeSet`s.
    [[nodiscard]] static ProbePlan from_sets(std::vector<ProbeSet> sets);

    [[nodiscard]] const std::set<ProbeSet>& sets() const noexcept { return sets_; }
    [[nodiscard]] bool is_empty() const noexcept { return sets_.empty(); }

    /// Formats the plan matching upstream `ProbePlan`'s `Display` output.
    [[nodiscard]] std::string to_string() const;

    bool operator==(const ProbePlan& other) const = default;

private:
    void add_if_enabled(const std::set<Probe>& protocols, ProbeSet set);

    std::set<ProbeSet> sets_;
};

std::ostream& operator<<(std::ostream& os, const ProbePlan& plan);

}  // namespace iroh::net::net_report
