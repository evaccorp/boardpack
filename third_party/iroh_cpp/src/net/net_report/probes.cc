#include "iroh/net/net_report/probes.hpp"

#include <sstream>
#include <utility>

#include "iroh/net/net_report/report.hpp"

namespace iroh::net::net_report {

std::string_view to_string(Probe probe) noexcept {
    switch (probe) {
        case Probe::Https:
            return "Https";
        case Probe::QadIpv4:
            return "QadIpv4";
        case Probe::QadIpv6:
            return "QadIpv6";
    }
    return "Unknown";
}

std::ostream& operator<<(std::ostream& os, Probe probe) {
    return os << to_string(probe);
}

void ProbeSet::push(int64_t delay_ms, base::RelayUrl relay) {
    probes_.push_back(ProbeEntry{delay_ms, std::move(relay)});
}

ProbePlan ProbePlan::initial(const std::vector<base::RelayUrl>& relays,
                             const std::set<Probe>& protocols) {
    ProbePlan plan;
    for (const auto& relay : relays) {
        ProbeSet https_probes(Probe::Https);
        for (uint32_t attempt = 0; attempt < kHttpsProbeAttempts; ++attempt) {
            const int64_t delay_ms =
                kHttpsProbeOffsetMs +
                kDefaultInitialRetransmitMs * static_cast<int64_t>(attempt);
            https_probes.push(delay_ms, relay);
        }
        plan.add_if_enabled(protocols, std::move(https_probes));
    }
    return plan;
}

ProbePlan ProbePlan::with_last_report(const std::vector<base::RelayUrl>& relays,
                                      const Report& last_report,
                                      const std::set<Probe>& protocols) {
    if (last_report.relay_latency.is_empty()) {
        return initial(relays, protocols);
    }
    return ProbePlan{};
}

ProbePlan ProbePlan::from_sets(std::vector<ProbeSet> sets) {
    ProbePlan plan;
    for (auto& set : sets) {
        plan.sets_.insert(std::move(set));
    }
    return plan;
}

void ProbePlan::add_if_enabled(const std::set<Probe>& protocols, ProbeSet set) {
    if (!set.is_empty() && protocols.find(set.proto()) != protocols.end()) {
        sets_.insert(std::move(set));
    }
}

std::string ProbePlan::to_string() const {
    std::ostringstream oss;
    oss << "ProbePlan {\n";
    for (const auto& probe_set : sets_) {
        oss << "    ProbeSet(\"" << net_report::to_string(probe_set.proto()) << "\") {\n";
        for (const auto& entry : probe_set.params()) {
            oss << "        " << entry.delay_ms << "ms to " << entry.relay.as_str() << ",\n";
        }
        oss << "    }\n";
    }
    oss << "}\n";
    return oss.str();
}

std::ostream& operator<<(std::ostream& os, const ProbePlan& plan) {
    return os << plan.to_string();
}

}  // namespace iroh::net::net_report
