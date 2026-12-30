#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/base/result.hpp"
#include "iroh/dns/endpoint_info.hpp"
#include "iroh/endpoint/config.hpp"
#include "iroh/endpoint/connection.hpp"
#include "iroh/endpoint/hooks.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/io/http_client.hpp"
#include "iroh/io/websocket.hpp"
#include "iroh/net/discovery/address_lookup.hpp"
#include "iroh/net/net_report/net_report.hpp"
#include "iroh/net/relay_transport/relay_status.hpp"
#include "iroh/net/routing/biased_rtt_path_selector.hpp"
#include "iroh/net/routing/remote_map.hpp"
#include "iroh/net/routing/test_transport.hpp"
#include "iroh/quic/endpoint_engine.hpp"
#include "iroh/quic/transport_config.hpp"
#include "iroh/relay/http.hpp"
#include "iroh/relay/relay_map.hpp"

namespace iroh::endpoint {

namespace detail {
struct EndpointCore;
}  // namespace detail

class Endpoint;

/// Fluent builder for configuring and binding a cooperative single-threaded `Endpoint`.
class EndpointBuilder {
public:
    explicit EndpointBuilder(Preset preset = Preset::Minimal);

    EndpointBuilder& secret_key(base::SecretKey key);
    EndpointBuilder& alpns(std::vector<std::vector<uint8_t>> alpns);
    EndpointBuilder& relay_mode(RelayMode mode);
    EndpointBuilder& min_relay_protocol_version(relay::ProtocolVersion version);
    EndpointBuilder& address_lookup(std::shared_ptr<net::AddressLookup> service);
    EndpointBuilder& addr_filter(dns::AddrFilter filter);
    EndpointBuilder& user_data_for_address_lookup(std::optional<dns::UserData> user_data);
    EndpointBuilder& transport_config(quic::QuicTransportConfig config);
    EndpointBuilder& path_selector(net::BiasedRttPathSelector selector);
    EndpointBuilder& hooks(std::shared_ptr<EndpointHooks> hook);
    EndpointBuilder& hooks(EndpointHookCallbacks callbacks);
    EndpointBuilder& net_report_config(net::net_report::NetReportConfig config);
    EndpointBuilder& add_custom_transport(std::shared_ptr<net::TestTransport> transport);
    EndpointBuilder& use_query_token(bool enable);
    EndpointBuilder& insecure_skip_verify(bool enable);
    EndpointBuilder& incoming_filter(quic::IncomingFilter filter);

    /// Binds the `Endpoint` onto the supplied cooperative `EventLoop`, `HttpClient`, and
    /// `WebSocketClient` (which must outlive the endpoint until `close()` finishes).
    [[nodiscard]] Result<Endpoint, Error> bind(io::EventLoop& loop,
                                               io::HttpClient& http_client,
                                               io::WebSocketClient& ws_client);

private:
    Preset preset_ = Preset::Minimal;
    std::optional<base::SecretKey> secret_key_;
    std::vector<std::vector<uint8_t>> alpns_;
    std::optional<RelayMode> relay_mode_;
    relay::ProtocolVersion min_relay_protocol_version_ = relay::kOldestProtocolVersion;
    std::vector<std::shared_ptr<net::AddressLookup>> address_lookups_;
    std::optional<dns::AddrFilter> addr_filter_;
    std::optional<dns::UserData> user_data_;
    quic::QuicTransportConfig transport_config_;
    net::BiasedRttPathSelector path_selector_;
    std::vector<std::shared_ptr<EndpointHooks>> hooks_;
    net::net_report::NetReportConfig net_report_config_;
    std::vector<std::shared_ptr<net::TestTransport>> custom_transports_;
#ifdef __EMSCRIPTEN__
    bool use_query_token_ = true;
#else
    bool use_query_token_ = false;
#endif
    bool insecure_skip_verify_ = false;
    quic::IncomingFilter incoming_filter_;
};

/// Single-threaded cooperative iroh peer-to-peer QUIC endpoint (`iroh::Endpoint`).
///
/// Works identically across native Windows/Linux/macOS, `wasm32-emscripten` browsers, and
/// deterministic `MockEventLoop` tests. Copyable handle backed by shared internal state.
class Endpoint {
public:
    Endpoint() = default;
    explicit Endpoint(std::shared_ptr<detail::EndpointCore> core);

    [[nodiscard]] static EndpointBuilder builder(Preset preset = Preset::Minimal) {
        return EndpointBuilder(preset);
    }

    [[nodiscard]] static Result<Endpoint, Error> bind(Preset preset,
                                                      io::EventLoop& loop,
                                                      io::HttpClient& http_client,
                                                      io::WebSocketClient& ws_client) {
        return EndpointBuilder(preset).bind(loop, http_client, ws_client);
    }

    [[nodiscard]] bool valid() const noexcept { return core_ != nullptr; }

