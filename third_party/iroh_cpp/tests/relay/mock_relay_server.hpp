#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/base/result.hpp"
#include "iroh/relay/client_session.hpp"
#include "iroh/relay/http.hpp"
#include "iroh/relay/key_cache.hpp"
#include "iroh/relay/protos/common.hpp"
#include "iroh/relay/protos/handshake.hpp"
#include "iroh/relay/protos/relay.hpp"

namespace iroh::relay::testing {

struct MockRelayServerConfig {
    ProtocolVersion min_protocol_version = kOldestProtocolVersion;
    std::optional<RelayUrls> relay_urls = std::nullopt;
    std::optional<std::string> required_auth_token = std::nullopt;
    std::function<AccessDecision(const base::EndpointId&)> access_control = {};
    size_t key_cache_capacity = kDefaultClientKeyCacheCapacity;
    /// Optional override simulating a malicious relay picking a specific subprotocol.
    std::optional<std::string> malicious_subprotocol_override = std::nullopt;
};

struct MockServerBuildError {
    std::string message;
};

/// Deterministic in-memory sans-I/O relay server for unit-testing `RelayClientSession`,
/// multi-client datagram forwarding, protocol negotiation, downgrade defense, and error isolation.
class MockRelayServer {
public:
    using ConnId = uint64_t;

    [[nodiscard]] static Result<MockRelayServer, MockServerBuildError> create(
        MockRelayServerConfig config) {
        if (binds_relay_url(config.min_protocol_version) && !config.relay_urls.has_value() &&
            !config.malicious_subprotocol_override.has_value()) {
            return Err(MockServerBuildError{
                "min_protocol_version requires relay_urls to be configured",
            });
        }
        return MockRelayServer(std::move(config));
    }

    /// Returns protocol versions offered by this server, newest first.
    [[nodiscard]] std::vector<ProtocolVersion> offered_versions() const {
        std::vector<ProtocolVersion> out;
        for (ProtocolVersion v : offered_protocol_versions(config_.min_protocol_version)) {
            if (!binds_relay_url(v) || config_.relay_urls.has_value()) {
                out.push_back(v);
            }
        }
        return out;
    }

    /// Selects the highest mutually supported protocol version from `client_subprotocols`.
    [[nodiscard]] std::optional<ProtocolVersion> select_protocol_version(
        std::span<const std::string> client_subprotocols) const {
        const auto server_offered = offered_versions();
        std::optional<ProtocolVersion> best;
        for (const std::string& proto : client_subprotocols) {
            auto parsed = parse_protocol_version(proto);
            if (!parsed.has_value()) {
                continue;
            }
            const bool supported =
                std::find(server_offered.begin(), server_offered.end(), *parsed) !=
                server_offered.end();
            if (supported && (!best.has_value() || *parsed > *best)) {
                best = *parsed;
            }
        }
        return best;
    }

