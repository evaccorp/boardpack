#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/net/discovery/address_lookup.hpp"
#include "iroh/net/relay_transport/relay_status.hpp"
#include "iroh/quic/connection.hpp"
#include "iroh/quic/transport_config.hpp"
#include "iroh/relay/relay_map.hpp"

namespace iroh::endpoint {

/// Configuration of relay servers for an `Endpoint` (matching `iroh::RelayMode`).
enum class RelayModeKind {
    Disabled,
    Default,
    Staging,
    Custom,
};

class RelayMode {
public:
    RelayMode() = default;

    [[nodiscard]] static RelayMode disabled() { return RelayMode(RelayModeKind::Disabled, {}); }
    [[nodiscard]] static RelayMode default_mode() { return RelayMode(RelayModeKind::Default, {}); }
    [[nodiscard]] static RelayMode staging() { return RelayMode(RelayModeKind::Staging, {}); }
    [[nodiscard]] static RelayMode custom(relay::RelayMap relay_map) {
        return RelayMode(RelayModeKind::Custom, std::move(relay_map));
    }
    [[nodiscard]] static RelayMode custom_urls(std::vector<base::RelayUrl> urls);

    [[nodiscard]] RelayModeKind kind() const noexcept { return kind_; }
    [[nodiscard]] bool is_disabled() const noexcept { return kind_ == RelayModeKind::Disabled; }

    /// Materializes the `RelayMap` corresponding to this relay mode.
    [[nodiscard]] relay::RelayMap relay_map() const;

    bool operator==(const RelayMode& other) const = default;

private:
    RelayMode(RelayModeKind kind, relay::RelayMap custom_map)
        : kind_(kind), custom_map_(std::move(custom_map)) {}

    RelayModeKind kind_ = RelayModeKind::Disabled;
    relay::RelayMap custom_map_;
};

/// Returns `RelayMode::staging()` when `IROH_FORCE_STAGING_RELAYS` is non-empty,
/// else `RelayMode::default_mode()`.
[[nodiscard]] RelayMode default_relay_mode();

/// Reusable bundle of `EndpointBuilder` defaults (matching `iroh::endpoint::presets`).
enum class Preset {
    /// Leaves all options unset (relay disabled, no address lookup).
    Empty,
    /// Minimal runnable configuration (relay disabled, no default address lookup).
    Minimal,
    /// Standard n0 defaults: `default_relay_mode()` + `PkarrPublisher::n0_dns()` +
    /// `PkarrResolver::n0_dns()`.
    N0,
    /// Same as `N0` (Pkarr publish/resolve), but with `RelayMode::disabled()`.
    N0DisableRelay,
};

/// Classification of errors returned by `Endpoint::connect` / `Incoming::accept`.
enum class ConnectErrorKind {
    SelfConnect,
    InvalidAlpn,
    EndpointClosed,
    HookRejected,
    AddressLookupFailed,
    NoAddresses,
    QuicError,
    ConnectionFailed,
};

struct ConnectError {
    ConnectErrorKind kind = ConnectErrorKind::ConnectionFailed;
    std::string message;
    std::optional<quic::CloseReason> close_reason;

    [[nodiscard]] const std::string& to_string() const noexcept { return message; }
};

/// Additional options for `Endpoint::connect_with_opts` (matching `iroh::endpoint::ConnectOptions`).
struct ConnectOptions {
    std::optional<quic::QuicTransportConfig> transport_config;
    std::vector<std::vector<uint8_t>> additional_alpns;
    bool allow_0rtt = true;

    ConnectOptions& with_transport_config(quic::QuicTransportConfig cfg) {
        transport_config = std::move(cfg);
        return *this;
    }

    ConnectOptions& with_additional_alpns(std::vector<std::vector<uint8_t>> alpns) {
        additional_alpns = std::move(alpns);
        return *this;
    }

    ConnectOptions& with_allow_0rtt(bool enable) {
        allow_0rtt = enable;
        return *this;
    }
};

/// Local transport address on which an incoming connection arrived (`Incoming::local_addr()`).
class LocalTransportAddr {
public:
    enum class Kind {
        Unknown,
        Relay,
        Custom,
        Ip,
    };

    LocalTransportAddr() = default;

    [[nodiscard]] static LocalTransportAddr relay(base::RelayUrl url) {
        LocalTransportAddr a;
        a.kind_ = Kind::Relay;
        a.relay_url_ = std::move(url);
        return a;
    }

    [[nodiscard]] static LocalTransportAddr custom(std::optional<base::CustomAddr> addr) {
        LocalTransportAddr a;
        a.kind_ = Kind::Custom;
        a.custom_addr_ = std::move(addr);
        return a;
    }

    [[nodiscard]] static LocalTransportAddr ip(base::SocketAddr addr) {
        LocalTransportAddr a;
        a.kind_ = Kind::Ip;
        a.ip_addr_ = addr;
        return a;
    }

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] bool is_relay() const noexcept { return kind_ == Kind::Relay; }
    [[nodiscard]] bool is_custom() const noexcept { return kind_ == Kind::Custom; }
    [[nodiscard]] bool is_ip() const noexcept { return kind_ == Kind::Ip; }

    [[nodiscard]] const std::optional<base::RelayUrl>& relay_url() const noexcept {
        return relay_url_;
    }
    [[nodiscard]] const std::optional<base::CustomAddr>& custom_addr() const noexcept {
        return custom_addr_;
    }
    [[nodiscard]] const std::optional<base::SocketAddr>& ip_addr() const noexcept {
        return ip_addr_;
    }

    bool operator==(const LocalTransportAddr& other) const = default;

private:
    Kind kind_ = Kind::Unknown;
    std::optional<base::RelayUrl> relay_url_;
    std::optional<base::CustomAddr> custom_addr_;
    std::optional<base::SocketAddr> ip_addr_;
};

/// Snapshot of counters and sub-layer metrics for an `Endpoint`.
struct EndpointMetrics {
    uint64_t connections_opened = 0;
    uint64_t connections_accepted = 0;
    uint64_t connections_closed = 0;
    uint64_t connections_rejected_by_hook = 0;
    uint64_t send_datagrams = 0;
    uint64_t send_bytes = 0;
    uint64_t recv_datagrams = 0;
    uint64_t recv_bytes = 0;
    uint64_t send_custom_datagrams = 0;
    uint64_t recv_custom_datagrams = 0;
    std::shared_ptr<net::relay_transport::RelayTransportMetrics> relay_metrics;
    net::AddressLookupMetrics address_lookup_metrics;
};

}  // namespace iroh::endpoint
