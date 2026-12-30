#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/base/result.hpp"
#include "iroh/relay/http.hpp"
#include "iroh/relay/key_cache.hpp"
#include "iroh/relay/ping_tracker.hpp"
#include "iroh/relay/protos/common.hpp"
#include "iroh/relay/protos/handshake.hpp"
#include "iroh/relay/protos/relay.hpp"

namespace iroh::relay {

/// Configuration for a sans-I/O `RelayClientSession`.
struct RelayClientConfig {
    base::RelayUrl relay_url{};
    base::SecretKey secret_key{};
    ProtocolVersion min_protocol_version = kOldestProtocolVersion;
    std::optional<std::string> auth_token = std::nullopt;
    /// If true, sends `auth_token` as `?token=` query param (WASM/browser);
    /// if false, sends `Authorization: Bearer <token>` header (native).
    bool use_query_auth_token = false;
    size_t key_cache_capacity = kDefaultClientKeyCacheCapacity;
    std::chrono::milliseconds ping_timeout = kPingTimeout;
    /// Automatically enqueue a `Pong` frame when a `Ping` arrives from the server.
    bool auto_reply_pings = true;
};

/// WebSocket upgrade parameters produced by `RelayClientSession::build_connect_request()`.
struct ConnectRequest {
    std::string ws_url;
    std::vector<std::string> offered_subprotocols;
    std::optional<std::string> authorization_header;
    std::optional<std::string> client_auth_header;
    size_t max_ws_frame_size = kMaxWsFrameSize;
};

enum class ConnectErrorKind {
    InvalidRelayUrl,
    InvalidAuthToken,
    BadVersionHeader,
    NoCommonProtocolVersion,
    UnexpectedUpgradeStatus,
    HandshakeFailed,
    ServerDeniedAuth,
    WebsocketError,
    ProtocolError,
};

struct ConnectError {
    ConnectErrorKind kind;
    std::string message;
    std::optional<std::string> server_version;
    std::optional<ProtocolVersion> min_version;
    uint16_t http_status = 0;
    std::optional<HandshakeError> handshake_error;

    bool operator==(const ConnectError& other) const = default;
};

enum class SendErrorKind {
    NotConnected,
    ExceedsMaxPacketSize,
};

struct SendError {
    SendErrorKind kind;
    size_t size = 0;
    std::string message;

    bool operator==(const SendError& other) const = default;
};

enum class SessionState {
    Idle,
    Handshaking,
    Connected,
    Closed,
};

/// High-level events produced by `RelayClientSession` as WebSocket messages and timers arrive.
struct SessionEvent {
    struct HandshakeComplete {
        ProtocolVersion protocol_version = kOldestProtocolVersion;
    };

    struct FrameReceived {
        RelayToClientFrame frame;
    };

    struct PingTimedOut {};

    struct Closed {
        bool graceful = false;
        uint16_t ws_code = 0;
        std::string reason;
        std::optional<ConnectError> error;
    };

    std::variant<HandshakeComplete, FrameReceived, PingTimedOut, Closed> data;
};

/// 100% sans-I/O client session state machine for `iroh-relay` (v1/v2/v3).
///
/// Designed to be driven by any WebSocket transport (`iroh::io::WebSocketClient` or in-memory
/// test doubles) with zero sockets, threads, or I/O dependencies:
/// 1. Call `build_connect_request()` to obtain the WS URL, `Sec-WebSocket-Protocol` list,
///    and optional auth headers.
/// 2. When WS opens, call `on_websocket_open(selected_subprotocol)` (validates protocol
///    version `>= min_protocol_version` BEFORE signing any challenge!), or
///    `on_upgrade_rejected(http_status)` if HTTP upgrade fails (e.g. 426).
/// 3. Feed incoming WS binary frames to `on_binary_message(payload, now)` (text frames to
///    `on_text_message`), and drain `pop_outgoing()` / `drain_outgoing()` to transmit binary WS
///    frames.
/// 4. Once `is_connected()`, send relay frames via `send_datagrams`, `send_ping`, `send_pong`,
///    or `send_frame`, and inspect `drain_events()`.
class RelayClientSession {
public:
    explicit RelayClientSession(RelayClientConfig config);

    RelayClientSession(const RelayClientSession&) = delete;
    RelayClientSession& operator=(const RelayClientSession&) = delete;
    RelayClientSession(RelayClientSession&&) noexcept = default;
    RelayClientSession& operator=(RelayClientSession&&) noexcept = default;

    /// Validates configuration and builds WebSocket upgrade parameters.
    [[nodiscard]] Result<ConnectRequest, ConnectError> build_connect_request(
        const KeyingMaterialExporter* exporter = nullptr) const;

