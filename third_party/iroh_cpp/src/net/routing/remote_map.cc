#include "iroh/net/routing/remote_map.hpp"

#include <algorithm>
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

struct RemoteMap::State : public std::enable_shared_from_this<RemoteMap::State> {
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
        size_t in_flight_sends = 0;
        uint64_t watch_gen = 0;
        bool writable_watch_registered = false;
        bool in_lru = false;
        std::list<base::EndpointId>::iterator lru_it;
    };

    io::EventLoop* event_loop = nullptr;
    AddressLookupServices* address_lookup = nullptr;
    BiasedRttPathSelector path_selector;
    size_t max_peers = kMaxRemoteActors;
    uint64_t next_generation = 1;
    bool shutdown = false;
    std::map<base::EndpointId, std::shared_ptr<PeerActor>> actors;
    std::list<base::EndpointId> lru_order;

    State(io::EventLoop* loop,
          AddressLookupServices* lookup,
          BiasedRttPathSelector selector,
          size_t peer_cap)
        : event_loop(loop),
          address_lookup(lookup),
          path_selector(std::move(selector)),
          max_peers(std::max<size_t>(1, peer_cap)) {}

    void erase_from_lru(const std::shared_ptr<PeerActor>& actor) {
        if (actor && actor->in_lru) {
            lru_order.erase(actor->lru_it);
            actor->in_lru = false;
        }
    }

    void touch_lru(const std::shared_ptr<PeerActor>& actor) {
        if (!actor || actor->expired) return;
        if (actor->in_lru) {
            lru_order.splice(lru_order.begin(), lru_order, actor->lru_it);
        } else {
            lru_order.push_front(actor->id);
            actor->lru_it = lru_order.begin();
            actor->in_lru = true;
        }
    }

    void cancel_actor_resources(const std::shared_ptr<PeerActor>& actor) {
        if (!actor) return;
        if (event_loop && actor->idle_timer != io::kInvalidTimerId) {
            event_loop->cancel_timer(actor->idle_timer);
            actor->idle_timer = io::kInvalidTimerId;
        }
        if (actor->lookup_in_flight) {
            actor->lookup_in_flight = false;
            auto handle = std::move(actor->lookup_handle);
            actor->lookup_handle = ResolveHandle{};
            handle.cancel();
        }
        auto pending = std::move(actor->pending_sends);
        actor->pending_sends.clear();
        ++actor->watch_gen;
        actor->writable_watch_registered = false;
        for (auto& item : pending) {
            if (event_loop && item.expiry_timer != io::kInvalidTimerId) {
                event_loop->cancel_timer(item.expiry_timer);
            }
        }
    }

    void evict_actor(const base::EndpointId& id, const std::shared_ptr<PeerActor>& actor) {
        if (!actor) return;
        actor->expired = true;
        cancel_actor_resources(actor);
        erase_from_lru(actor);
        auto it = actors.find(id);
        if (it != actors.end() && it->second == actor) {
            actors.erase(it);
        }
    }

    void evict_lru_if_full() {
        std::vector<std::shared_ptr<PeerActor>> to_fail;
        while (actors.size() >= max_peers && !lru_order.empty()) {
            // Prefer evicting an idle peer without pending lookups/waiters/sends.
            std::shared_ptr<PeerActor> victim;
            for (auto rit = lru_order.rbegin(); rit != lru_order.rend(); ++rit) {
                auto it = actors.find(*rit);
                if (it == actors.end()) continue;
                const auto& cand = it->second;
                if (cand->expired ||
                    (!cand->lookup_in_flight && cand->paths.resolve_requests_empty() &&
                     cand->pending_sends.empty())) {
                    victim = cand;
                    break;
                }
            }
            if (!victim) {
                // Every peer is busy; evict the oldest entry to strictly uphold the memory cap.
                auto it = actors.find(lru_order.back());
                if (it == actors.end()) {
                    lru_order.pop_back();
                    continue;
                }
                victim = it->second;
            }
            const base::EndpointId victim_id = victim->id;
            evict_actor(victim_id, victim);
            if (!victim->paths.resolve_requests_empty()) {
                to_fail.push_back(std::move(victim));
            }
        }
        for (auto& victim : to_fail) {
            victim->paths.fail_pending_resolve_requests(AddressLookupFailed{});
        }
    }

    void arm_idle_timer(const std::shared_ptr<PeerActor>& actor) {
        if (!event_loop || shutdown || !actor || actor->expired) return;
        if (actor->idle_timer != io::kInvalidTimerId) {
            event_loop->cancel_timer(actor->idle_timer);
            actor->idle_timer = io::kInvalidTimerId;
        }
        std::weak_ptr<State> weak_state = weak_from_this();
        std::weak_ptr<PeerActor> weak_actor = actor;
        actor->idle_timer = event_loop->schedule_after(
            kRemoteActorMaxIdleTimeoutMs, [weak_state, weak_actor]() {
                auto st = weak_state.lock();
                auto act = weak_actor.lock();
                if (!st || st->shutdown || !act || act->expired) return;
                act->idle_timer = io::kInvalidTimerId;
                // Pending address lookups, resolve waiters, or sends keep the actor alive.
                if (act->lookup_in_flight || !act->paths.resolve_requests_empty() ||
                    !act->pending_sends.empty()) {
                    st->arm_idle_timer(act);
                    return;
                }
                // Auto-evict immediately on idle expiry so actors_ never grows unboundedly.
                st->evict_actor(act->id, act);
            });
    }

    void touch_activity(const std::shared_ptr<PeerActor>& actor) {
        if (!actor || actor->expired || shutdown) return;
        touch_lru(actor);
        if (!event_loop) return;
        actor->last_activity_us = event_loop->now_monotonic_us();
        arm_idle_timer(actor);
    }

    std::shared_ptr<PeerActor> get_or_start_actor(const base::EndpointId& id) {
        auto it = actors.find(id);
        if (it != actors.end()) {
            if (!it->second->expired) {
                touch_lru(it->second);
                return it->second;
            }
            evict_actor(id, it->second);
        }

        while (actors.size() >= max_peers) {
            evict_lru_if_full();
            if (shutdown) {
                return nullptr;
            }
            if (auto it2 = actors.find(id); it2 != actors.end()) {
                if (!it2->second->expired) {
                    touch_lru(it2->second);
                    return it2->second;
                }
                evict_actor(id, it2->second);
            }
            if (lru_order.empty()) {
                break;
            }
        }

        auto actor = std::make_shared<PeerActor>();
        actor->generation = next_generation++;
        actor->id = id;
        actor->last_activity_us = event_loop ? event_loop->now_monotonic_us() : 0;
        actors[id] = actor;
        touch_lru(actor);
        arm_idle_timer(actor);
        return actor;
    }

    void start_lookup_if_needed(const std::shared_ptr<PeerActor>& actor) {
        if (!actor || actor->lookup_in_flight || actor->expired || shutdown) return;
        if (!address_lookup || address_lookup->empty()) {
            actor->paths.address_lookup_finished(
                Result<void, AddressLookupFailed>::err(AddressLookupFailed{}));
            return;
        }

        actor->lookup_in_flight = true;
        std::weak_ptr<State> weak_state = weak_from_this();
        std::weak_ptr<PeerActor> weak_actor = actor;
        ResolveHandle handle = address_lookup->resolve(
            actor->id,
            [weak_state, weak_actor](AddressLookupItem item) {
                auto st = weak_state.lock();
                auto act = weak_actor.lock();
                if (!st || st->shutdown || !act || act->expired) return;
                const int64_t now = st->event_loop ? st->event_loop->now_monotonic_us() : 0;
                st->touch_activity(act);
                act->paths.insert_multiple(item.endpoint_info.addrs(),
                                           PathSource::address_lookup(item.provenance), now);
            },
            [weak_state, weak_actor](Result<void, AddressLookupFailed> result) {
                auto st = weak_state.lock();
                auto act = weak_actor.lock();
                if (!st || st->shutdown || !act || act->expired) return;
                act->lookup_in_flight = false;
                act->lookup_handle = ResolveHandle{};
                st->touch_activity(act);
                act->paths.address_lookup_finished(std::move(result));
            });

        if (shutdown || actor->expired || !actor->lookup_in_flight) {
            handle.cancel();
            return;
        }
        actor->lookup_handle = std::move(handle);
    }

    void register_writable_watch(const std::shared_ptr<PeerActor>& actor) {
        if (shutdown || !actor || actor->expired || actor->pending_sends.empty() ||
            actor->writable_watch_registered) {
            return;
        }
        auto sink = actor->pending_sends.front().sink;
        if (!sink) {
            return;
        }
        actor->writable_watch_registered = true;
        const uint64_t gen = ++actor->watch_gen;
        std::weak_ptr<State> weak_state = weak_from_this();
        std::weak_ptr<PeerActor> weak_actor = actor;
        const bool registered = sink->notify_on_writable([weak_state, weak_actor, gen]() {
            auto st = weak_state.lock();
            auto act = weak_actor.lock();
            if (!st || st->shutdown || !act || act->expired || act->watch_gen != gen) return;
            act->writable_watch_registered = false;
            st->flush_pending_sends(act);
        });
        if (!registered && !shutdown && !actor->expired && actor->watch_gen == gen) {
            actor->writable_watch_registered = false;
        }
    }

    void flush_pending_sends(const std::shared_ptr<PeerActor>& actor) {
        auto self = shared_from_this();
        if (shutdown || !actor || actor->expired || actor->pending_sends.empty()) return;
        const int64_t now_us = event_loop ? event_loop->now_monotonic_us() : 0;
        auto known_addrs = actor->paths.addrs();

        while (!shutdown && !actor->expired && !actor->pending_sends.empty()) {
            // Pop before calling into virtual sink->try_send() so reentrant shutdown/mutation
            // can never invalidate a reference into `actor->pending_sends`.
            PendingInitialSend item = std::move(actor->pending_sends.front());
            actor->pending_sends.pop_front();

            if (item.expires_at_us <= now_us || known_addrs.empty() || !item.sink) {
                if (event_loop && item.expiry_timer != io::kInvalidTimerId) {
                    event_loop->cancel_timer(item.expiry_timer);
                }
                continue;
            }

            ++actor->in_flight_sends;
            struct InFlightGuard {
                size_t& count;
                ~InFlightGuard() { --count; }
            } in_flight_guard{actor->in_flight_sends};

            const bool sent = item.sink->try_send(known_addrs.front(), item.payload);
            if (shutdown || actor->expired) {
                if (event_loop && item.expiry_timer != io::kInvalidTimerId) {
                    event_loop->cancel_timer(item.expiry_timer);
                }
                return;
            }
            if (sent) {
                if (event_loop && item.expiry_timer != io::kInvalidTimerId) {
                    event_loop->cancel_timer(item.expiry_timer);
                }
                continue;
            }

            // Still congested: restore item at the front and break.
            actor->pending_sends.push_front(std::move(item));
            break;
        }

        if (!shutdown && !actor->expired && !actor->pending_sends.empty()) {
            register_writable_watch(actor);
        }
    }
};

