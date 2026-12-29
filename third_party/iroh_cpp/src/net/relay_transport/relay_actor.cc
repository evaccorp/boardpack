#include "iroh/net/relay_transport/relay_actor.hpp"

#include <algorithm>
#include <utility>

namespace iroh::net::relay_transport {

std::shared_ptr<RelayActor> RelayActor::create(
    io::EventLoop& loop,
    io::WebSocketClient& ws_client,
    RelayActorConfig config,
    std::function<void(RelayRecvDatagram)> on_recv_datagram) {
    return std::shared_ptr<RelayActor>(
        new RelayActor(loop, ws_client, std::move(config), std::move(on_recv_datagram)));
}

RelayActor::RelayActor(io::EventLoop& loop,
                       io::WebSocketClient& ws_client,
                       RelayActorConfig config,
                       std::function<void(RelayRecvDatagram)> on_recv_datagram)
    : loop_(loop),
      ws_client_(ws_client),
      config_(std::move(config)),
      metrics_(config_.metrics ? config_.metrics : std::make_shared<RelayTransportMetrics>()),
      on_recv_datagram_(std::move(on_recv_datagram)) {}

RelayActor::~RelayActor() {
    if (close_all_timer_ != io::kInvalidTimerId) {
        loop_.cancel_timer(close_all_timer_);
        close_all_timer_ = io::kInvalidTimerId;
    }
    for (auto& [_, actor] : active_relays_) {
        if (actor && !actor->is_stopped()) {
            actor->abort();
        }
    }
    for (auto& actor : draining_relays_) {
        if (actor && !actor->is_stopped()) {
            actor->abort();
        }
    }
}

void RelayActor::set_home_relay(std::optional<base::RelayUrl> home_url) {
    if (closing_) {
        return;
    }

    const auto prev = config_.my_relay.get();
    const std::optional<base::RelayUrl> prev_url =
        prev.has_value() ? std::optional<base::RelayUrl>(prev->url) : std::nullopt;
    if (home_url == prev_url) {
        return;
    }

    if (home_url.has_value()) {
        ++metrics_->relay_home_change;
        // Write new URL into HomeRelayWatch BEFORE demoting old actors (URL guard discipline).
        config_.my_relay.set(*home_url, RelayConnectionState::connecting());
        if (closing_) {
            return;
        }

        // Copy map values before invoking callbacks/state updates.
        std::vector<std::pair<base::RelayUrl, std::shared_ptr<ActiveRelayActor>>> actors(
            active_relays_.begin(), active_relays_.end());
        for (const auto& [url, actor] : actors) {
            if (closing_) {
                return;
            }
            actor->set_home_relay(url == *home_url);
        }
        if (closing_) {
            return;
        }
        (void)active_relay_handle(*home_url);
    } else {
        config_.my_relay.clear();
        if (closing_) {
            return;
        }
        std::vector<std::shared_ptr<ActiveRelayActor>> actors;
        actors.reserve(active_relays_.size());
        for (const auto& [_, actor] : active_relays_) {
            actors.push_back(actor);
        }
        for (const auto& actor : actors) {
            actor->set_home_relay(false);
        }
    }
}

void RelayActor::update_relay_map(relay::RelayMap new_map) {
    config_.relay_map = std::move(new_map);
}

bool RelayActor::send_datagram(RelaySendItem item) {
    if (closing_) {
        return false;
    }
    auto handle = active_relay_handle_for_endpoint(item.url, item.remote_endpoint);
    if (!handle) {
        return false;
    }
    return handle->try_send_datagram(std::move(item));
}

bool RelayActor::send(const base::RelayUrl& url,
                      const base::EndpointId& remote_endpoint,
                      relay::Datagrams datagrams) {
    return send_datagram(RelaySendItem{remote_endpoint, url, std::move(datagrams)});
}

void RelayActor::check_connections_after_network_change(bool force_reconnect) {
    if (closing_) {
        return;
    }
    std::vector<std::shared_ptr<ActiveRelayActor>> actors;
    actors.reserve(active_relays_.size());
    for (const auto& [_, actor] : active_relays_) {
        actors.push_back(actor);
    }
    for (const auto& actor : actors) {
        actor->check_connection(force_reconnect);
    }
}

void RelayActor::reap_active_relays() {
    for (auto it = active_relays_.begin(); it != active_relays_.end();) {
        if (!it->second || it->second->is_stopped()) {
            it = active_relays_.erase(it);
        } else {
            ++it;
        }
    }

    if (!closing_) {
        if (auto status = config_.my_relay.get()) {
            (void)active_relay_handle(status->url);
        }
    }
}

void RelayActor::close_all_active_relays(std::function<void()> on_done) {
    if (on_done) {
        close_waiters_.push_back(std::move(on_done));
    }

    if (!closing_) {
        closing_ = true;
        auto existing = std::move(active_relays_);
        active_relays_.clear();
        for (auto& [_, actor] : existing) {
            if (actor) {
                draining_relays_.push_back(actor);
            }
        }
        // Snapshot draining list before calling stop() so synchronous exits don't invalidate iteration.
        auto to_stop = draining_relays_;
        for (const auto& actor : to_stop) {
            if (actor && !actor->is_stopped()) {
                actor->stop();
            }
        }
    }

    check_close_all_complete();

    if (!draining_relays_.empty() && close_all_timer_ == io::kInvalidTimerId) {
        std::weak_ptr<RelayActor> weak = weak_from_this();
        close_all_timer_ = loop_.schedule_after(kCloseAllRelaysTimeoutMs, [weak]() {
            auto self = weak.lock();
            if (!self) {
                return;
            }
            self->close_all_timer_ = io::kInvalidTimerId;
            auto remaining = std::move(self->draining_relays_);
            self->draining_relays_.clear();
            for (const auto& actor : remaining) {
                if (actor && !actor->is_stopped()) {
                    actor->abort();
                }
            }
            self->check_close_all_complete();
        });
    }
}

bool RelayActor::has_active_relay(const base::RelayUrl& url) const {
    return active_relays_.find(url) != active_relays_.end();
}

std::shared_ptr<ActiveRelayActor> RelayActor::get_active_relay(const base::RelayUrl& url) const {
    auto it = active_relays_.find(url);
    if (it == active_relays_.end()) {
        return nullptr;
    }
    return it->second;
}

std::vector<base::RelayUrl> RelayActor::active_relay_urls() const {
    std::vector<base::RelayUrl> out;
    out.reserve(active_relays_.size());
    for (const auto& [url, _] : active_relays_) {
        out.push_back(url);
    }
    return out;
}

void RelayActor::register_active_relay_for_test(base::RelayUrl url,
                                                std::shared_ptr<ActiveRelayActor> actor) {
    active_relays_.insert_or_assign(std::move(url), std::move(actor));
}

std::shared_ptr<ActiveRelayActor> RelayActor::active_relay_handle_for_endpoint(
    const base::RelayUrl& url, const base::EndpointId& remote_endpoint) {
    auto it = active_relays_.find(url);
    if (it != active_relays_.end() && it->second && !it->second->is_stopped()) {
        return it->second;
    }

    // Check if another active relay already knows a route to `remote_endpoint` (non-blocking).
    for (const auto& [existing_url, actor] : active_relays_) {
        if (actor && actor->has_endpoint_route(remote_endpoint)) {
            return actor;
        }
    }

    return active_relay_handle(url);
}

std::shared_ptr<ActiveRelayActor> RelayActor::active_relay_handle(const base::RelayUrl& url) {
    if (closing_) {
        return nullptr;
    }
    auto it = active_relays_.find(url);
    if (it != active_relays_.end() && it->second && !it->second->is_stopped()) {
        return it->second;
    }
    auto handle = start_active_relay(url);
    return handle;
}

std::shared_ptr<ActiveRelayActor> RelayActor::start_active_relay(const base::RelayUrl& url) {
    std::optional<std::string> auth_token;
    if (auto cfg = config_.relay_map.get(url)) {
        auth_token = cfg->auth_token;
    }

    const auto home_status = config_.my_relay.get();
    const bool is_home = home_status.has_value() && home_status->url == url;

    std::weak_ptr<RelayActor> weak = weak_from_this();
    ActiveRelayCallbacks callbacks{};
    callbacks.on_recv_datagram = [weak](RelayRecvDatagram dgram) {
        if (auto self = weak.lock()) {
            auto cb = self->on_recv_datagram_;
            if (cb) {
                cb(std::move(dgram));
            }
        }
    };
    callbacks.on_endpoint_gone = config_.on_endpoint_gone;
    callbacks.on_status = config_.on_relay_status;
    callbacks.on_restarting = config_.on_relay_restarting;
    callbacks.on_health = config_.on_relay_health;
    callbacks.on_exit = [weak](const base::RelayUrl& exited_url) {
        if (auto self = weak.lock()) {
            self->on_child_exit(exited_url);
        }
    };

    ActiveRelayActorOptions opts{
        .url = url,
        .secret_key = config_.secret_key,
        .min_protocol_version = config_.min_protocol_version,
        .auth_token = std::move(auth_token),
        .use_query_token = config_.use_query_token,
        .insecure_skip_verify = config_.insecure_skip_verify,
        .key_cache_capacity = config_.key_cache_capacity,
        .ping_timeout = config_.ping_timeout,
        .is_home_relay = is_home,
        .my_relay = config_.my_relay,
        .metrics = metrics_,
        .callbacks = std::move(callbacks),
        .backoff_seed = config_.backoff_seed,
    };

    auto actor = ActiveRelayActor::create(loop_, ws_client_, std::move(opts));
    active_relays_.insert_or_assign(url, actor);
    actor->start();
    return actor;
}

void RelayActor::on_child_exit(const base::RelayUrl& url) {
    if (closing_) {
        check_close_all_complete();
        return;
    }
    auto it = active_relays_.find(url);
    if (it != active_relays_.end() && it->second && it->second->is_stopped()) {
        active_relays_.erase(it);
    }
    // Ensure home relay stays alive if it exited unexpectedly.
    if (auto status = config_.my_relay.get()) {
        if (!has_active_relay(status->url)) {
            (void)active_relay_handle(status->url);
        }
    }
}

void RelayActor::check_close_all_complete() {
    draining_relays_.erase(
        std::remove_if(draining_relays_.begin(), draining_relays_.end(),
                       [](const std::shared_ptr<ActiveRelayActor>& a) {
                           return !a || a->is_stopped();
                       }),
        draining_relays_.end());

    if (!draining_relays_.empty()) {
        return;
    }

    if (close_all_timer_ != io::kInvalidTimerId) {
        loop_.cancel_timer(close_all_timer_);
        close_all_timer_ = io::kInvalidTimerId;
    }

    auto waiters = std::move(close_waiters_);
    close_waiters_.clear();
    for (auto& cb : waiters) {
        if (cb) {
            cb();
        }
    }
}

}  // namespace iroh::net::relay_transport
