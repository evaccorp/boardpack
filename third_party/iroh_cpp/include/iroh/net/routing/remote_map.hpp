#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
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
              BiasedRttPathSelector path_selector = BiasedRttPathSelector{});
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

    [[nodiscard]] const BiasedRttPathSelector& path_selector() const noexcept {
        return path_selector_;
    }

    [[nodiscard]] size_t active_peer_count() const;

private:
    struct PendingInitialSend {
        std::vector<uint8_t> payload;
        std::shared_ptr<InitialPacketSink> sink;
        int64_t expires_at_us = 0;
        io::TimerId expiry_timer = io::kInvalidTimerId;
    };

    struct PeerActor {
        uint64_t generation = 0;
        base::EndpointId id;
        RemotePathState paths;
        bool lookup_in_flight = false;
        ResolveHandle lookup_handle;
        bool expired = false;
        int64_t last_activity_us = 0;
        io::TimerId idle_timer = io::kInvalidTimerId;
        std::deque<PendingInitialSend> pending_sends;
        bool writable_watch_registered = false;
    };

    std::shared_ptr<PeerActor> get_or_start_actor(const base::EndpointId& id);
    void touch_activity(const std::shared_ptr<PeerActor>& actor);
    void arm_idle_timer(const std::shared_ptr<PeerActor>& actor);
    void start_lookup_if_needed(const std::shared_ptr<PeerActor>& actor);
    void flush_pending_sends(const std::shared_ptr<PeerActor>& actor);
    void cancel_actor_resources(const std::shared_ptr<PeerActor>& actor);

    io::EventLoop* event_loop_ = nullptr;
    AddressLookupServices* address_lookup_ = nullptr;
    BiasedRttPathSelector path_selector_;
    uint64_t next_generation_ = 1;
    bool shutdown_ = false;
    std::map<base::EndpointId, std::shared_ptr<PeerActor>> actors_;
    std::vector<std::shared_ptr<PeerActor>> retired_actors_;
};

}  // namespace iroh::net
