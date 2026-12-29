#include "iroh/net/routing/remote_map.hpp"

#include <utility>

namespace iroh::net {

RemoteMap::RemoteMap(io::EventLoop* event_loop,
                     AddressLookupServices* address_lookup,
                     BiasedRttPathSelector path_selector)
    : event_loop_(event_loop),
      address_lookup_(address_lookup),
      path_selector_(std::move(path_selector)) {}

RemoteMap::~RemoteMap() {
    shutdown();
}

std::shared_ptr<RemoteMap::PeerActor> RemoteMap::get_or_start_actor(const base::EndpointId& id) {
    auto it = actors_.find(id);
    if (it != actors_.end()) {
        if (!it->second->expired) {
            return it->second;
        }
        // Previous incarnation expired before cleanup() ran: retire it first so cleanup()
        // will never delete the newly restarted actor (regression: poll_cleanup_preserves_restarted_sender).
        cancel_actor_resources(it->second);
        retired_actors_.push_back(std::move(it->second));
        actors_.erase(it);
    }

    auto actor = std::make_shared<PeerActor>();
    actor->generation = next_generation_++;
    actor->id = id;
    actor->last_activity_us = event_loop_ ? event_loop_->now_monotonic_us() : 0;
    actors_[id] = actor;
    arm_idle_timer(actor);
    return actor;
}

void RemoteMap::touch_activity(const std::shared_ptr<PeerActor>& actor) {
    if (!event_loop_) return;
    actor->last_activity_us = event_loop_->now_monotonic_us();
    arm_idle_timer(actor);
}

void RemoteMap::arm_idle_timer(const std::shared_ptr<PeerActor>& actor) {
    if (!event_loop_ || shutdown_) return;
    if (actor->idle_timer != io::kInvalidTimerId) {
        event_loop_->cancel_timer(actor->idle_timer);
        actor->idle_timer = io::kInvalidTimerId;
    }
    std::weak_ptr<PeerActor> weak = actor;
    actor->idle_timer = event_loop_->schedule_after(kRemoteActorMaxIdleTimeoutMs, [this, weak]() {
        auto act = weak.lock();
        if (!act || shutdown_) return;
        act->idle_timer = io::kInvalidTimerId;
        // Pending address lookups or resolve waiters keep the actor alive!
        if (act->lookup_in_flight || !act->paths.resolve_requests_empty() ||
            !act->pending_sends.empty()) {
            arm_idle_timer(act);
            return;
        }
        act->expired = true;
    });
}

void RemoteMap::start_lookup_if_needed(const std::shared_ptr<PeerActor>& actor) {
    if (actor->lookup_in_flight || shutdown_) return;
    if (!address_lookup_ || address_lookup_->empty()) {
        actor->paths.address_lookup_finished(
            Result<void, AddressLookupFailed>::err(AddressLookupFailed{}));
        return;
    }

    actor->lookup_in_flight = true;
    std::weak_ptr<PeerActor> weak = actor;
    actor->lookup_handle = address_lookup_->resolve(
        actor->id,
        [this, weak](AddressLookupItem item) {
            auto act = weak.lock();
            if (!act || shutdown_) return;
            const int64_t now = event_loop_ ? event_loop_->now_monotonic_us() : 0;
            touch_activity(act);
            act->paths.insert_multiple(item.endpoint_info.addrs(),
                                       PathSource::address_lookup(item.provenance), now);
        },
        [this, weak](Result<void, AddressLookupFailed> result) {
            auto act = weak.lock();
            if (!act || shutdown_) return;
            act->lookup_in_flight = false;
            touch_activity(act);
            act->paths.address_lookup_finished(std::move(result));
        });
}

void RemoteMap::resolve_remote(const base::EndpointAddr& addr,
                               std::function<void(Result<void, AddressLookupFailed>)> cb) {
    if (shutdown_) {
        if (cb) cb(Result<void, AddressLookupFailed>::err(AddressLookupFailed{}));
        return;
    }
    auto actor = get_or_start_actor(addr.id);
    const int64_t now = event_loop_ ? event_loop_->now_monotonic_us() : 0;
    touch_activity(actor);

    if (!addr.addrs.empty()) {
        std::vector<base::TransportAddr> list(addr.addrs.begin(), addr.addrs.end());
        actor->paths.insert_multiple(list, PathSource::app(), now);
    }

    if (!actor->paths.empty()) {
        actor->paths.resolve_remote(std::move(cb));
        return;
    }

    actor->paths.resolve_remote(std::move(cb));
    start_lookup_if_needed(actor);
}

void RemoteMap::insert_open_path(const base::EndpointId& peer,
                                 const base::TransportAddr& addr,
                                 const PathSource& source) {
    if (shutdown_) return;
    auto actor = get_or_start_actor(peer);
    const int64_t now = event_loop_ ? event_loop_->now_monotonic_us() : 0;
    touch_activity(actor);
    actor->paths.insert_open_path(addr, source, now);
}

void RemoteMap::abandoned_path(const base::EndpointId& peer, const base::TransportAddr& addr) {
    auto it = actors_.find(peer);
    if (it == actors_.end() || it->second->expired) return;
    const int64_t now = event_loop_ ? event_loop_->now_monotonic_us() : 0;
    touch_activity(it->second);
    it->second->paths.abandoned_path(addr, now);
}

void RemoteMap::send_initial(const base::EndpointId& peer,
                             std::vector<uint8_t> payload,
                             std::shared_ptr<InitialPacketSink> sink) {
    if (shutdown_ || !sink) return;
    auto actor = get_or_start_actor(peer);
    touch_activity(actor);

    auto known_addrs = actor->paths.addrs();
    if (known_addrs.empty()) {
        return;
    }

    // Fast path: if no backlog, try immediate non-blocking send.
    if (actor->pending_sends.empty() && sink->try_send(known_addrs.front(), payload)) {
        return;
    }

    // Bounded pending work: drop excess initial sends above kMaxPendingInitialSends (16).
    if (actor->pending_sends.size() >= kMaxPendingInitialSends) {
        return;
    }

    const int64_t now_us = event_loop_ ? event_loop_->now_monotonic_us() : 0;
    PendingInitialSend item;
    item.payload = std::move(payload);
    item.sink = std::move(sink);
    item.expires_at_us = now_us + kInitialSendExpiryMs * 1000;

    std::weak_ptr<PeerActor> weak = actor;
    if (event_loop_) {
        item.expiry_timer = event_loop_->schedule_after(kInitialSendExpiryMs, [this, weak]() {
            auto act = weak.lock();
            if (!act || shutdown_) return;
            const int64_t cur_us = event_loop_->now_monotonic_us();
            while (!act->pending_sends.empty() && act->pending_sends.front().expires_at_us <= cur_us) {
                if (act->pending_sends.front().expiry_timer != io::kInvalidTimerId) {
                    event_loop_->cancel_timer(act->pending_sends.front().expiry_timer);
                }
                act->pending_sends.pop_front();
            }
        });
    }

    auto sink_ref = item.sink;
    actor->pending_sends.push_back(std::move(item));

    if (!actor->writable_watch_registered) {
        actor->writable_watch_registered = true;
        sink_ref->notify_on_writable([this, weak]() {
            auto act = weak.lock();
            if (!act || shutdown_) return;
            act->writable_watch_registered = false;
            flush_pending_sends(act);
        });
    }
}

void RemoteMap::flush_pending_sends(const std::shared_ptr<PeerActor>& actor) {
    if (shutdown_ || actor->pending_sends.empty()) return;
    const int64_t now_us = event_loop_ ? event_loop_->now_monotonic_us() : 0;
    auto known_addrs = actor->paths.addrs();

    while (!actor->pending_sends.empty()) {
        auto& front = actor->pending_sends.front();
        if (front.expires_at_us <= now_us || known_addrs.empty()) {
            if (event_loop_ && front.expiry_timer != io::kInvalidTimerId) {
                event_loop_->cancel_timer(front.expiry_timer);
            }
            actor->pending_sends.pop_front();
            continue;
        }
        if (!front.sink->try_send(known_addrs.front(), front.payload)) {
            break;
        }
        if (event_loop_ && front.expiry_timer != io::kInvalidTimerId) {
            event_loop_->cancel_timer(front.expiry_timer);
        }
        actor->pending_sends.pop_front();
    }

    if (!actor->pending_sends.empty() && !actor->writable_watch_registered) {
        actor->writable_watch_registered = true;
        std::weak_ptr<PeerActor> weak = actor;
        actor->pending_sends.front().sink->notify_on_writable([this, weak]() {
            auto act = weak.lock();
            if (!act || shutdown_) return;
            act->writable_watch_registered = false;
            flush_pending_sends(act);
        });
    }
}

void RemoteMap::get_remote_info(const base::EndpointId& peer,
                                std::function<void(std::optional<RemoteInfo>)> cb) {
    auto info = remote_info_sync(peer);
    if (event_loop_) {
        event_loop_->post([cb = std::move(cb), info = std::move(info)]() mutable {
            if (cb) cb(std::move(info));
        });
    } else if (cb) {
        cb(std::move(info));
    }
}

std::optional<RemoteInfo> RemoteMap::remote_info_sync(const base::EndpointId& peer) const {
    auto it = actors_.find(peer);
    if (it == actors_.end() || it->second->expired) return std::nullopt;
    return RemoteInfo{peer, it->second->paths.to_remote_addrs()};
}

void RemoteMap::cancel_actor_resources(const std::shared_ptr<PeerActor>& actor) {
    if (event_loop_ && actor->idle_timer != io::kInvalidTimerId) {
        event_loop_->cancel_timer(actor->idle_timer);
        actor->idle_timer = io::kInvalidTimerId;
    }
    if (actor->lookup_in_flight) {
        actor->lookup_handle.cancel();
        actor->lookup_in_flight = false;
    }
    for (auto& pending : actor->pending_sends) {
        if (event_loop_ && pending.expiry_timer != io::kInvalidTimerId) {
            event_loop_->cancel_timer(pending.expiry_timer);
        }
    }
    actor->pending_sends.clear();
}

void RemoteMap::cleanup() {
    retired_actors_.clear();
    for (auto it = actors_.begin(); it != actors_.end();) {
        if (it->second->expired) {
            cancel_actor_resources(it->second);
            it = actors_.erase(it);
        } else {
            ++it;
        }
    }
}

void RemoteMap::shutdown() {
    if (shutdown_) return;
    shutdown_ = true;
    for (auto& [_, actor] : actors_) {
        cancel_actor_resources(actor);
        actor->expired = true;
    }
    actors_.clear();
    retired_actors_.clear();
}

size_t RemoteMap::active_peer_count() const {
    size_t count = 0;
    for (const auto& [_, actor] : actors_) {
        if (!actor->expired) ++count;
    }
    return count;
}

}  // namespace iroh::net
