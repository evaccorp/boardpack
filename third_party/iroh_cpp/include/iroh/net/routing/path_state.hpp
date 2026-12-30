#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/result.hpp"
#include "iroh/net/discovery/address_lookup.hpp"

namespace iroh::net {

/// Maximum number of non-relay paths kept per remote endpoint (`MAX_NON_RELAY_PATHS`).
inline constexpr size_t kMaxNonRelayPaths = 30;

/// Maximum number of inactive non-relay paths kept per remote endpoint (`MAX_INACTIVE_NON_RELAY_PATHS`).
inline constexpr size_t kMaxInactiveNonRelayPaths = 10;

/// Hard upper bound on total paths (all statuses + relay paths) retained per remote endpoint.
inline constexpr size_t kMaxTotalPathsPerPeer = 64;

/// Hard upper bound on relay paths retained per remote endpoint.
inline constexpr size_t kMaxRelayPathsPerPeer = 16;

/// Hard upper bound on distinct `PathSource` entries retained per path.
inline constexpr size_t kMaxSourcesPerPath = 16;

/// Hard upper bound on pending resolve waiters queued per remote endpoint.
inline constexpr size_t kMaxPendingResolveRequestsPerPeer = 64;

/// Origin through which an address for a remote endpoint was learned.
struct PathSource {
    enum class Kind {
        App,
        AddressLookup,
        Connection,
    };
    Kind kind = Kind::App;
    std::string lookup_name;

    static PathSource app() { return {Kind::App, {}}; }
    static PathSource address_lookup(std::string name) {
        return {Kind::AddressLookup, std::move(name)};
    }
    static PathSource connection() { return {Kind::Connection, {}}; }

    auto operator<=>(const PathSource& other) const = default;
};

enum class PathStatusKind {
    Open,
    Inactive,
    Unusable,
    Unknown,
};

struct PathStatus {
    PathStatusKind kind = PathStatusKind::Unknown;
    int64_t inactive_since_us = 0;

    static constexpr PathStatus open() noexcept { return {PathStatusKind::Open, 0}; }
    static constexpr PathStatus inactive(int64_t closed_at_us) noexcept {
        return {PathStatusKind::Inactive, closed_at_us};
    }
    static constexpr PathStatus unusable() noexcept { return {PathStatusKind::Unusable, 0}; }
    static constexpr PathStatus unknown() noexcept { return {PathStatusKind::Unknown, 0}; }

    bool operator==(const PathStatus& other) const = default;
};

enum class TransportAddrUsage {
    Active,
    Inactive,
    Unusable,
};

struct TransportAddrInfo {
    base::TransportAddr addr;
    TransportAddrUsage usage = TransportAddrUsage::Inactive;

    bool operator==(const TransportAddrInfo& other) const = default;
};

struct PathState {
    std::map<PathSource, int64_t> sources;
    PathStatus status = PathStatus::unknown();
};

/// Tracks all known network paths and pending resolve waiters for a single remote endpoint.
/// Exact port of `iroh/src/socket/remote_map/remote_state/path_state.rs::RemotePathState`.
class RemotePathState {
public:
    using ResolveCallback = std::function<void(Result<void, AddressLookupFailed>)>;

    RemotePathState() = default;

    void insert_open_path(const base::TransportAddr& addr, const PathSource& source, int64_t now_us);
    void abandoned_path(const base::TransportAddr& addr, int64_t now_us);
    void insert_multiple(const std::vector<base::TransportAddr>& addrs,
                         const PathSource& source,
                         int64_t now_us);

    /// Invokes `cb(Ok())` immediately if at least one path is known, else queues `cb`.
    void resolve_remote(ResolveCallback cb);

    /// Notifies that an address lookup run completed; drains queued resolve waiters.
    void address_lookup_finished(Result<void, AddressLookupFailed> result);

    /// Explicitly fails all queued resolve waiters regardless of known paths.
    void fail_pending_resolve_requests(std::optional<AddressLookupFailed> err = std::nullopt);

    /// Prunes excess non-relay paths when `non_relay_count >= kMaxNonRelayPaths`.
    void prune_paths();

    /// Direct insertion helper for unit tests.
    void insert_path_for_test(const base::TransportAddr& addr, PathState state);

    [[nodiscard]] bool resolve_requests_empty() const noexcept {
        return pending_resolve_requests_.empty();
    }
    [[nodiscard]] bool empty() const noexcept { return paths_.empty(); }
    [[nodiscard]] size_t size() const noexcept { return paths_.size(); }
    [[nodiscard]] bool contains(const base::TransportAddr& addr) const {
        return paths_.find(addr) != paths_.end();
    }
    [[nodiscard]] const PathState* get(const base::TransportAddr& addr) const;
    [[nodiscard]] std::vector<base::TransportAddr> addrs() const;
    [[nodiscard]] std::vector<TransportAddrInfo> to_remote_addrs() const;

private:
    void emit_pending_resolve_requests(std::optional<AddressLookupFailed> err);

    std::map<base::TransportAddr, PathState> paths_;
    std::deque<ResolveCallback> pending_resolve_requests_;
};

/// Standalone non-relay path pruning algorithm (exposed for direct unit testing).
void prune_non_relay_paths(std::map<base::TransportAddr, PathState>& paths);

}  // namespace iroh::net
