#include "iroh/net/routing/path_state.hpp"

#include <algorithm>
#include <set>

namespace iroh::net {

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

    // Sort inactive paths from most recently closed to oldest closed (exact match to path_state.rs).
    std::sort(inactive.begin(), inactive.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });

    const size_t split_idx = (inactive.size() > kMaxInactiveNonRelayPaths)
                                 ? (inactive.size() - kMaxInactiveNonRelayPaths)
                                 : 0;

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
    st.sources[source] = now_us;
    emit_pending_resolve_requests(std::nullopt);
    prune_paths();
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
        paths_[addr].sources[source] = now_us;
    }
    if (was_empty && !paths_.empty()) {
        emit_pending_resolve_requests(std::nullopt);
    }
    prune_paths();
}

void RemotePathState::resolve_remote(ResolveCallback cb) {
    if (!paths_.empty()) {
        if (cb) cb(Result<void, AddressLookupFailed>::ok());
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

void RemotePathState::prune_paths() {
    prune_non_relay_paths(paths_);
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
        TransportAddrUsage usage = (state.status.kind == PathStatusKind::Open)
                                       ? TransportAddrUsage::Active
                                       : TransportAddrUsage::Inactive;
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
