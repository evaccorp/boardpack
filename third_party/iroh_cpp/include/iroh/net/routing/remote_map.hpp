#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/base/result.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/net/discovery/address_lookup.hpp"
#include "iroh/net/routing/biased_rtt_path_selector.hpp"
#include "iroh/net/routing/path_state.hpp"

namespace iroh::net {

/// Idle timeout after which an unused per-peer RemoteState is eligible for cleanup (60s).
inline constexpr int64_t kRemoteActorMaxIdleTimeoutMs = 60'000;

/// Expiry deadline for a pending initial packet send when the transport is congested (3s).
inline constexpr int64_t kInitialSendExpiryMs = 3'000;

/// Maximum number of pending initial sends buffered per remote endpoint (16).
inline constexpr size_t kMaxPendingInitialSends = 16;

/// Default hard LRU cap on tracked peer actors in `RemoteMap`.
inline constexpr size_t kMaxRemoteActors = 1024;

/// Snapshot of addressing state for a remote endpoint.
struct RemoteInfo {
    base::EndpointId endpoint_id;
    std::vector<TransportAddrInfo> addrs;
};

/// Abstract non-blocking packet sink used by `RemoteMap::send_initial` to test backpressure,
/// expiry, and bounded pending work cleanly without coupling to concrete relay/UDP sockets.
class InitialPacketSink {
public:
    virtual ~InitialPacketSink() = default;

    /// Attempts to enqueue a datagram non-blockingly.
    /// Returns true if accepted immediately, false if congested (caller should buffer & retry).
    virtual bool try_send(const base::TransportAddr& dst, std::span<const uint8_t> payload) = 0;

    /// Registers a callback fired when buffer space becomes available (or returns false if closed).
    virtual bool notify_on_writable(std::function<void()> on_writable) = 0;
};

/// Manages per-peer `RemotePathState`, deduplicated address lookups, bounded non-blocking
/// initial sends, and idle actor cleanup (exact port of `iroh/src/socket/remote_map.rs`).
class RemoteMap {
public:
    RemoteMap(io::EventLoop* event_loop,
              AddressLookupServices* address_lookup,
              BiasedRttPathSelector path_selector = BiasedRttPathSelector{},
              size_t max_peers = kMaxRemoteActors);
    ~RemoteMap();

    RemoteMap(const RemoteMap&) = delete;
    RemoteMap& operator=(const RemoteMap&) = delete;

    /// Resolves addressing info for `addr` (inserting any provided addresses first).
    /// Non-blocking: never blocks resolves for other peers; deduplicates concurrent lookups
    /// for the same peer; keeps peer state alive past idle timeout while lookup is pending.
    void resolve_remote(const base::EndpointAddr& addr,
                        std::function<void(Result<void, AddressLookupFailed>)> cb);

    /// Records an active/open path for `peer`.
    void insert_open_path(const base::EndpointId& peer,
                          const base::TransportAddr& addr,
                          const PathSource& source);

    /// Marks a path as abandoned for `peer`.
    void abandoned_path(const base::EndpointId& peer, const base::TransportAddr& addr);

    /// Enqueues an initial datagram send to `peer` using `sink` without blocking the peer's inbox.
    /// - Caps buffered pending sends at `kMaxPendingInitialSends` (16).
    /// - Expires unsent packets after `kInitialSendExpiryMs` (3s) without late delivery.
    /// - Cancels all pending sends and releases `sink` references on `shutdown()`.
    void send_initial(const base::EndpointId& peer,
                      std::vector<uint8_t> payload,
                      std::shared_ptr<InitialPacketSink> sink);

    /// Queries current `RemoteInfo` for `peer` asynchronously via the event loop (inbox probe).
    void get_remote_info(const base::EndpointId& peer,
                         std::function<void(std::optional<RemoteInfo>)> cb);

    /// Synchronous snapshot of known paths for `peer`.
    [[nodiscard]] std::optional<RemoteInfo> remote_info_sync(const base::EndpointId& peer) const;

    /// Cleans up expired/idle per-peer actors without removing newly restarted incarnations.
    void cleanup();

    /// Cancels all in-flight lookups, pending initial sends, and timers.
    void shutdown();

    [[nodiscard]] const BiasedRttPathSelector& path_selector() const noexcept;

    [[nodiscard]] size_t active_peer_count() const;

    /// Returns total entries currently stored in the internal peer table (including expired, if any).
    [[nodiscard]] size_t stored_peer_count() const;

private:
    struct State;
    std::shared_ptr<State> state_;
};

}  // namespace iroh::net
