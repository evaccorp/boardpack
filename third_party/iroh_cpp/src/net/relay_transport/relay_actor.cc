#include "iroh/net/relay_transport/relay_actor.hpp"

#include <algorithm>
#include <cctype>
#include <utility>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/relay/http.hpp"

namespace iroh::net::relay_transport {
namespace {

bool is_localhost_domain(std::string_view host) noexcept {
    while (!host.empty() && host.back() == '.') {
        host.remove_suffix(1);
    }
    if (host.empty()) return true;
    std::string lower;
    lower.reserve(host.size());
    for (char c : host) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (lower == "localhost") return true;
    constexpr std::string_view kSuffix = ".localhost";
    return lower.size() > kSuffix.size() &&
           lower.compare(lower.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0;
}

}  // namespace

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
    auto self = shared_from_this();
    if (closing_) {
        return;
    }

    const auto prev = config_.my_relay.get();
    const std::optional<base::RelayUrl> prev_url =
        prev.has_value() ? std::optional<base::RelayUrl>(prev->url) : std::nullopt;
    if (home_url == prev_url) {
        return;
    }

    const uint64_t my_gen = ++home_change_gen_;

    if (home_url.has_value()) {
        ++metrics_->relay_home_change;
        // Write new URL into HomeRelayWatch BEFORE demoting old actors (URL guard discipline).
        config_.my_relay.set(*home_url, RelayConnectionState::connecting());
        if (closing_ || home_change_gen_ != my_gen) {
            return;
        }

        // Copy map values before invoking callbacks/state updates.
        std::vector<std::pair<base::RelayUrl, std::shared_ptr<ActiveRelayActor>>> actors(
            active_relays_.begin(), active_relays_.end());
        for (const auto& [url, actor] : actors) {
            if (closing_ || home_change_gen_ != my_gen) {
                return;
            }
            actor->set_home_relay(url == *home_url);
        }
        if (closing_ || home_change_gen_ != my_gen) {
            return;
        }
        (void)active_relay_handle(*home_url);
    } else {
        config_.my_relay.clear();
        if (closing_ || home_change_gen_ != my_gen) {
            return;
        }
        std::vector<std::shared_ptr<ActiveRelayActor>> actors;
        actors.reserve(active_relays_.size());
        for (const auto& [_, actor] : active_relays_) {
            actors.push_back(actor);
        }
        for (const auto& actor : actors) {
            if (closing_ || home_change_gen_ != my_gen) {
                return;
            }
            actor->set_home_relay(false);
        }
    }
}

void RelayActor::update_relay_map(relay::RelayMap new_map) {
    config_.relay_map = std::move(new_map);
}

bool RelayActor::send_datagram(RelaySendItem item) {
    auto self = shared_from_this();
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
    auto self = shared_from_this();
    if (closing_) {
        return;
    }
    std::vector<std::shared_ptr<ActiveRelayActor>> actors;
    actors.reserve(active_relays_.size());
    for (const auto& [_, actor] : active_relays_) {
        actors.push_back(actor);
    }
    for (const auto& actor : actors) {
        if (closing_) {
            return;
        }
        actor->check_connection(force_reconnect);
    }
}

void RelayActor::reap_active_relays() {
    auto self = shared_from_this();
    for (auto it = active_relays_.begin(); it != active_relays_.end();) {
        if (!it->second || it->second->is_stopped()) {
            erase_relay_lru(it->first);
            it = active_relays_.erase(it);
        } else {
            ++it;
        }
    }

    draining_relays_.erase(
        std::remove_if(draining_relays_.begin(), draining_relays_.end(),
                       [](const std::shared_ptr<ActiveRelayActor>& a) {
                           return !a || a->is_stopped();
                       }),
        draining_relays_.end());

    if (!closing_) {
        if (auto status = config_.my_relay.get()) {
            (void)active_relay_handle(status->url);
        }
    }
}

void RelayActor::close_all_active_relays(std::function<void()> on_done) {
    auto self = shared_from_this();
    if (on_done) {
        close_waiters_.push_back(std::move(on_done));
    }

    if (!closing_) {
        closing_ = true;
        config_.my_relay.clear();
        auto existing = std::move(active_relays_);
        active_relays_.clear();
        relay_lru_.clear();
        relay_lru_index_.clear();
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
    touch_relay_lru(url);
    active_relays_.insert_or_assign(std::move(url), std::move(actor));
}

void RelayActor::touch_relay_lru(const base::RelayUrl& url) {
    auto it = relay_lru_index_.find(url);
    if (it != relay_lru_index_.end()) {
        relay_lru_.splice(relay_lru_.begin(), relay_lru_, it->second);
        return;
    }
    relay_lru_.push_front(url);
    struct LruRollback {
        std::list<base::RelayUrl>& list;
        bool committed = false;
        ~LruRollback() {
            if (!committed) {
                list.pop_front();
            }
        }
    } rollback{relay_lru_};
    auto [ins_it, inserted] = relay_lru_index_.emplace(url, relay_lru_.begin());
    (void)ins_it;
    if (inserted) {
        rollback.committed = true;
    }
}

void RelayActor::erase_relay_lru(const base::RelayUrl& url) {
    auto it = relay_lru_index_.find(url);
    if (it != relay_lru_index_.end()) {
        relay_lru_.erase(it->second);
        relay_lru_index_.erase(it);
    }
}

bool RelayActor::evict_lru_non_home_relay_if_full() {
    auto self = shared_from_this();
    const size_t cap = std::max<size_t>(1, config_.max_active_relays);
    auto reap_stopped = [this]() {
        for (auto it = active_relays_.begin(); it != active_relays_.end();) {
            if (!it->second || it->second->is_stopped()) {
                erase_relay_lru(it->first);
                it = active_relays_.erase(it);
            } else {
                ++it;
            }
        }
        draining_relays_.erase(
            std::remove_if(draining_relays_.begin(), draining_relays_.end(),
                           [](const std::shared_ptr<ActiveRelayActor>& a) {
                               return !a || a->is_stopped();
                           }),
            draining_relays_.end());
    };

    reap_stopped();
    if (active_relays_.size() + draining_relays_.size() < cap) {
        return true;
    }

    while (active_relays_.size() + draining_relays_.size() >= cap && !draining_relays_.empty()) {
        auto oldest = draining_relays_.front();
        draining_relays_.erase(draining_relays_.begin());
        if (oldest && !oldest->is_stopped()) {
            oldest->abort();
        }
        if (closing_) {
            return false;
        }
        reap_stopped();
    }
    if (active_relays_.size() + draining_relays_.size() < cap) {
        return true;
    }

    const auto home_status = config_.my_relay.get();
    for (auto rit = relay_lru_.rbegin(); rit != relay_lru_.rend(); ++rit) {
        const base::RelayUrl candidate = *rit;
        if (home_status.has_value() && home_status->url == candidate) {
            continue;
        }
        auto map_it = active_relays_.find(candidate);
        if (map_it == active_relays_.end()) {
            continue;
        }
        auto victim = std::move(map_it->second);
        active_relays_.erase(map_it);
        erase_relay_lru(candidate);
        if (victim && !victim->is_stopped()) {
            draining_relays_.push_back(victim);
            victim->stop();
        }
        if (closing_) {
            return false;
        }
        reap_stopped();
        while (active_relays_.size() + draining_relays_.size() >= cap &&
               !draining_relays_.empty()) {
            auto oldest = draining_relays_.front();
            draining_relays_.erase(draining_relays_.begin());
            if (oldest && !oldest->is_stopped()) {
                oldest->abort();
            }
            if (closing_) {
                return false;
            }
            reap_stopped();
        }
        return active_relays_.size() + draining_relays_.size() < cap;
    }
    return active_relays_.size() + draining_relays_.size() < cap;
}

bool RelayActor::is_allowed_peer_relay_url(const base::RelayUrl& url, bool is_home) const {
    if (!relay::is_safe_relay_url(url)) {
        return false;
    }
    if (relay::relay_ws_url(url).is_err()) {
        return false;
    }
    if (config_.min_protocol_version >= relay::ProtocolVersion::V3 &&
        !url.signature_canonical().has_value()) {
        return false;
    }
    if (config_.allow_insecure_peer_relays || is_home || config_.relay_map.contains(url)) {
        return true;
    }
    const std::string_view scheme = url.scheme();
    if (scheme != "https" && scheme != "wss") {
        return false;
    }
    switch (url.host_kind()) {
        case base::HostKind::Domain:
            return !is_localhost_domain(url.host()) && !base::host_ends_in_number(url.host());
        case base::HostKind::Ipv4: {
            auto ip = base::Ipv4Addr::parse(url.host());
            return ip.is_ok() && !base::is_disallowed_ipv4(ip.value());
        }
        case base::HostKind::Ipv6: {
            auto ip = base::Ipv6Addr::parse(url.host());
            return ip.is_ok() && !base::is_disallowed_ipv6(ip.value());
        }
    }
    return false;
}

std::shared_ptr<ActiveRelayActor> RelayActor::active_relay_handle_for_endpoint(
    const base::RelayUrl& url, const base::EndpointId& remote_endpoint) {
    auto it = active_relays_.find(url);
    if (it != active_relays_.end() && it->second && !it->second->is_stopped()) {
        touch_relay_lru(url);
        return it->second;
    }

    // Only reuse an existing cross-relay route if that relay is trusted (home relay or
    // explicitly configured in `relay_map`), preventing untrusted third-party relays from
    // hijacking outbound traffic via spoofed `remote_endpoint_id` frames.
    for (const auto& [existing_url, actor] : active_relays_) {
        if (!actor || actor->is_stopped()) {
            continue;
        }
        const bool is_trusted = actor->is_home_relay() || config_.relay_map.contains(existing_url);
        if (is_trusted && actor->has_endpoint_route(remote_endpoint)) {
            touch_relay_lru(existing_url);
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
        touch_relay_lru(url);
        return it->second;
    }
    auto handle = start_active_relay(url);
    return handle;
}

std::shared_ptr<ActiveRelayActor> RelayActor::start_active_relay(const base::RelayUrl& url) {
    const auto home_status = config_.my_relay.get();
    const bool is_home = home_status.has_value() && home_status->url == url;

    if (!is_allowed_peer_relay_url(url, is_home)) {
        return nullptr;
    }
    const bool has_space = evict_lru_non_home_relay_if_full();
    if (closing_) {
        return nullptr;
    }
    if (auto it = active_relays_.find(url);
        it != active_relays_.end() && it->second && !it->second->is_stopped()) {
        touch_relay_lru(url);
        return it->second;
    }
    if (!has_space) {
        return nullptr;
    }

    const bool in_relay_map = config_.relay_map.contains(url);
    std::optional<std::string> auth_token;
    if (auto cfg = config_.relay_map.get(url); cfg.has_value() && cfg->url == url) {
        auth_token = cfg->auth_token;
    }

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
        .block_private_ips = (!config_.allow_insecure_peer_relays && !is_home && !in_relay_map),
        .key_cache_capacity = config_.key_cache_capacity,
        .ping_timeout = config_.ping_timeout,
        .is_home_relay = is_home,
        .my_relay = config_.my_relay,
        .metrics = metrics_,
        .callbacks = std::move(callbacks),
        .backoff_seed = config_.backoff_seed,
    };

    auto actor = ActiveRelayActor::create(loop_, ws_client_, std::move(opts));
    touch_relay_lru(url);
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
        erase_relay_lru(url);
        active_relays_.erase(it);
    }
    draining_relays_.erase(
        std::remove_if(draining_relays_.begin(), draining_relays_.end(),
                       [](const std::shared_ptr<ActiveRelayActor>& a) {
                           return !a || a->is_stopped();
                       }),
        draining_relays_.end());
    // Ensure home relay stays alive if the home relay itself exited unexpectedly.
    if (auto status = config_.my_relay.get()) {
        if (status->url == url && !has_active_relay(status->url)) {
            (void)active_relay_handle(status->url);
        }
    }
}

void RelayActor::check_close_all_complete() {
    auto self = shared_from_this();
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
