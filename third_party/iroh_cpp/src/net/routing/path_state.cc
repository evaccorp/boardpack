#include "iroh/net/routing/path_state.hpp"

#include <algorithm>
#include <limits>
#include <set>

namespace iroh::net {
namespace {

int64_t latest_source_ts(const PathState& state) noexcept {
    int64_t best = std::numeric_limits<int64_t>::min();
    for (const auto& [_, ts] : state.sources) {
        if (ts > best) best = ts;
    }
    return best;
}

int eviction_priority(PathStatusKind kind) noexcept {
    // Lower number = evicted first when hard caps are exceeded.
    switch (kind) {
        case PathStatusKind::Unusable:
            return 0;
        case PathStatusKind::Inactive:
            return 1;
        case PathStatusKind::Unknown:
            return 2;
        case PathStatusKind::Open:
            return 3;
    }
    return 0;
}

void record_source_bounded(PathState& st, const PathSource& source, int64_t now_us) {
    st.sources[source] = now_us;
    while (st.sources.size() > kMaxSourcesPerPath) {
        auto oldest = st.sources.begin();
        for (auto it = st.sources.begin(); it != st.sources.end(); ++it) {
            if (it->second < oldest->second) {
                oldest = it;
            }
        }
        st.sources.erase(oldest);
    }
}

void enforce_hard_path_caps(std::map<base::TransportAddr, PathState>& paths) {
    // 1. Cap relay paths per peer.
    size_t relay_count = 0;
    for (const auto& [addr, _] : paths) {
        if (addr.is_relay()) ++relay_count;
    }
    if (relay_count > kMaxRelayPathsPerPeer) {
        struct Candidate {
            base::TransportAddr addr;
            int priority = 0;
            int64_t ts = 0;
        };
        std::vector<Candidate> relays;
        relays.reserve(relay_count);
        for (const auto& [addr, st] : paths) {
            if (addr.is_relay()) {
                relays.push_back(Candidate{addr, eviction_priority(st.status.kind),
                                           latest_source_ts(st)});
            }
        }
        std::sort(relays.begin(), relays.end(), [](const Candidate& a, const Candidate& b) {
            if (a.priority != b.priority) return a.priority < b.priority;
            return a.ts < b.ts;
        });
        const size_t excess = relay_count - kMaxRelayPathsPerPeer;
        for (size_t i = 0; i < excess; ++i) {
            paths.erase(relays[i].addr);
        }
    }

    // 2. Cap total paths per peer across all statuses (including Unknown/Open/Relay).
    if (paths.size() > kMaxTotalPathsPerPeer) {
        struct Candidate {
            base::TransportAddr addr;
            int priority = 0;
            int64_t ts = 0;
        };
        std::vector<Candidate> all;
        all.reserve(paths.size());
        for (const auto& [addr, st] : paths) {
            all.push_back(Candidate{addr, eviction_priority(st.status.kind),
                                    latest_source_ts(st)});
        }
        std::sort(all.begin(), all.end(), [](const Candidate& a, const Candidate& b) {
            if (a.priority != b.priority) return a.priority < b.priority;
            return a.ts < b.ts;
        });
        const size_t excess = paths.size() - kMaxTotalPathsPerPeer;
        for (size_t i = 0; i < excess; ++i) {
            paths.erase(all[i].addr);
        }
    }
}

}  // namespace

void prune_non_relay_paths(std::map<base::TransportAddr, PathState>& paths) {
    if (paths.size() < kMaxNonRelayPaths) {
        return;
    }

    size_t non_relay_count = 0;
    for (const auto& [addr, _] : paths) {
        if (!addr.is_relay()) ++non_relay_count;
    }
    if (non_relay_count < kMaxNonRelayPaths) {
        return;
    }

    std::vector<std::pair<base::TransportAddr, int64_t>> inactive;
    std::vector<base::TransportAddr> failed;

    for (const auto& [addr, state] : paths) {
        if (addr.is_relay()) continue;
        if (state.status.kind == PathStatusKind::Inactive) {
            inactive.emplace_back(addr, state.status.inactive_since_us);
        } else if (state.status.kind == PathStatusKind::Unusable) {
            failed.push_back(addr);
        }
    }

    // If ALL paths in the map are failed, keep kMaxNonRelayPaths so we don't wipe everything.
    if (failed.size() == paths.size()) {
        failed.resize(paths.size() - kMaxNonRelayPaths);
    }

    // Sort inactive paths from most recently closed to oldest closed, keeping up to
    // kMaxInactiveNonRelayPaths newest entries and pruning everything older.
    std::sort(inactive.begin(), inactive.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });

    const size_t split_idx = std::min(inactive.size(), kMaxInactiveNonRelayPaths);

    std::set<base::TransportAddr> must_prune(failed.begin(), failed.end());
    for (size_t i = split_idx; i < inactive.size(); ++i) {
        must_prune.insert(inactive[i].first);
    }

