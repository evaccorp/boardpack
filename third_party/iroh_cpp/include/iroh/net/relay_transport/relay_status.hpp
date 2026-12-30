#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/relay_url.hpp"
#include "iroh/relay/client_session.hpp"

namespace iroh::net::relay_transport {

/// Classifies a failed relay connection attempt or lost connection.
class RelayConnectionFailure {
public:
    enum class Kind {
        /// The relay server denied authentication/authorization.
        AuthDenied,
        /// The relay server supports none of the client's offered protocol versions (HTTP 426).
        NoCommonProtocolVersion,
        /// Network, timeout, TLS, WebSocket, or other transient error.
        Other,
    };

    RelayConnectionFailure(Kind kind,
                           std::string message,
                           std::optional<std::string> auth_denied_reason = std::nullopt);

    [[nodiscard]] static std::shared_ptr<RelayConnectionFailure> from_connect_error(
        const relay::ConnectError& err);
    [[nodiscard]] static std::shared_ptr<RelayConnectionFailure> other(std::string message);

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] const std::string& message() const noexcept { return message_; }
    [[nodiscard]] std::optional<std::string_view> auth_denied_reason() const noexcept {
        if (!auth_denied_reason_.has_value()) {
            return std::nullopt;
        }
        return *auth_denied_reason_;
    }
    [[nodiscard]] bool is_protocol_incompatible() const noexcept {
        return kind_ == Kind::NoCommonProtocolVersion;
    }

private:
    Kind kind_ = Kind::Other;
    std::string message_;
    std::optional<std::string> auth_denied_reason_;
};

/// Connection state of a home relay (matches `iroh::socket::transports::relay::RelayConnectionState`).
class RelayConnectionState {
public:
    enum class Kind {
        Connecting,
        Connected,
        Disconnected,
    };

    RelayConnectionState() = default;

    [[nodiscard]] static RelayConnectionState connecting() noexcept {
        return RelayConnectionState(Kind::Connecting, nullptr);
    }
    [[nodiscard]] static RelayConnectionState connected() noexcept {
        return RelayConnectionState(Kind::Connected, nullptr);
    }
    [[nodiscard]] static RelayConnectionState disconnected(
        std::shared_ptr<RelayConnectionFailure> last_failure = nullptr) noexcept {
        return RelayConnectionState(Kind::Disconnected, std::move(last_failure));
    }

    [[nodiscard]] Kind kind() const noexcept { return kind_; }
    [[nodiscard]] bool is_connecting() const noexcept { return kind_ == Kind::Connecting; }
    [[nodiscard]] bool is_connected() const noexcept { return kind_ == Kind::Connected; }
    [[nodiscard]] bool is_disconnected() const noexcept { return kind_ == Kind::Disconnected; }

    [[nodiscard]] const std::shared_ptr<RelayConnectionFailure>& last_failure() const noexcept {
        return last_failure_;
    }

    /// Pointer-identity comparison on `last_failure` (matching Rust `Arc::ptr_eq`) so every
    /// distinct connection failure notifies watchers.
    bool operator==(const RelayConnectionState& other) const noexcept {
        if (kind_ != other.kind_) {
            return false;
        }
        if (kind_ == Kind::Disconnected) {
            return last_failure_.get() == other.last_failure_.get();
        }
        return true;
    }
    bool operator!=(const RelayConnectionState& other) const noexcept { return !(*this == other); }

private:
    RelayConnectionState(Kind kind, std::shared_ptr<RelayConnectionFailure> failure) noexcept
        : kind_(kind), last_failure_(std::move(failure)) {}

    Kind kind_ = Kind::Disconnected;
    std::shared_ptr<RelayConnectionFailure> last_failure_;
};

/// Snapshot of the home relay URL and its current connection state.
struct RelayStatus {
    base::RelayUrl url;
    RelayConnectionState state;

    RelayStatus() = default;
    RelayStatus(base::RelayUrl relay_url, RelayConnectionState conn_state)
        : url(std::move(relay_url)), state(std::move(conn_state)) {}

    [[nodiscard]] bool is_connected() const noexcept { return state.is_connected(); }

    bool operator==(const RelayStatus& other) const noexcept {
        return url == other.url && state == other.state;
    }
    bool operator!=(const RelayStatus& other) const noexcept { return !(*this == other); }
};

/// Shared watchable for the home relay URL and connection status.
///
/// Write discipline (matching `iroh::socket::transports::relay::HomeRelayWatch`):
/// - `RelayActor` owns URL changes via `set()` and `clear()`.
/// - Each `ActiveRelayActor` updates status ONLY via `set_status(url, state)`, which silently
///   drops writes if `url` is no longer the current home relay (URL guard).
class HomeRelayWatch {
public:
    using WatcherCallback = std::function<void(const std::optional<RelayStatus>&)>;

    HomeRelayWatch();

    /// Sets the home relay URL and initial state (used by `RelayActor`).
    void set(base::RelayUrl url, RelayConnectionState state);

    /// Clears the home relay (used by `RelayActor` when no preferred relay exists).
    void clear();

    /// Updates the status ONLY if `url` matches the current home relay URL.
    /// Returns true if the status was updated (URL matched and value changed).
    bool set_status(const base::RelayUrl& url, RelayConnectionState state);

    [[nodiscard]] std::optional<RelayStatus> get() const;
    [[nodiscard]] bool is_online() const;

    /// Subscribes to changes; returns a subscription ID for `unsubscribe()`.
    uint64_t subscribe(WatcherCallback cb) const;
    void unsubscribe(uint64_t id) const;

    /// Invokes `on_online` immediately if already `Connected`, or once on the next `Connected` state.
    uint64_t wait_online(std::function<void()> on_online) const;

private:
    struct Subscriber {
        uint64_t id = 0;
        WatcherCallback cb;
    };
    struct SharedState {
        std::optional<RelayStatus> current;
        uint64_t revision = 0;
        uint64_t next_sub_id = 1;
        std::vector<Subscriber> subscribers;
    };

    void update_and_notify(std::optional<RelayStatus> next);

    std::shared_ptr<SharedState> state_;
};

/// Counters tracking relay connection lifecycle and packet activity.
struct RelayTransportMetrics {
    uint64_t relay_conns_success = 0;
    uint64_t relay_conns_failed = 0;
    uint64_t relay_conns_closed = 0;
    uint64_t relay_conns_ratelimited = 0;
    uint64_t relay_home_change = 0;
    uint64_t send_relay_bytes = 0;
    uint64_t send_relay_queue_full = 0;
    uint64_t recv_relay_packets = 0;
    uint64_t recv_relay_dropped = 0;
};

}  // namespace iroh::net::relay_transport
