#pragma once

#include <compare>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"

namespace iroh::net {

/// Default RTT advantage given to IPv6 paths over IPv4 paths (3ms).
inline constexpr int64_t kIpv6RttAdvantageUs = 3'000;

/// Stickiness threshold for switching between paths in the same tier (5ms).
inline constexpr int64_t kRttSwitchingMinUs = 5'000;

/// Transport address classification for path bias lookup.
struct AddrKind {
    enum class Kind {
        IpV4 = 0,
        IpV6 = 1,
        Relay = 2,
        Custom = 3,
    };

    Kind kind = Kind::IpV4;
    uint64_t custom_id = 0;

    static constexpr AddrKind ipv4() noexcept { return {Kind::IpV4, 0}; }
    static constexpr AddrKind ipv6() noexcept { return {Kind::IpV6, 0}; }
    static constexpr AddrKind relay() noexcept { return {Kind::Relay, 0}; }
    static constexpr AddrKind custom(uint64_t id) noexcept { return {Kind::Custom, id}; }

    static AddrKind from_transport_addr(const base::TransportAddr& addr) noexcept;

    auto operator<=>(const AddrKind& other) const = default;
};

/// Identifies a candidate network path (remote TransportAddr, plus optional local addr).
struct FourTuple {
    base::TransportAddr remote;
    std::optional<base::TransportAddr> local;

    static FourTuple from_remote(base::TransportAddr addr) {
        return FourTuple{std::move(addr), std::nullopt};
    }

    [[nodiscard]] AddrKind addr_kind() const noexcept {
        return AddrKind::from_transport_addr(remote);
    }

    auto operator<=>(const FourTuple& other) const = default;
};

/// Primary paths always beat Backup paths regardless of RTT.
enum class TransportTier : int {
    Primary = 0,
    Backup = 1,
};

struct TransportBias {
    TransportTier tier = TransportTier::Primary;
    /// Bias in microseconds (negative = preferred).
    int64_t rtt_bias_us = 0;

    static constexpr TransportBias primary() noexcept { return {TransportTier::Primary, 0}; }
    static constexpr TransportBias backup() noexcept { return {TransportTier::Backup, 0}; }

    static constexpr int64_t saturating_add_i64(int64_t a, int64_t b) noexcept {
        if (b > 0 && a > std::numeric_limits<int64_t>::max() - b) {
            return std::numeric_limits<int64_t>::max();
        }
        if (b < 0 && a < std::numeric_limits<int64_t>::min() - b) {
            return std::numeric_limits<int64_t>::min();
        }
        return a + b;
    }

    static constexpr int64_t saturating_sub_i64(int64_t a, int64_t b) noexcept {
        if (b < 0 && a > std::numeric_limits<int64_t>::max() + b) {
            return std::numeric_limits<int64_t>::max();
        }
        if (b > 0 && a < std::numeric_limits<int64_t>::min() + b) {
            return std::numeric_limits<int64_t>::min();
        }
        return a - b;
    }

    constexpr TransportBias with_rtt_advantage_us(int64_t advantage_us) const noexcept {
        return {tier, saturating_sub_i64(rtt_bias_us, advantage_us)};
    }
    constexpr TransportBias with_rtt_disadvantage_us(int64_t disadvantage_us) const noexcept {
        return {tier, saturating_add_i64(rtt_bias_us, disadvantage_us)};
    }

    auto operator<=>(const TransportBias& other) const = default;
};

struct PathCandidate {
    FourTuple path;
    std::optional<int64_t> rtt_us;
};

/// Default iroh PathSelector (exact port of `BiasedRttPathSelector`):
/// - Primary tier (IPv4, IPv6, Custom) always beats Backup tier (Relay) regardless of RTT.
/// - IPv6 has a 3ms RTT advantage over IPv4.
/// - Within the same tier, switches only when `best_biased + 5ms <= current_biased`.
/// - Returns `std::nullopt` when keeping the current path or when no valid candidates exist.
class BiasedRttPathSelector {
public:
    BiasedRttPathSelector();

    BiasedRttPathSelector with_bias(AddrKind kind, TransportBias bias) const;

    [[nodiscard]] TransportBias bias_for(const FourTuple& path) const;

    [[nodiscard]] std::optional<FourTuple> select(
        const std::optional<FourTuple>& current,
        const std::vector<PathCandidate>& candidates) const;

private:
    std::map<AddrKind, TransportBias> biases_;
};

}  // namespace iroh::net