    for (auto it = paths.begin(); it != paths.end();) {
        if (must_prune.find(it->first) != must_prune.end()) {
            it = paths.erase(it);
        } else {
            ++it;
        }
    }
}

void RemotePathState::insert_open_path(const base::TransportAddr& addr,
                                       const PathSource& source,
                                       int64_t now_us) {
    auto& st = paths_[addr];
    st.status = PathStatus::open();
    record_source_bounded(st, source, now_us);
    prune_paths();
    emit_pending_resolve_requests(std::nullopt);
}

void RemotePathState::abandoned_path(const base::TransportAddr& addr, int64_t now_us) {
    auto it = paths_.find(addr);
    if (it == paths_.end()) return;
    auto& status = it->second.status;
    if (status.kind == PathStatusKind::Open || status.kind == PathStatusKind::Inactive) {
        status = PathStatus::inactive(now_us);
    } else {
        status = PathStatus::unusable();
    }
}

void RemotePathState::insert_multiple(const std::vector<base::TransportAddr>& addrs,
                                      const PathSource& source,
                                      int64_t now_us) {
    const bool was_empty = paths_.empty();
    for (const auto& addr : addrs) {
        record_source_bounded(paths_[addr], source, now_us);
        if (paths_.size() > kMaxTotalPathsPerPeer) {
            prune_paths();
        }
    }
    prune_paths();
    if (was_empty && !paths_.empty()) {
        emit_pending_resolve_requests(std::nullopt);
    }
}

void RemotePathState::resolve_remote(ResolveCallback cb) {
    if (!paths_.empty()) {
        if (cb) cb(Result<void, AddressLookupFailed>::ok());
    } else if (pending_resolve_requests_.size() >= kMaxPendingResolveRequestsPerPeer) {
        if (cb) cb(Result<void, AddressLookupFailed>::err(AddressLookupFailed{}));
    } else {
        pending_resolve_requests_.push_back(std::move(cb));
    }
}

void RemotePathState::address_lookup_finished(Result<void, AddressLookupFailed> result) {
    if (result.is_err()) {
        emit_pending_resolve_requests(std::move(result).error());
    } else {
        emit_pending_resolve_requests(std::nullopt);
    }
}

void RemotePathState::fail_pending_resolve_requests(std::optional<AddressLookupFailed> err) {
    if (pending_resolve_requests_.empty()) return;

    auto waiters = std::move(pending_resolve_requests_);
    pending_resolve_requests_.clear();
    const AddressLookupFailed failure = err.value_or(AddressLookupFailed{});
    for (auto& cb : waiters) {
        if (cb) cb(Result<void, AddressLookupFailed>::err(failure));
    }
}

void RemotePathState::prune_paths() {
    prune_non_relay_paths(paths_);
    enforce_hard_path_caps(paths_);
}

void RemotePathState::insert_path_for_test(const base::TransportAddr& addr, PathState state) {
    paths_[addr] = std::move(state);
}

const PathState* RemotePathState::get(const base::TransportAddr& addr) const {
    auto it = paths_.find(addr);
    return (it != paths_.end()) ? &it->second : nullptr;
}

std::vector<base::TransportAddr> RemotePathState::addrs() const {
    std::vector<base::TransportAddr> out;
    out.reserve(paths_.size());
    for (const auto& [addr, _] : paths_) {
        out.push_back(addr);
    }
    return out;
}

std::vector<TransportAddrInfo> RemotePathState::to_remote_addrs() const {
    std::vector<TransportAddrInfo> out;
    out.reserve(paths_.size());
    for (const auto& [addr, state] : paths_) {
        TransportAddrUsage usage = TransportAddrUsage::Inactive;
        switch (state.status.kind) {
            case PathStatusKind::Open:
                usage = TransportAddrUsage::Active;
                break;
            case PathStatusKind::Unusable:
                usage = TransportAddrUsage::Unusable;
                break;
            case PathStatusKind::Inactive:
            case PathStatusKind::Unknown:
                usage = TransportAddrUsage::Inactive;
                break;
        }
        out.push_back(TransportAddrInfo{addr, usage});
    }
    return out;
}

void RemotePathState::emit_pending_resolve_requests(std::optional<AddressLookupFailed> err) {
    if (pending_resolve_requests_.empty()) return;

    auto waiters = std::move(pending_resolve_requests_);
    pending_resolve_requests_.clear();

    if (!paths_.empty()) {
        for (auto& cb : waiters) {
            if (cb) cb(Result<void, AddressLookupFailed>::ok());
        }
    } else if (err.has_value()) {
        for (auto& cb : waiters) {
            if (cb) cb(Result<void, AddressLookupFailed>::err(*err));
        }
    } else {
        AddressLookupFailed no_results;
        for (auto& cb : waiters) {
            if (cb) cb(Result<void, AddressLookupFailed>::err(no_results));
        }
    }
}

}  // namespace iroh::net