    /// Connects a `RelayClientSession` to this in-memory server, driving the HTTP upgrade
    /// subprotocol negotiation and full authentication/authorization handshake synchronously.
    /// Returns the server-side `ConnId` on success, or the `ConnectError` observed by the client.
    [[nodiscard]] Result<ConnId, ConnectError> connect_client(
        RelayClientSession& client,
        const KeyingMaterialExporter* client_exporter = nullptr,
        const KeyingMaterialExporter* server_exporter = nullptr) {
        auto req_res = client.build_connect_request(client_exporter);
        if (req_res.is_err()) {
            return Err(std::move(req_res).error());
        }
        const ConnectRequest& req = req_res.value();

        // Check bearer token if server requires one.
        if (config_.required_auth_token.has_value()) {
            bool token_ok = false;
            const std::string expected_header = "Bearer " + *config_.required_auth_token;
            if (req.authorization_header.has_value() &&
                *req.authorization_header == expected_header) {
                token_ok = true;
            }
            const std::string expected_query =
                "token=" + base::percent_encode_query_component(*config_.required_auth_token);
            if (req.ws_url.find(expected_query) != std::string::npos) {
                token_ok = true;
            }
            if (!token_ok) {
                return Err(client.on_upgrade_rejected(401));
            }
        }

        // Negotiate Sec-WebSocket-Protocol.
        std::string selected_proto;
        ProtocolVersion server_version = ProtocolVersion::V2;
        if (config_.malicious_subprotocol_override.has_value()) {
            selected_proto = *config_.malicious_subprotocol_override;
            server_version =
                parse_protocol_version(selected_proto).value_or(ProtocolVersion::V2);
        } else {
            auto chosen = select_protocol_version(req.offered_subprotocols);
            if (!chosen.has_value()) {
                return Err(client.on_upgrade_rejected(426));
            }
            server_version = *chosen;
            selected_proto = to_string(server_version);
        }

        auto open_res = client.on_websocket_open(selected_proto);
        if (open_res.is_err()) {
            // Even if a malicious server immediately sends a challenge frame after the bad
            // subprotocol header, the client has already closed and will NOT sign it.
            return Err(std::move(open_res).error());
        }

        // Run server-side handshake.
        std::optional<RelayUrls> v3_urls =
            binds_relay_url(server_version) ? config_.relay_urls : std::nullopt;
        ServerHandshake hs(std::move(v3_urls));

        std::optional<std::string_view> auth_hdr =
            req.client_auth_header.has_value()
                ? std::optional<std::string_view>(*req.client_auth_header)
                : std::nullopt;
        auto start_res = hs.start(auth_hdr, server_exporter);
        if (start_res.is_err()) {
            client.on_websocket_close(1002, start_res.error().message);
            return Err(ConnectError{
                ConnectErrorKind::HandshakeFailed,
                start_res.error().message,
                std::nullopt,
                std::nullopt,
                0,
                start_res.error(),
            });
        }

        SuccessfulAuthentication auth{};
        if (start_res.value().authenticated.has_value()) {
            auth = *start_res.value().authenticated;
        } else {
            // Deliver ServerChallenge to client.
            auto challenge_res = client.on_binary_message(*start_res.value().outgoing_frame);
            if (challenge_res.is_err()) {
                return Err(std::move(challenge_res).error());
            }
            auto client_auth_frame = client.pop_outgoing();
            if (!client_auth_frame.has_value()) {
                return Err(ConnectError{
                    ConnectErrorKind::HandshakeFailed,
                    "Client failed to emit ClientAuth frame",
                    std::nullopt,
                    std::nullopt,
                    0,
                    std::nullopt,
                });
            }
            std::optional<std::vector<uint8_t>> denial_frame;
            auto verify_res = hs.on_client_frame(*client_auth_frame, denial_frame);
            if (verify_res.is_err()) {
                if (denial_frame.has_value()) {
                    auto err_res = client.on_binary_message(*denial_frame);
                    if (err_res.is_err()) {
                        return Err(std::move(err_res).error());
                    }
                }
                return Err(ConnectError{
                    ConnectErrorKind::ServerDeniedAuth,
                    verify_res.error().message,
                    std::nullopt,
                    std::nullopt,
                    0,
                    verify_res.error(),
                });
            }
            auth = verify_res.value();
        }

        // Authorization step.
        AccessDecision decision = config_.access_control
                                      ? config_.access_control(auth.client_key)
                                      : AccessDecision::allow_access();
        auto authz_res = hs.authorize(decision);
        if (authz_res.is_err()) {
            return Err(ConnectError{
                ConnectErrorKind::HandshakeFailed,
                authz_res.error().message,
                std::nullopt,
                std::nullopt,
                0,
                authz_res.error(),
            });
        }

        // Send ServerConfirmsAuth or ServerDeniesAuth to client.
        auto final_res = client.on_binary_message(authz_res.value().outgoing_frame);
        if (final_res.is_err()) {
            return Err(std::move(final_res).error());
        }

        const ConnId id = next_conn_id_++;
        // Notify existing client with same EndpointId (v2+).
        auto existing_it = active_by_endpoint_.find(auth.client_key);
        if (existing_it != active_by_endpoint_.end()) {
            auto conn_it = connections_.find(existing_it->second);
            if (conn_it != connections_.end() && conn_it->second.connected &&
                conn_it->second.protocol_version >= ProtocolVersion::V2) {
                auto status_frame =
                    RelayToClientFrame::make_status(StatusCode::same_endpoint_id_connected())
                        .encode();
                (void)conn_it->second.session->on_binary_message(status_frame);
            }
        }

        connections_.emplace(id, ServerConn{
                                     .id = id,
                                     .endpoint_id = auth.client_key,
                                     .protocol_version = server_version,
                                     .mechanism = auth.mechanism,
                                     .session = &client,
                                     .connected = true,
                                 });
        active_by_endpoint_[auth.client_key] = id;
        return id;
    }