RemoteMap::RemoteMap(io::EventLoop* event_loop,
                     AddressLookupServices* address_lookup,
                     BiasedRttPathSelector path_selector,
                     size_t max_peers)
    : state_(std::make_shared<State>(
          event_loop, address_lookup, std::move(path_selector), max_peers)) {}

RemoteMap::~RemoteMap() {
    shutdown();
}

void RemoteMap::resolve_remote(const base::EndpointAddr& addr,
                               std::function<void(Result<void, AddressLookupFailed>)> cb) {
    auto st = state_;
    if (!st || st->shutdown) {
        if (cb) cb(Result<void, AddressLookupFailed>::err(AddressLookupFailed{}));
        return;
    }
    auto actor = st->get_or_start_actor(addr.id);
    if (!actor || st->shutdown) {
        if (cb) cb(Result<void, AddressLookupFailed>::err(AddressLookupFailed{}));
        return;
    }
    const int64_t now = st->event_loop ? st->event_loop->now_monotonic_us() : 0;
    st->touch_activity(actor);

    if (!addr.addrs.empty()) {
        std::vector<base::TransportAddr> list(addr.addrs.begin(), addr.addrs.end());
        actor->paths.insert_multiple(list, PathSource::app(), now);
        if (st->shutdown || actor->expired) {
            if (cb) cb(Result<void, AddressLookupFailed>::err(AddressLookupFailed{}));
            return;
        }
    }

    if (!actor->paths.empty()) {
        actor->paths.resolve_remote(std::move(cb));
        return;
    }

    actor->paths.resolve_remote(std::move(cb));
    if (!st->shutdown && !actor->expired) {
        st->start_lookup_if_needed(actor);
    }
}

