#include "iroh/net/net_report/report.hpp"

#include <algorithm>

namespace iroh::net::net_report {

void RelayLatencies::update_relay(const base::RelayUrl& url, int64_t latency_us, Probe probe) {
    std::map<base::RelayUrl, int64_t>* target = nullptr;
    switch (probe) {
        case Probe::Https:
            target = &https_;
            break;
        case Probe::QadIpv4:
            target = &ipv4_;
            break;
        case Probe::QadIpv6:
            target = &ipv6_;
            break;
    }
    if (!target) {
        return;
    }
    auto [it, inserted] = target->emplace(url, latency_us);
    if (!inserted && latency_us < it->second) {
        it->second = latency_us;
    }
}

void RelayLatencies::merge(const RelayLatencies& other) {
    for (const auto& [url, latency_us] : other.https_) {
        update_relay(url, latency_us, Probe::Https);
    }
    for (const auto& [url, latency_us] : other.ipv4_) {
        update_relay(url, latency_us, Probe::QadIpv4);
    }
    for (const auto& [url, latency_us] : other.ipv6_) {
        update_relay(url, latency_us, Probe::QadIpv6);
    }
}

void RelayLatencies::retain_relays(const std::set<base::RelayUrl>& allowed) {
    auto prune = [&allowed](std::map<base::RelayUrl, int64_t>& map) {
        for (auto it = map.begin(); it != map.end();) {
            if (allowed.find(it->first) == allowed.end()) {
                it = map.erase(it);
            } else {
                ++it;
            }
        }
    };
    prune(https_);
    prune(ipv4_);
    prune(ipv6_);
}

std::optional<int64_t> RelayLatencies::get(const base::RelayUrl& url) const {
    std::optional<int64_t> best;
    auto consider = [&best](const std::map<base::RelayUrl, int64_t>& map,
                            const base::RelayUrl& key) {
        auto it = map.find(key);
        if (it != map.end()) {
            if (!best.has_value() || it->second < *best) {
                best = it->second;
            }
        }
    };
    consider(https_, url);
    consider(ipv4_, url);
    consider(ipv6_, url);
    return best;
}

std::vector<RelayLatencyEntry> RelayLatencies::entries() const {
    std::vector<RelayLatencyEntry> out;
    out.reserve(size());
    for (const auto& [url, latency_us] : https_) {
        out.push_back(RelayLatencyEntry{Probe::Https, url, latency_us});
    }
    for (const auto& [url, latency_us] : ipv4_) {
        out.push_back(RelayLatencyEntry{Probe::QadIpv4, url, latency_us});
    }
    for (const auto& [url, latency_us] : ipv6_) {
        out.push_back(RelayLatencyEntry{Probe::QadIpv6, url, latency_us});
    }
    return out;
}

std::optional<bool> Report::mapping_varies_by_dest() const noexcept {
    if (mapping_varies_by_dest_ipv4.has_value() && mapping_varies_by_dest_ipv6.has_value()) {
        return *mapping_varies_by_dest_ipv4 || *mapping_varies_by_dest_ipv6;
    }
    if (mapping_varies_by_dest_ipv6.has_value()) {
        return mapping_varies_by_dest_ipv6;
    }
    if (mapping_varies_by_dest_ipv4.has_value()) {
        return mapping_varies_by_dest_ipv4;
    }
    return std::nullopt;
}

void Report::update(const ProbeReport& probe_report) {
    switch (probe_report.probe()) {
        case Probe::Https: {
            const auto& r = probe_report.as_https();
            relay_latency.update_relay(r.relay, r.latency_us, Probe::Https);
            break;
        }
        case Probe::QadIpv4: {
            const auto& r = probe_report.as_qad();
            relay_latency.update_relay(r.relay, r.latency_us, Probe::QadIpv4);
            if (!r.addr.is_ipv4()) {
                return;
            }
            udp_v4 = true;
            if (global_v4.has_value()) {
                if (*global_v4 == r.addr) {
                    if (!mapping_varies_by_dest_ipv4.has_value()) {
                        mapping_varies_by_dest_ipv4 = false;
                    }
                } else {
                    mapping_varies_by_dest_ipv4 = true;
                }
            } else {
                global_v4 = r.addr;
            }
            break;
        }
        case Probe::QadIpv6: {
            const auto& r = probe_report.as_qad();
            relay_latency.update_relay(r.relay, r.latency_us, Probe::QadIpv6);
            if (!r.addr.is_ipv6()) {
                return;
            }
            udp_v6 = true;
            if (global_v6.has_value()) {
                if (*global_v6 == r.addr) {
                    if (!mapping_varies_by_dest_ipv6.has_value()) {
                        mapping_varies_by_dest_ipv6 = false;
                    }
                } else {
                    mapping_varies_by_dest_ipv6 = true;
                }
            } else {
                global_v6 = r.addr;
            }
            break;
        }
    }
}

std::set<Probe> NetReportConfig::as_protocols() const {
    std::set<Probe> protocols;
    if (https_probes) {
        protocols.insert(Probe::Https);
    }
    return protocols;
}

}  // namespace iroh::net::net_report
