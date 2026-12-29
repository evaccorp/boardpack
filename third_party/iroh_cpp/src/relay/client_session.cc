#include "iroh/relay/client_session.hpp"

#include <utility>

namespace iroh::relay {

RelayClientSession::RelayClientSession(RelayClientConfig config)
    : config_(std::move(config)),
      key_cache_(config_.key_cache_capacity),
      ping_tracker_(config_.ping_timeout) {}

Result<ConnectRequest, ConnectError> RelayClientSession::build_connect_request(
    const KeyingMaterialExporter* exporter) const {
    std::optional<std::string_view> token_view =
        config_.auth_token.has_value()
            ? std::optional<std::string_view>(*config_.auth_token)
            : std::nullopt;

    auto ws_url = relay_ws_url(config_.relay_url, token_view, config_.use_query_auth_token);
    if (ws_url.is_err()) {
        return Err(ConnectError{
            ConnectErrorKind::InvalidRelayUrl,
            std::move(ws_url).error().message,
            std::nullopt,
            std::nullopt,
            0,
            std::nullopt,
        });
    }

    std::optional<std::string> auth_header;
    if (!config_.use_query_auth_token && token_view.has_value()) {
        auto bearer = bearer_auth_header(*token_view);
        if (bearer.is_err()) {
            return Err(ConnectError{
                ConnectErrorKind::InvalidAuthToken,
                std::move(bearer).error().message,
                std::nullopt,
                std::nullopt,
                0,
                std::nullopt,
            });
        }
        auth_header = std::move(bearer).value();
    }

    std::optional<std::string> km_header;
    if (exporter != nullptr) {
        if (auto km = KeyMaterialClientAuth::create(config_.secret_key, *exporter)) {
            km_header = km->to_header_value();
        }
    }

    return ConnectRequest{
        .ws_url = std::move(ws_url).value(),
        .offered_subprotocols = offered_protocols(config_.min_protocol_version),
        .authorization_header = std::move(auth_header),
        .client_auth_header = std::move(km_header),
        .max_ws_frame_size = kMaxWsFrameSize,
    };
}

Result<ProtocolVersion, ConnectError> RelayClientSession::on_websocket_open(
    std::optional<std::string_view> selected_subprotocol) {
    if (state_ != SessionState::Idle) {
        ConnectError err{
            ConnectErrorKind::ProtocolError,
            "on_websocket_open called when session is not Idle",
            std::nullopt,
            std::nullopt,
            0,
            std::nullopt,
        };
        transition_closed_with_error(err);
        return Err(std::move(err));
    }

    std::optional<ProtocolVersion> parsed;
    if (selected_subprotocol.has_value()) {
        parsed = parse_protocol_version(*selected_subprotocol);
    }

    // CRITICAL: Validate selected version >= min_protocol_version BEFORE creating
    // ClientHandshake or signing any challenge (prevents downgrade attacks).
    if (!parsed.has_value() || !is_allowed_min(*parsed, config_.min_protocol_version)) {
        std::optional<std::string> got_str;
        if (selected_subprotocol.has_value()) {
            got_str = std::string(*selected_subprotocol);
        }
        ConnectError err{
            ConnectErrorKind::BadVersionHeader,
            "Server replied with invalid or downgraded iroh-relay version header: " +
                got_str.value_or("<empty>"),
            got_str,
            config_.min_protocol_version,
            0,
            std::nullopt,
        };
        transition_closed_with_error(err);
        return Err(std::move(err));
    }

    const ProtocolVersion version = *parsed;
    if (!is_safe_relay_url(config_.relay_url)) {
        ConnectError err{
            ConnectErrorKind::InvalidRelayUrl,
            "Relay URL contains forbidden userinfo, backslash, or control/whitespace characters",
            std::nullopt,
            std::nullopt,
            0,
            std::nullopt,
        };
        transition_closed_with_error(err);
        return Err(std::move(err));
    }

    std::optional<std::string> canonical_url;
    if (binds_relay_url(version)) {
        canonical_url = config_.relay_url.signature_canonical();
        if (!canonical_url.has_value()) {
            ConnectError err{
                ConnectErrorKind::InvalidRelayUrl,
                "Relay URL cannot be canonicalized for v3 handshake: " + config_.relay_url.as_str(),
                std::nullopt,
                std::nullopt,
                0,
                std::nullopt,
            };
            transition_closed_with_error(err);
            return Err(std::move(err));
        }
    }

    protocol_version_ = version;
    handshake_.emplace(config_.secret_key, std::move(canonical_url));
    state_ = SessionState::Handshaking;
    return version;
}

ConnectError RelayClientSession::on_upgrade_rejected(uint16_t http_status) {
    ConnectError err{};
    if (http_status == 426) {
        const auto offered = offered_protocol_versions(config_.min_protocol_version);
        err = ConnectError{
            ConnectErrorKind::NoCommonProtocolVersion,
            "Relay server supports none of the offered protocol versions: " +
                join_protocols(offered),
            std::nullopt,
            config_.min_protocol_version,
            http_status,
            std::nullopt,
        };
    } else {
        err = ConnectError{
            ConnectErrorKind::UnexpectedUpgradeStatus,
            "Unexpected HTTP status during WebSocket upgrade: " + std::to_string(http_status),
            std::nullopt,
            std::nullopt,
            http_status,
            std::nullopt,
        };
    }
    transition_closed_with_error(err);
    return err;
}

Result<void, ConnectError> RelayClientSession::on_binary_message(std::span<const uint8_t> payload,
                                                                 std::chrono::microseconds now) {
    if (state_ == SessionState::Handshaking) {
        if (!handshake_.has_value()) {
            ConnectError err{
                ConnectErrorKind::ProtocolError,
                "Internal error: Handshaking state without ClientHandshake",
                std::nullopt,
                std::nullopt,
                0,
                std::nullopt,
            };
            transition_closed_with_error(err);
            return Err(std::move(err));
        }

        auto res = handshake_->on_frame(payload);
        if (res.is_err()) {
            const HandshakeError hs_err = std::move(res).error();
            const ConnectErrorKind kind =
                (hs_err.kind == HandshakeErrorKind::ServerDeniedAuth)
                    ? ConnectErrorKind::ServerDeniedAuth
                    : ConnectErrorKind::HandshakeFailed;
            ConnectError err{
                kind,
                hs_err.message,
                std::nullopt,
                std::nullopt,
                0,
                hs_err,
            };
            transition_closed_with_error(err);
            return Err(std::move(err));
        }

        if (res.value().has_value()) {
            outgoing_.push_back(std::move(*res.value()));
        }

        if (handshake_->is_complete()) {
            state_ = SessionState::Connected;
            events_.push_back(SessionEvent{SessionEvent::HandshakeComplete{*protocol_version_}});
        }
        return Result<void, ConnectError>::ok();
    }

    if (state_ == SessionState::Connected) {
        auto frame_res = RelayToClientFrame::decode(payload, key_cache_, *protocol_version_);
        if (frame_res.is_err()) {
            ConnectError err{
                ConnectErrorKind::ProtocolError,
                frame_res.error().message,
                std::nullopt,
                std::nullopt,
                0,
                std::nullopt,
            };
            transition_closed_with_error(err);
            return Err(std::move(err));
        }

        RelayToClientFrame frame = std::move(frame_res).value();
        if (const auto* ping = std::get_if<RelayToClientFrame::PingMsg>(&frame.body)) {
            if (config_.auto_reply_pings) {
                outgoing_.push_back(ClientToRelayFrame::make_pong(ping->payload).encode());
            }
        } else if (const auto* pong = std::get_if<RelayToClientFrame::PongMsg>(&frame.body)) {
            ping_tracker_.pong_received(pong->payload, now);
        }

        events_.push_back(SessionEvent{SessionEvent::FrameReceived{std::move(frame)}});
        return Result<void, ConnectError>::ok();
    }

    ConnectError err{
        ConnectErrorKind::ProtocolError,
        "Received binary WebSocket frame while session is not open",
        std::nullopt,
        std::nullopt,
        0,
        std::nullopt,
    };
    if (state_ != SessionState::Closed) {
        transition_closed_with_error(err);
    }
    return Err(std::move(err));
}

ConnectError RelayClientSession::on_text_message(std::string_view /*text*/) {
    ConnectError err{
        ConnectErrorKind::ProtocolError,
        "websocket message of unsupported type (text frames not allowed)",
        std::nullopt,
        std::nullopt,
        0,
        std::nullopt,
    };
    transition_closed_with_error(err);
    return err;
}

void RelayClientSession::on_websocket_close(uint16_t code, std::string_view reason) {
    if (state_ == SessionState::Closed) {
        return;
    }
    state_ = SessionState::Closed;
    events_.push_back(SessionEvent{SessionEvent::Closed{
        .graceful = true,
        .ws_code = code,
        .reason = std::string(reason),
        .error = std::nullopt,
    }});
}

void RelayClientSession::on_websocket_error(std::string_view error) {
    if (state_ == SessionState::Closed) {
        return;
    }
    ConnectError err{
        ConnectErrorKind::WebsocketError,
        std::string(error),
        std::nullopt,
        std::nullopt,
        0,
        std::nullopt,
    };
    transition_closed_with_error(err);
}

Result<void, SendError> RelayClientSession::send_frame(const ClientToRelayFrame& frame) {
    if (state_ != SessionState::Connected) {
        return Err(SendError{
            SendErrorKind::NotConnected,
            0,
            "Cannot send relay frame before handshake completes or after close",
        });
    }
    const size_t size = frame.encoded_len();
    if (size > kMaxPacketSize) {
        return Err(SendError{
            SendErrorKind::ExceedsMaxPacketSize,
            size,
            "Exceeds max packet size (" + std::to_string(kMaxPacketSize) + "): " +
                std::to_string(size),
        });
    }
    outgoing_.push_back(frame.encode());
    return Result<void, SendError>::ok();
}

Result<void, SendError> RelayClientSession::send_datagrams(const base::EndpointId& dst_endpoint_id,
                                                           const Datagrams& datagrams) {
    return send_frame(ClientToRelayFrame::make_datagrams(dst_endpoint_id, datagrams));
}

Result<std::array<uint8_t, 8>, SendError> RelayClientSession::send_ping(
    std::chrono::microseconds now) {
    if (state_ != SessionState::Connected) {
        return Err(SendError{
            SendErrorKind::NotConnected,
            0,
            "Cannot send ping before handshake completes or after close",
        });
    }
    const auto payload = ping_tracker_.new_ping(now);
    outgoing_.push_back(ClientToRelayFrame::make_ping(payload).encode());
    return payload;
}

Result<void, SendError> RelayClientSession::send_pong(std::array<uint8_t, 8> payload) {
    return send_frame(ClientToRelayFrame::make_pong(payload));
}

bool RelayClientSession::check_ping_timeout(std::chrono::microseconds now) {
    if (state_ != SessionState::Connected) {
        return false;
    }
    if (ping_tracker_.check_timeout(now)) {
        events_.push_back(SessionEvent{SessionEvent::PingTimedOut{}});
        return true;
    }
    return false;
}

void RelayClientSession::close(std::string_view reason) {
    if (state_ == SessionState::Closed) {
        return;
    }
    state_ = SessionState::Closed;
    events_.push_back(SessionEvent{SessionEvent::Closed{
        .graceful = true,
        .ws_code = 1000,
        .reason = std::string(reason),
        .error = std::nullopt,
    }});
}

std::optional<std::vector<uint8_t>> RelayClientSession::pop_outgoing() {
    if (outgoing_.empty()) {
        return std::nullopt;
    }
    auto msg = std::move(outgoing_.front());
    outgoing_.pop_front();
    return msg;
}

std::vector<std::vector<uint8_t>> RelayClientSession::drain_outgoing() {
    std::vector<std::vector<uint8_t>> out;
    out.reserve(outgoing_.size());
    while (!outgoing_.empty()) {
        out.push_back(std::move(outgoing_.front()));
        outgoing_.pop_front();
    }
    return out;
}

std::optional<SessionEvent> RelayClientSession::pop_event() {
    if (events_.empty()) {
        return std::nullopt;
    }
    auto ev = std::move(events_.front());
    events_.pop_front();
    return ev;
}

std::vector<SessionEvent> RelayClientSession::drain_events() {
    std::vector<SessionEvent> out;
    out.reserve(events_.size());
    while (!events_.empty()) {
        out.push_back(std::move(events_.front()));
        events_.pop_front();
    }
    return out;
}

void RelayClientSession::transition_closed_with_error(const ConnectError& err) {
    state_ = SessionState::Closed;
    events_.push_back(SessionEvent{SessionEvent::Closed{
        .graceful = false,
        .ws_code = 1002,
        .reason = err.message,
        .error = err,
    }});
}

}  // namespace iroh::relay
