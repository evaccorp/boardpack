#include "iroh/net/routing/biased_rtt_path_selector.hpp"

#include <limits>
#include <utility>

namespace iroh::net {
namespace {

int64_t saturating_add_i64(int64_t a, int64_t b) noexcept {
    if (b > 0 && a > std::numeric_limits<int64_t>::max() - b) {
        return std::numeric_limits<int64_t>::max();
    }
    if (b < 0 && a < std::numeric_limits<int64_t>::min() - b) {
        return std::numeric_limits<int64_t>::min();
    }
    return a + b;
}

}  // namespace

AddrKind AddrKind::from_transport_addr(const base::TransportAddr& addr) noexcept {
    if (addr.is_relay()) return AddrKind::relay();
    if (addr.is_ip()) {
        return addr.as_ip().is_ipv4() ? AddrKind::ipv4() : AddrKind::ipv6();
    }
    return AddrKind::custom(addr.as_custom().id());
}

BiasedRttPathSelector::BiasedRttPathSelector() {
    biases_[AddrKind::ipv4()] = TransportBias::primary();
    biases_[AddrKind::ipv6()] =
        TransportBias::primary().with_rtt_advantage_us(kIpv6RttAdvantageUs);
    biases_[AddrKind::relay()] = TransportBias::backup();
}

BiasedRttPathSelector BiasedRttPathSelector::with_bias(AddrKind kind, TransportBias bias) const {
    BiasedRttPathSelector copy = *this;
    copy.biases_[kind] = bias;
    return copy;
}

TransportBias BiasedRttPathSelector::bias_for(const FourTuple& path) const {
    auto it = biases_.find(path.addr_kind());
    if (it != biases_.end()) return it->second;
    return TransportBias::primary();
}

std::optional<FourTuple> BiasedRttPathSelector::select(
    const std::optional<FourTuple>& current,
    const std::vector<PathCandidate>& candidates) const {
    using SortKey = std::pair<TransportTier, int64_t>;

    std::optional<std::pair<FourTuple, SortKey>> best;
    std::optional<SortKey> current_key;

    for (const auto& c : candidates) {
        if (!c.rtt_us.has_value()) continue;
        TransportBias bias = bias_for(c.path);
        SortKey key{bias.tier, saturating_add_i64(*c.rtt_us, bias.rtt_bias_us)};

        if (current.has_value() && c.path == *current) {
            if (!current_key.has_value() || key < *current_key) {
                current_key = key;
            }
        }
        if (!best.has_value() || key < best->second) {
            best = std::make_pair(c.path, key);
        }
    }

    if (!best.has_value()) {
        return std::nullopt;
    }
    if (!current_key.has_value()) {
        return best->first;
    }
    if (best->first == *current) {
        return std::nullopt;
    }

    const auto [best_tier, best_biased] = best->second;
    const auto [cur_tier, cur_biased] = *current_key;

    if (cur_tier != best_tier) {
        // Immediate switch across tiers (e.g., Relay -> Primary).
        return best->first;
    }
    if (cur_biased > best_biased) {
        const int64_t diff =
            (best_biased < 0 && cur_biased > std::numeric_limits<int64_t>::max() + best_biased)
                ? std::numeric_limits<int64_t>::max()
                : (cur_biased - best_biased);
        if (diff >= kRttSwitchingMinUs) {
            // Same tier: switch only when biased RTT improves by at least 5ms.
            return best->first;
        }
    }
    return std::nullopt;
}

}  // namespace iroh::net