    /// Called when the WebSocket connection opens with the server's chosen `Sec-WebSocket-Protocol`.
    /// Rejects missing, unknown, or downgraded (`< min_protocol_version`) subprotocols BEFORE
    /// entering the handshake state so the client never signs a challenge under a downgraded version.
    [[nodiscard]] Result<ProtocolVersion, ConnectError> on_websocket_open(
        std::optional<std::string_view> selected_subprotocol);

    /// Called if the HTTP WebSocket upgrade was rejected with a non-101 status code.
    /// Maps HTTP 426 Upgrade Required to `ConnectErrorKind::NoCommonProtocolVersion`.
    ConnectError on_upgrade_rejected(uint16_t http_status);

    /// Feeds an incoming WebSocket Binary message payload.
    /// Drives the handshake state machine in `Handshaking`, or decodes relay frames in `Connected`.
    [[nodiscard]] Result<void, ConnectError> on_binary_message(
        std::span<const uint8_t> payload,
        std::chrono::microseconds now = std::chrono::microseconds{0});

    /// Feeds an incoming WebSocket Text message (always a protocol error in `iroh-relay`).
    ConnectError on_text_message(std::string_view text);

    /// Notifies the session that the WebSocket closed.
    void on_websocket_close(uint16_t code, std::string_view reason = {});

    /// Notifies the session of a transport-level WebSocket error.
    void on_websocket_error(std::string_view error);

    /// Enqueues a `ClientToRelayFrame` for transmission (enforces `encoded_len <= kMaxPacketSize`).
    [[nodiscard]] Result<void, SendError> send_frame(const ClientToRelayFrame& frame);

    /// Convenience wrapper to enqueue datagrams to `dst_endpoint_id`.
    [[nodiscard]] Result<void, SendError> send_datagrams(const base::EndpointId& dst_endpoint_id,
                                                         const Datagrams& datagrams);

    /// Generates and enqueues a `Ping` frame tracked by `PingTracker`.
    [[nodiscard]] Result<std::array<uint8_t, 8>, SendError> send_ping(
        std::chrono::microseconds now);

    /// Enqueues a `Pong` frame with `payload`.
    [[nodiscard]] Result<void, SendError> send_pong(std::array<uint8_t, 8> payload);

    /// Checks whether the in-flight ping has timed out at `now`.
    /// If timed out, enqueues a `SessionEvent::PingTimedOut` event and returns `true`.
    bool check_ping_timeout(std::chrono::microseconds now);

    /// Transitions the session to `Closed` locally.
    void close(std::string_view reason = "closed by client");

    // Outgoing binary WebSocket frames queue
    [[nodiscard]] bool has_outgoing() const noexcept { return !outgoing_.empty(); }
    [[nodiscard]] size_t outgoing_count() const noexcept { return outgoing_.size(); }
    [[nodiscard]] std::optional<std::vector<uint8_t>> pop_outgoing();
    [[nodiscard]] std::vector<std::vector<uint8_t>> drain_outgoing();

    // Incoming events queue
    [[nodiscard]] bool has_events() const noexcept { return !events_.empty(); }
    [[nodiscard]] size_t event_count() const noexcept { return events_.size(); }
    [[nodiscard]] std::optional<SessionEvent> pop_event();
    [[nodiscard]] std::vector<SessionEvent> drain_events();

    // Observers
    [[nodiscard]] SessionState state() const noexcept { return state_; }
    [[nodiscard]] bool is_connected() const noexcept { return state_ == SessionState::Connected; }
    [[nodiscard]] bool is_closed() const noexcept { return state_ == SessionState::Closed; }
    [[nodiscard]] std::optional<ProtocolVersion> negotiated_version() const noexcept {
        return protocol_version_;
    }
    [[nodiscard]] const base::RelayUrl& relay_url() const noexcept { return config_.relay_url; }
    [[nodiscard]] const KeyCache& key_cache() const noexcept { return key_cache_; }
    [[nodiscard]] const PingTracker& ping_tracker() const noexcept { return ping_tracker_; }
    [[nodiscard]] PingTracker& ping_tracker() noexcept { return ping_tracker_; }
    [[nodiscard]] bool did_sign_challenge() const noexcept {
        return handshake_.has_value() && handshake_->did_sign_challenge();
    }

private:
    void transition_closed_with_error(const ConnectError& err);

    RelayClientConfig config_;
    KeyCache key_cache_;
    PingTracker ping_tracker_;
    SessionState state_ = SessionState::Idle;
    std::optional<ProtocolVersion> protocol_version_;
    std::optional<ClientHandshake> handshake_;
    std::deque<std::vector<uint8_t>> outgoing_;
    std::deque<SessionEvent> events_;
};

}  // namespace iroh::relay