    /// Pumps all queued outgoing frames from a connected client into the server.
    void pump_from_client(ConnId id,
                          std::chrono::microseconds now = std::chrono::microseconds{0}) {
        auto it = connections_.find(id);
        if (it == connections_.end() || !it->second.connected) {
            return;
        }
        auto frames = it->second.session->drain_outgoing();
        for (const auto& raw : frames) {
            if (!is_client_connected(id)) {
                break;
            }
            inject_raw_from_client(id, raw, now);
        }
    }

    /// Injects a raw binary WebSocket message directly from `id` (bypassing client-side
    /// size validation, e.g. to test server isolation on oversized payloads).
    void inject_raw_from_client(ConnId id,
                                std::span<const uint8_t> raw_frame,
                                std::chrono::microseconds now = std::chrono::microseconds{0}) {
        auto it = connections_.find(id);
        if (it == connections_.end() || !it->second.connected) {
            return;
        }
        auto decoded = ClientToRelayFrame::decode(raw_frame, key_cache_);
        if (decoded.is_err()) {
            // Disconnect ONLY the offending sender; other clients remain unaffected.
            disconnect_client(id, 1002, decoded.error().message);
            return;
        }

        const base::EndpointId src_id = it->second.endpoint_id;
        const ClientToRelayFrame& frame = decoded.value();
        if (const auto* d = std::get_if<ClientToRelayFrame::DatagramsMsg>(&frame.body)) {
            auto dst_conn_id_it = active_by_endpoint_.find(d->dst_endpoint_id);
            if (dst_conn_id_it != active_by_endpoint_.end()) {
                auto dst_it = connections_.find(dst_conn_id_it->second);
                if (dst_it != connections_.end() && dst_it->second.connected) {
                    auto fwd = RelayToClientFrame::make_datagrams(src_id, d->datagrams).encode();
                    (void)dst_it->second.session->on_binary_message(fwd, now);
                }
            }
        } else if (const auto* p = std::get_if<ClientToRelayFrame::PingMsg>(&frame.body)) {
            auto pong = RelayToClientFrame::make_pong(p->payload).encode();
            (void)it->second.session->on_binary_message(pong, now);
        } else if (std::holds_alternative<ClientToRelayFrame::PongMsg>(frame.body)) {
            // Server records client pong (no-op in mock).
        }
    }

    /// Sends a server-originated frame to a connected client.
    Result<void, ConnectError> send_to_client(
        ConnId id,
        const RelayToClientFrame& frame,
        std::chrono::microseconds now = std::chrono::microseconds{0}) {
        auto it = connections_.find(id);
        if (it == connections_.end() || !it->second.connected) {
            return Err(ConnectError{
                ConnectErrorKind::WebsocketError,
                "Client is not connected",
                std::nullopt,
                std::nullopt,
                0,
                std::nullopt,
            });
        }
        return it->second.session->on_binary_message(frame.encode(), now);
    }

    void disconnect_client(ConnId id, uint16_t code = 1000, std::string_view reason = "closed") {
        auto it = connections_.find(id);
        if (it == connections_.end() || !it->second.connected) {
            return;
        }
        it->second.connected = false;
        const base::EndpointId ep = it->second.endpoint_id;
        auto active_it = active_by_endpoint_.find(ep);
        if (active_it != active_by_endpoint_.end() && active_it->second == id) {
            active_by_endpoint_.erase(active_it);
        }
        it->second.session->on_websocket_close(code, reason);
    }

    [[nodiscard]] bool is_client_connected(ConnId id) const {
        auto it = connections_.find(id);
        return it != connections_.end() && it->second.connected;
    }

    [[nodiscard]] std::optional<AuthMechanism> client_auth_mechanism(ConnId id) const {
        auto it = connections_.find(id);
        if (it == connections_.end()) {
            return std::nullopt;
        }
        return it->second.mechanism;
    }

private:
    struct ServerConn {
        ConnId id = 0;
        base::EndpointId endpoint_id;
        ProtocolVersion protocol_version = ProtocolVersion::V2;
        AuthMechanism mechanism = AuthMechanism::SignedChallenge;
        RelayClientSession* session = nullptr;
        bool connected = false;
    };

    explicit MockRelayServer(MockRelayServerConfig config)
        : config_(std::move(config)), key_cache_(config_.key_cache_capacity) {}

    MockRelayServerConfig config_;
    KeyCache key_cache_;
    ConnId next_conn_id_ = 1;
    std::map<ConnId, ServerConn> connections_;
    std::map<base::EndpointId, ConnId> active_by_endpoint_;
};

}  // namespace iroh::relay::testing
