#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/io/websocket.hpp"
#include "iroh/net/relay_transport/active_relay_actor.hpp"
#include "iroh/net/relay_transport/relay_status.hpp"
#include "iroh/relay/http.hpp"
#include "iroh/relay/relay_map.hpp"

namespace iroh::net::relay_transport {

/// Maximum overall timeout for `RelayActor::close_all_active_relays` (3s).
inline constexpr int64_t kCloseAllRelaysTimeoutMs = 3'000;

/// Default hard cap on concurrent active relay connections managed by `RelayActor`.
inline constexpr size_t kMaxActiveRelays = 64;

/// Configuration for `RelayActor` and `RelayTransport`.
struct RelayActorConfig {
    HomeRelayWatch my_relay{};
    base::SecretKey secret_key{};
    relay::ProtocolVersion min_protocol_version = relay::kOldestProtocolVersion;
    relay::RelayMap relay_map{};
#ifdef __EMSCRIPTEN__
    bool use_query_token = true;
#else
    bool use_query_token = false;
#endif
    bool insecure_skip_verify = false;
    /// If false (default), peer-advertised relay URLs not present in `relay_map` must use
    /// `https`/`wss` and non-private/non-loopback/non-link-local targets (SSRF & cleartext guard).
    bool allow_insecure_peer_relays = false;
    size_t max_active_relays = kMaxActiveRelays;
    size_t key_cache_capacity = relay::kDefaultClientKeyCacheCapacity;
    std::chrono::milliseconds ping_timeout = relay::kPingTimeout;
    size_t recv_queue_capacity = 512;
    size_t send_queue_capacity = 256;
    std::shared_ptr<RelayTransportMetrics> metrics = nullptr;
    std::optional<uint64_t> backoff_seed = std::nullopt;

    // Optional event hooks
    std::function<void(const base::RelayUrl&, const base::EndpointId&)> on_endpoint_gone = {};
    std::function<void(const base::RelayUrl&, relay::StatusCode)> on_relay_status = {};
    std::function<void(const base::RelayUrl&, std::chrono::milliseconds, std::chrono::milliseconds)>
        on_relay_restarting = {};
    std::function<void(const base::RelayUrl&, std::string_view)> on_relay_health = {};
};

/// Coordinates all active relay server connections (`ActiveRelayActor`s).
class RelayActor : public std::enable_shared_from_this<RelayActor> {
public:
    [[nodiscard]] static std::shared_ptr<RelayActor> create(
        io::EventLoop& loop,
        io::WebSocketClient& ws_client,
        RelayActorConfig config,
        std::function<void(RelayRecvDatagram)> on_recv_datagram);

    ~RelayActor();

    RelayActor(const RelayActor&) = delete;
    RelayActor& operator=(const RelayActor&) = delete;

    /// Sets or demotes (`std::nullopt`) the home relay.
    /// Writes `HomeRelayWatch` BEFORE notifying actors to maintain the URL guard.
    void set_home_relay(std::optional<base::RelayUrl> home_url);

    /// Updates the `RelayMap` consulted when starting new relay connections (e.g., auth tokens).
    void update_relay_map(relay::RelayMap new_map);

    /// Non-blocking datagram send. Reuses any open relay with an existing route to
    /// `item.remote_endpoint`, or starts an `ActiveRelayActor` for `item.url`.
    /// Never stalls datagrams to other relays if `item.url` is undialable or full.
    bool send_datagram(RelaySendItem item);

    /// Convenience overload for `send_datagram`.
    bool send(const base::RelayUrl& url,
              const base::EndpointId& remote_endpoint,
              relay::Datagrams datagrams);

    /// Triggers an immediate health check (or forced reconnect) on all active relay connections.
    void check_connections_after_network_change(bool force_reconnect = false);

    /// Reaps any `ActiveRelayActor` that has reached `State::Stopped`.
    void reap_active_relays();

    /// Stops all active relays and invokes `on_done` once every actor finishes (or after
    /// `kCloseAllRelaysTimeoutMs`). Survives already-aborted/cancelled actors cleanly.
    void close_all_active_relays(std::function<void()> on_done = nullptr);

    // Observers
    [[nodiscard]] size_t active_relay_count() const noexcept { return active_relays_.size(); }
    [[nodiscard]] bool has_active_relay(const base::RelayUrl& url) const;
    [[nodiscard]] std::shared_ptr<ActiveRelayActor> get_active_relay(
        const base::RelayUrl& url) const;
    [[nodiscard]] std::vector<base::RelayUrl> active_relay_urls() const;
    [[nodiscard]] const HomeRelayWatch& home_relay_watch() const noexcept {
        return config_.my_relay;
    }
    [[nodiscard]] const std::shared_ptr<RelayTransportMetrics>& metrics() const noexcept {
        return metrics_;
    }
    [[nodiscard]] const relay::RelayMap& relay_map() const noexcept { return config_.relay_map; }
    [[nodiscard]] bool is_closed() const noexcept { return closing_; }

    /// Test helper: injects a pre-built `ActiveRelayActor` for `url` into the active map.
    void register_active_relay_for_test(base::RelayUrl url,
                                        std::shared_ptr<ActiveRelayActor> actor);

private:
    RelayActor(io::EventLoop& loop,
               io::WebSocketClient& ws_client,
               RelayActorConfig config,
               std::function<void(RelayRecvDatagram)> on_recv_datagram);

    std::shared_ptr<ActiveRelayActor> active_relay_handle_for_endpoint(
        const base::RelayUrl& url, const base::EndpointId& remote_endpoint);
    std::shared_ptr<ActiveRelayActor> active_relay_handle(const base::RelayUrl& url);
    std::shared_ptr<ActiveRelayActor> start_active_relay(const base::RelayUrl& url);
    [[nodiscard]] bool is_allowed_peer_relay_url(const base::RelayUrl& url, bool is_home) const;
    void touch_relay_lru(const base::RelayUrl& url);
    void erase_relay_lru(const base::RelayUrl& url);
    bool evict_lru_non_home_relay_if_full();
    void on_child_exit(const base::RelayUrl& url);
    void check_close_all_complete();

    io::EventLoop& loop_;
    io::WebSocketClient& ws_client_;
    RelayActorConfig config_;
    std::shared_ptr<RelayTransportMetrics> metrics_;
    std::function<void(RelayRecvDatagram)> on_recv_datagram_;

    std::map<base::RelayUrl, std::shared_ptr<ActiveRelayActor>> active_relays_;
    std::list<base::RelayUrl> relay_lru_;
    std::map<base::RelayUrl, std::list<base::RelayUrl>::iterator> relay_lru_index_;
    std::vector<std::shared_ptr<ActiveRelayActor>> draining_relays_;
    bool closing_ = false;
    uint64_t home_change_gen_ = 0;
    std::vector<std::function<void()>> close_waiters_;
    io::TimerId close_all_timer_ = io::kInvalidTimerId;
};

}  // namespace iroh::net::relay_transport
