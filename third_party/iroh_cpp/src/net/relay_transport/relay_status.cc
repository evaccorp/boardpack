#include "iroh/net/relay_transport/relay_status.hpp"

#include <algorithm>
#include <utility>

namespace iroh::net::relay_transport {

RelayConnectionFailure::RelayConnectionFailure(Kind kind,
                                               std::string message,
                                               std::optional<std::string> auth_denied_reason)
    : kind_(kind),
      message_(std::move(message)),
      auth_denied_reason_(std::move(auth_denied_reason)) {}

std::shared_ptr<RelayConnectionFailure> RelayConnectionFailure::from_connect_error(
    const relay::ConnectError& err) {
    if (err.kind == relay::ConnectErrorKind::ServerDeniedAuth) {
        std::string reason = (err.handshake_error.has_value() &&
                              !err.handshake_error->denial_reason.empty())
                                 ? err.handshake_error->denial_reason
                                 : err.message;
        return std::make_shared<RelayConnectionFailure>(Kind::AuthDenied, err.message,
                                                        std::move(reason));
    }
    if (err.kind == relay::ConnectErrorKind::NoCommonProtocolVersion) {
        return std::make_shared<RelayConnectionFailure>(Kind::NoCommonProtocolVersion, err.message,
                                                        std::nullopt);
    }
    return std::make_shared<RelayConnectionFailure>(Kind::Other, err.message, std::nullopt);
}

std::shared_ptr<RelayConnectionFailure> RelayConnectionFailure::other(std::string message) {
    return std::make_shared<RelayConnectionFailure>(Kind::Other, std::move(message), std::nullopt);
}

HomeRelayWatch::HomeRelayWatch() : state_(std::make_shared<SharedState>()) {}

void HomeRelayWatch::set(base::RelayUrl url, RelayConnectionState state) {
    update_and_notify(RelayStatus(std::move(url), std::move(state)));
}

void HomeRelayWatch::clear() {
    update_and_notify(std::nullopt);
}

bool HomeRelayWatch::set_status(const base::RelayUrl& url, RelayConnectionState state) {
    if (!state_->current.has_value() || state_->current->url != url) {
        return false;
    }
    RelayStatus next(url, std::move(state));
    if (*state_->current == next) {
        return false;
    }
    update_and_notify(std::move(next));
    return true;
}

std::optional<RelayStatus> HomeRelayWatch::get() const {
    return state_->current;
}

bool HomeRelayWatch::is_online() const {
    return state_->current.has_value() && state_->current->is_connected();
}

uint64_t HomeRelayWatch::subscribe(WatcherCallback cb) const {
    if (!cb) {
        return 0;
    }
    const uint64_t id = state_->next_sub_id++;
    state_->subscribers.push_back(Subscriber{id, std::move(cb)});
    return id;
}

void HomeRelayWatch::unsubscribe(uint64_t id) const {
    if (id == 0) {
        return;
    }
    auto& subs = state_->subscribers;
    subs.erase(
        std::remove_if(subs.begin(), subs.end(), [id](const Subscriber& s) { return s.id == id; }),
        subs.end());
}

uint64_t HomeRelayWatch::wait_online(std::function<void()> on_online) const {
    if (!on_online) {
        return 0;
    }
    if (is_online()) {
        on_online();
        return 0;
    }
    auto id_holder = std::make_shared<uint64_t>(0);
    std::weak_ptr<SharedState> weak_state = state_;
    const uint64_t id = subscribe([weak_state, id_holder, cb = std::move(on_online)](
                                      const std::optional<RelayStatus>& status) mutable {
        if (!status.has_value() || !status->is_connected()) {
            return;
        }
        if (auto st = weak_state.lock()) {
            auto& subs = st->subscribers;
            const uint64_t my_id = *id_holder;
            subs.erase(std::remove_if(subs.begin(), subs.end(),
                                      [my_id](const Subscriber& s) { return s.id == my_id; }),
                       subs.end());
        }
        auto fn = std::move(cb);
        if (fn) {
            fn();
        }
    });
    *id_holder = id;
    return id;
}

void HomeRelayWatch::update_and_notify(std::optional<RelayStatus> next) {
    auto state = state_;
    if (state->current == next) {
        return;
    }
    state->current = std::move(next);
    const uint64_t my_rev = ++state->revision;
    const std::optional<RelayStatus> snapshot = state->current;

    // Snapshot (id, callback) pairs and re-verify subscription membership before each
    // invocation so unsubscribing another watcher from an earlier callback suppresses it.
    std::vector<std::pair<uint64_t, WatcherCallback>> cbs;
    cbs.reserve(state->subscribers.size());
    for (const auto& sub : state->subscribers) {
        cbs.emplace_back(sub.id, sub.cb);
    }
    for (auto& [id, cb] : cbs) {
        if (state->revision != my_rev) {
            break;
        }
        const bool still_subscribed = std::any_of(
            state->subscribers.begin(), state->subscribers.end(),
            [id](const Subscriber& s) { return s.id == id; });
        if (still_subscribed && cb) {
            cb(snapshot);
        }
    }
}

}  // namespace iroh::net::relay_transport