void RemoteMap::insert_open_path(const base::EndpointId& peer,
                                 const base::TransportAddr& addr,
                                 const PathSource& source) {
    auto st = state_;
    if (!st || st->shutdown) return;
    auto actor = st->get_or_start_actor(peer);
    if (!actor || st->shutdown) return;
    const int64_t now = st->event_loop ? st->event_loop->now_monotonic_us() : 0;
    st->touch_activity(actor);
    actor->paths.insert_open_path(addr, source, now);
}

void RemoteMap::abandoned_path(const base::EndpointId& peer, const base::TransportAddr& addr) {
    auto st = state_;
    if (!st || st->shutdown) return;
    auto it = st->actors.find(peer);
    if (it == st->actors.end() || it->second->expired) return;
    const int64_t now = st->event_loop ? st->event_loop->now_monotonic_us() : 0;
    st->touch_activity(it->second);
    it->second->paths.abandoned_path(addr, now);
}

void RemoteMap::send_initial(const base::EndpointId& peer,
                             std::vector<uint8_t> payload,
                             std::shared_ptr<InitialPacketSink> sink) {
    auto st = state_;
    if (!st || st->shutdown || !sink) return;
    auto actor = st->get_or_start_actor(peer);
    if (!actor || st->shutdown) return;
    st->touch_activity(actor);

    auto known_addrs = actor->paths.addrs();
    if (known_addrs.empty()) {
        return;
    }

    // Fast path: if no backlog or in-flight send, try immediate non-blocking send.
    if (actor->pending_sends.empty() && actor->in_flight_sends == 0) {
        ++actor->in_flight_sends;
        struct InFlightGuard {
            size_t& count;
            ~InFlightGuard() { --count; }
        } in_flight_guard{actor->in_flight_sends};
        if (sink->try_send(known_addrs.front(), payload)) {
            return;
        }
    }
    // Re-check liveness in case sink->try_send() reentrantly triggered shutdown/eviction.
    if (st->shutdown || actor->expired) {
        return;
    }

    // Bounded pending work: drop excess initial sends above kMaxPendingInitialSends (16).
    if (actor->pending_sends.size() + actor->in_flight_sends >= kMaxPendingInitialSends) {
        return;
    }

    const int64_t now_us = st->event_loop ? st->event_loop->now_monotonic_us() : 0;
    State::PendingInitialSend item;
    item.payload = std::move(payload);
    item.sink = std::move(sink);
    item.expires_at_us = saturating_add_i64(now_us, kInitialSendExpiryMs * 1000);

    std::weak_ptr<State> weak_state = st;
    std::weak_ptr<State::PeerActor> weak_actor = actor;
    if (st->event_loop) {
        item.expiry_timer = st->event_loop->schedule_after(
            kInitialSendExpiryMs, [weak_state, weak_actor]() {
                auto locked = weak_state.lock();
                auto act = weak_actor.lock();
                if (!locked || locked->shutdown || !act || act->expired) return;
                const std::shared_ptr<InitialPacketSink> old_front_sink =
                    act->pending_sends.empty() ? nullptr : act->pending_sends.front().sink;
                const int64_t cur_us = locked->event_loop->now_monotonic_us();
                bool popped_head = false;
                while (!act->pending_sends.empty() &&
                       act->pending_sends.front().expires_at_us <= cur_us) {
                    if (act->pending_sends.front().expiry_timer != io::kInvalidTimerId) {
                        locked->event_loop->cancel_timer(act->pending_sends.front().expiry_timer);
                    }
                    act->pending_sends.pop_front();
                    popped_head = true;
                }
                if (popped_head) {
                    const std::shared_ptr<InitialPacketSink> new_front_sink =
                        act->pending_sends.empty() ? nullptr : act->pending_sends.front().sink;
                    if (new_front_sink != old_front_sink || act->pending_sends.empty()) {
                        ++act->watch_gen;
                        act->writable_watch_registered = false;
                        if (!act->pending_sends.empty()) {
                            locked->register_writable_watch(act);
                        }
                    }
                }
            });
    }

    actor->pending_sends.push_back(std::move(item));
    st->register_writable_watch(actor);
}