    // --- Identity & Addressing ---
    [[nodiscard]] const base::EndpointId& id() const noexcept;
    [[nodiscard]] const base::SecretKey& secret_key() const noexcept;
    [[nodiscard]] base::EndpointAddr addr() const;

    uint64_t watch_addr(std::function<void(const base::EndpointAddr&)> cb) const;
    void unwatch_addr(uint64_t watcher_id) const;

    // --- Online & Relay Management ---
    [[nodiscard]] bool is_online() const;

    /// Invokes `cb` once the endpoint has a connected home relay (or immediately if already
    /// online, or if previously online prior to `close()`). Remains pending if closed before
    /// ever coming online.
    void online(std::function<void()> cb) const;

    [[nodiscard]] std::optional<net::relay_transport::RelayStatus> home_relay_status() const;
    uint64_t watch_home_relay_status(
        std::function<void(const std::optional<net::relay_transport::RelayStatus>&)> cb) const;
    void unwatch_home_relay_status(uint64_t watcher_id) const;

    /// Adds or replaces a relay server in the endpoint's relay map and triggers a fresh
    /// net_report probe. Returns the previous `RelayConfig` if replaced, or `nullopt` if closed.
    std::optional<relay::RelayConfig> insert_relay(base::RelayUrl url, relay::RelayConfig config);
    std::optional<relay::RelayConfig> add_relay(base::RelayUrl url, relay::RelayConfig config) {
        return insert_relay(std::move(url), std::move(config));
    }

    /// Removes `url` from the endpoint's relay map, demoting it immediately if it was the home
    /// relay, and triggers a fresh net_report probe. Returns removed config, or `nullopt`.
    std::optional<relay::RelayConfig> remove_relay(const base::RelayUrl& url);

    /// Replaces the entire relay map and triggers a fresh net_report probe.
    void set_relay_map(relay::RelayMap new_map);
    [[nodiscard]] relay::RelayMap relay_map() const;

    // --- Connecting & Accepting ---
    void connect(const base::EndpointAddr& addr,
                 std::span<const uint8_t> alpn,
                 std::function<void(Result<Connection, ConnectError>)> cb);
    void connect(const base::EndpointAddr& addr,
                 std::string_view alpn,
                 std::function<void(Result<Connection, ConnectError>)> cb);
    void connect(const base::EndpointId& peer_id,
                 std::span<const uint8_t> alpn,
                 std::function<void(Result<Connection, ConnectError>)> cb);
    void connect(const base::EndpointId& peer_id,
                 std::string_view alpn,
                 std::function<void(Result<Connection, ConnectError>)> cb);

    void connect_with_opts(const base::EndpointAddr& addr,
                           std::span<const uint8_t> alpn,
                           ConnectOptions opts,
                           std::function<void(Result<Connection, ConnectError>)> cb);
    void connect_with_opts(const base::EndpointId& peer_id,
                           std::span<const uint8_t> alpn,
                           ConnectOptions opts,
                           std::function<void(Result<Connection, ConnectError>)> cb);

    /// Accepts the next incoming peer connection, or delivers `std::nullopt` once closed.
    void accept(std::function<void(std::optional<Incoming>)> cb);

    /// Returns the number of non-closed incoming connections queued or in-flight to `accept()`.
    [[nodiscard]] size_t pending_incoming_count() const noexcept;

    /// Installs an `IncomingFilter` (`Accept`, `AcceptZeroRtt`, `Retry`, `Reject`, `Ignore`).
    void set_incoming_filter(quic::IncomingFilter filter);

    /// Updates supported server ALPNs (no-op if closed).
    Result<void, Error> set_alpns(std::vector<std::vector<uint8_t>> alpns);

    // --- Diagnostics, Discovery, Metrics ---
    [[nodiscard]] std::optional<net::net_report::Report> net_report() const;
    uint64_t watch_net_report(
        std::function<void(const net::net_report::Report&)> cb) const;
    void unwatch_net_report(uint64_t watcher_id) const;
    void trigger_net_report(bool is_major = true);

    [[nodiscard]] std::optional<net::RemoteInfo> remote_info(
        const base::EndpointId& peer_id) const;
    void set_user_data_for_address_lookup(std::optional<dns::UserData> user_data);
    void network_change();
    [[nodiscard]] EndpointMetrics metrics() const;

    /// Returns pointer to `AddressLookupServices`, or `nullptr` if the endpoint is closed.
    [[nodiscard]] net::AddressLookupServices* address_lookup();

    // --- Shutdown ---
    void close(std::function<void()> on_done = nullptr);
    [[nodiscard]] bool is_closed() const noexcept;
    void on_closed(std::function<void()> cb) const;

private:
    std::shared_ptr<detail::EndpointCore> core_;
};

}  // namespace iroh::endpoint