void RemoteMap::get_remote_info(const base::EndpointId& peer,
                                std::function<void(std::optional<RemoteInfo>)> cb) {
    auto info = remote_info_sync(peer);
    if (state_ && state_->event_loop) {
        state_->event_loop->post([cb = std::move(cb), info = std::move(info)]() mutable {
            if (cb) cb(std::move(info));
        });
    } else if (cb) {
        cb(std::move(info));
    }
}

std::optional<RemoteInfo> RemoteMap::remote_info_sync(const base::EndpointId& peer) const {
    if (!state_ || state_->shutdown) return std::nullopt;
    auto it = state_->actors.find(peer);
    if (it == state_->actors.end() || it->second->expired) return std::nullopt;
    return RemoteInfo{peer, it->second->paths.to_remote_addrs()};
}

void RemoteMap::cleanup() {
    auto st = state_;
    if (!st || st->shutdown) return;
    for (auto it = st->actors.begin(); it != st->actors.end();) {
        if (it->second->expired) {
            st->cancel_actor_resources(it->second);
            st->erase_from_lru(it->second);
            it = st->actors.erase(it);
        } else {
            ++it;
        }
    }
}

void RemoteMap::shutdown() {
    auto st = state_;
    if (!st || st->shutdown) return;
    st->shutdown = true;
    auto existing = std::move(st->actors);
    st->actors.clear();
    st->lru_order.clear();
    for (auto& [_, actor] : existing) {
        actor->expired = true;
        actor->in_lru = false;
        st->cancel_actor_resources(actor);
    }
    for (auto& [_, actor] : existing) {
        actor->paths.fail_pending_resolve_requests(AddressLookupFailed{});
    }
}

const BiasedRttPathSelector& RemoteMap::path_selector() const noexcept {
    return state_->path_selector;
}

size_t RemoteMap::active_peer_count() const {
    if (!state_) return 0;
    size_t count = 0;
    for (const auto& [_, actor] : state_->actors) {
        if (!actor->expired) ++count;
    }
    return count;
}

size_t RemoteMap::stored_peer_count() const {
    return state_ ? state_->actors.size() : 0;
}

}  // namespace iroh::net
