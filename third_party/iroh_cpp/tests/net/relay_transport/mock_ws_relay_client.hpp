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
#include <utility>
#include <vector>

#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/io/websocket.hpp"
#include "iroh/relay/http.hpp"
#include "iroh/relay/key_cache.hpp"
#include "iroh/relay/protos/common.hpp"
#include "iroh/relay/protos/handshake.hpp"
#include "iroh/relay/protos/relay.hpp"

namespace iroh::net::relay_transport::testing {

struct MockRelayEndpointConfig {
    base::RelayUrl relay_url{};
    relay::ProtocolVersion min_protocol_version = relay::ProtocolVersion::V1;
    bool enable_v3_urls = true;
    std::optional<std::string> required_auth_token = std::nullopt;
    std::function<relay::AccessDecision(const base::EndpointId&)> access_control = {};
    /// If true, connections silently ignore client `close()` (for testing `kCloseTimeoutMs`).
    bool ignore_client_close = false;
    /// If true, server does not reply to Ping frames (for testing Ping timeout).
    bool drop_pings = false;
    /// Optional artificial latency (ms) before delivering server -> client frames.
    int64_t delivery_delay_ms = 0;
    /// If > 0, the next N calls to `send_binary()` return `false` to simulate write failure.
    size_t fail_next_send_binary_count = 0;
};

/// In-memory `iroh::io::WebSocketClient` backed by real `iroh::relay` wire handshake & framing.
///
/// Multiple `ActiveRelayActor` / `RelayActor` / `RelayTransport` instances sharing one
/// `MockWsRelayClient` exchange real `iroh-relay` v1/v2/v3 wire frames over `MockEventLoop`.
class MockWsRelayClient final : public io::WebSocketClient {
public:
    explicit MockWsRelayClient(io::MockEventLoop& loop) : loop_(loop) {}

    /// Registers a mock relay server for `cfg.relay_url`. Any URL not registered fails as undialable.
    void add_server(MockRelayEndpointConfig cfg) {
        auto server = std::make_shared<ServerInstance>();
        server->cfg = std::move(cfg);
        if (server->cfg.enable_v3_urls) {
            auto urls = relay::RelayUrls::create(
                std::span<const base::RelayUrl>(&server->cfg.relay_url, 1));
            if (urls.is_ok()) {
                server->relay_urls = std::move(urls).value();
            }
        }
        const std::string ws_prefix = make_ws_base(server->cfg.relay_url);
        servers_.insert_or_assign(ws_prefix, std::move(server));
    }

    void set_ignore_client_close(const base::RelayUrl& url, bool ignore) {
        if (auto srv = find_server_by_relay_url(url)) {
            srv->cfg.ignore_client_close = ignore;
        }
    }

    void set_fail_next_send_binary(const base::RelayUrl& url, size_t count) {
        if (auto srv = find_server_by_relay_url(url)) {
            srv->cfg.fail_next_send_binary_count = count;
        }
    }

    void set_drop_pings(const base::RelayUrl& url, bool drop) {
        if (auto srv = find_server_by_relay_url(url)) {
            srv->cfg.drop_pings = drop;
        }
    }

    /// Sends a server-originated frame to the currently active client for `(relay_url, peer)`.
    bool send_server_frame(const base::RelayUrl& url,
                           const base::EndpointId& peer,
                           const relay::RelayToClientFrame& frame) {
        auto srv = find_server_by_relay_url(url);
        if (!srv) {
            return false;
        }
        auto it = srv->by_endpoint.find(peer);
        if (it == srv->by_endpoint.end()) {
            return false;
        }
        auto conn = it->second.lock();
        if (!conn || !conn->is_open()) {
            return false;
        }
        conn->deliver_binary_from_server(frame.encode());
        return true;
    }

    /// Forces a server-side close of the client connection for `(relay_url, peer)`.
    bool force_server_close(const base::RelayUrl& url,
                            const base::EndpointId& peer,
                            uint16_t code = 1001,
                            std::string reason = "server closed") {
        auto srv = find_server_by_relay_url(url);
        if (!srv) {
            return false;
        }
        auto it = srv->by_endpoint.find(peer);
        if (it == srv->by_endpoint.end()) {
            return false;
        }
        auto conn = it->second.lock();
        if (!conn) {
            return false;
        }
        conn->server_close(code, std::move(reason));
        return true;
    }

    [[nodiscard]] size_t connect_attempts() const noexcept { return connect_attempts_; }
    [[nodiscard]] const std::vector<io::WsConnectOptions>& recorded_connects() const noexcept {
        return recorded_connects_;
    }

    std::shared_ptr<io::WebSocketConnection> connect(io::WsConnectOptions options,
                                                     io::WsCallbacks callbacks) override {
        ++connect_attempts_;
        recorded_connects_.push_back(options);

        auto conn = std::make_shared<MockWsConn>(loop_, std::move(callbacks));

        // Strip query string to match server base URL.
        const std::string_view full_url(options.url);
        const size_t qpos = full_url.find('?');
        const std::string base_url(full_url.substr(0, qpos));
        const std::string query =
            (qpos != std::string_view::npos) ? std::string(full_url.substr(qpos + 1)) : "";

        auto srv_it = servers_.find(base_url);
        if (srv_it == servers_.end()) {
            loop_.post([conn, base_url]() {
                conn->fail_error("MockWsRelayClient: undialable relay URL " + base_url);
            });
            return conn;
        }
        auto server = srv_it->second;

        // Check bearer token (either Authorization header or ?token= query param).
        if (server->cfg.required_auth_token.has_value()) {
            const std::string expected_hdr = "Bearer " + *server->cfg.required_auth_token;
            const std::string expected_q =
                "token=" + base::percent_encode_query_component(*server->cfg.required_auth_token);
            bool token_ok = false;
            if (!options.auth_token.empty() &&
                options.auth_token == *server->cfg.required_auth_token) {
                token_ok = true;
            }
            for (const auto& h : options.extra_headers) {
                if ((h.name == "Authorization" || h.name == "authorization") &&
                    h.value == expected_hdr) {
                    token_ok = true;
                }
            }
            if (query.find(expected_q) != std::string::npos) {
                token_ok = true;
            }
            if (!token_ok) {
                loop_.post([conn]() {
                    conn->fail_error("WebSocket upgrade rejected with HTTP 401");
                });
                return conn;
            }
        }

        // Negotiate subprotocol version.
        auto negotiated = select_version(*server, options.subprotocols);
        if (!negotiated.has_value()) {
            loop_.post([conn]() {
                conn->fail_error("WebSocket upgrade rejected with HTTP 426");
            });
            return conn;
        }

        const relay::ProtocolVersion version = *negotiated;
        conn->attach_server(server, version);

        loop_.post([conn, version]() { conn->complete_open(relay::to_string(version)); });
        return conn;
    }

private:
    class MockWsConn;

    struct ServerInstance {
        MockRelayEndpointConfig cfg;
        std::optional<relay::RelayUrls> relay_urls;
        relay::KeyCache key_cache{128};
        std::map<base::EndpointId, std::weak_ptr<MockWsConn>> by_endpoint;
    };

    class MockWsConn final : public io::WebSocketConnection,
                             public std::enable_shared_from_this<MockWsConn> {
    public:
        MockWsConn(io::MockEventLoop& loop, io::WsCallbacks callbacks)
            : loop_(loop), callbacks_(std::move(callbacks)) {}

        void attach_server(std::shared_ptr<ServerInstance> server, relay::ProtocolVersion version) {
            server_ = std::move(server);
            version_ = version;
        }

        void complete_open(std::string selected_proto) {
            if (closed_ || !server_) {
                return;
            }
            open_ = true;
            std::optional<relay::RelayUrls> hs_urls =
                relay::binds_relay_url(version_) ? server_->relay_urls : std::nullopt;
            handshake_.emplace(std::move(hs_urls));

            auto on_open = callbacks_.on_open;
            if (on_open) {
                on_open(selected_proto);
            }
            if (closed_ || !open_) {
                return;
            }

            // Server sends ServerChallenge right after WebSocket opens.
            auto start_res = handshake_->start();
            if (start_res.is_ok() && start_res.value().outgoing_frame.has_value()) {
                deliver_binary_from_server(*start_res.value().outgoing_frame);
            }
        }

        void fail_error(std::string msg) {
            if (closed_) {
                return;
            }
            closed_ = true;
            open_ = false;
            auto on_err = callbacks_.on_error;
            callbacks_ = {};
            if (on_err) {
                on_err(msg);
            }
        }

        void server_close(uint16_t code, std::string reason) {
            if (closed_) {
                return;
            }
            closed_ = true;
            open_ = false;
            unregister_from_server();
            auto on_close = callbacks_.on_close;
            callbacks_ = {};
            if (on_close) {
                on_close(code, reason);
            }
        }

        void deliver_binary_from_server(std::vector<uint8_t> payload) {
            std::weak_ptr<MockWsConn> weak = weak_from_this();
            const int64_t delay = (server_ ? server_->cfg.delivery_delay_ms : 0);
            auto deliver = [weak, data = std::move(payload)]() {
                auto self = weak.lock();
                if (!self || self->closed_ || !self->open_) {
                    return;
                }
                auto on_bin = self->callbacks_.on_binary;
                if (on_bin) {
                    on_bin(data);
                }
            };
            if (delay > 0) {
                loop_.schedule_after(delay, std::move(deliver));
            } else {
                loop_.post(std::move(deliver));
            }
        }

        bool send_binary(std::span<const uint8_t> data) override {
            if (!open_ || closed_ || !server_) {
                return false;
            }
            if (server_->cfg.fail_next_send_binary_count > 0) {
                --server_->cfg.fail_next_send_binary_count;
                return false;
            }
            std::vector<uint8_t> copy(data.begin(), data.end());
            std::weak_ptr<MockWsConn> weak = weak_from_this();
            loop_.post([weak, bytes = std::move(copy)]() {
                if (auto self = weak.lock()) {
                    self->on_client_binary(bytes);
                }
            });
            return true;
        }

        void close(uint16_t code, std::string_view reason) override {
            if (closed_) {
                return;
            }
            if (server_ && server_->cfg.ignore_client_close) {
                // Intentionally ignore client close and stay open until timeout/abort!
                return;
            }
            closed_ = true;
            open_ = false;
            unregister_from_server();
            callbacks_ = {};
            (void)code;
            (void)reason;
        }

        bool is_open() const override { return open_ && !closed_; }

    private:
        void unregister_from_server() {
            if (!server_ || !endpoint_id_.has_value()) {
                return;
            }
            auto it = server_->by_endpoint.find(*endpoint_id_);
            if (it != server_->by_endpoint.end() && it->second.lock().get() == this) {
                server_->by_endpoint.erase(it);
            }
        }

        void on_client_binary(std::span<const uint8_t> bytes) {
            if (closed_ || !open_ || !server_) {
                return;
            }

            if (!authenticated_) {
                if (!handshake_.has_value()) {
                    server_close(1002, "missing handshake");
                    return;
                }
                std::optional<std::vector<uint8_t>> denial;
                auto res = handshake_->on_client_frame(bytes, denial);
                if (res.is_err()) {
                    if (denial.has_value()) {
                        deliver_binary_from_server(*denial);
                    }
                    return;
                }
                const auto auth = res.value();
                relay::AccessDecision decision =
                    server_->cfg.access_control ? server_->cfg.access_control(auth.client_key)
                                                : relay::AccessDecision::allow_access();
                auto authz = handshake_->authorize(decision);
                if (authz.is_err()) {
                    server_close(1002, authz.error().message);
                    return;
                }
                if (authz.value().allowed) {
                    authenticated_ = true;
                    endpoint_id_ = auth.client_key;

                    // Notify previous connection with same EndpointId in V2/V3.
                    auto prev_it = server_->by_endpoint.find(auth.client_key);
                    if (prev_it != server_->by_endpoint.end()) {
                        if (auto prev = prev_it->second.lock(); prev && prev.get() != this &&
                            prev->is_open() && prev->version_ >= relay::ProtocolVersion::V2) {
                            prev->deliver_binary_from_server(
                                relay::RelayToClientFrame::make_status(
                                    relay::StatusCode::same_endpoint_id_connected())
                                    .encode());
                        }
                    }
                    server_->by_endpoint[auth.client_key] = weak_from_this();
                }
                deliver_binary_from_server(authz.value().outgoing_frame);
                return;
            }

            // Authenticated relay protocol frame.
            auto frame_res = relay::ClientToRelayFrame::decode(bytes, server_->key_cache);
            if (frame_res.is_err()) {
                server_close(1002, frame_res.error().message);
                return;
            }
            const auto& frame = frame_res.value();
            if (const auto* ping = std::get_if<relay::ClientToRelayFrame::PingMsg>(&frame.body)) {
                if (!server_->cfg.drop_pings) {
                    deliver_binary_from_server(
                        relay::RelayToClientFrame::make_pong(ping->payload).encode());
                }
            } else if (const auto* d =
                           std::get_if<relay::ClientToRelayFrame::DatagramsMsg>(&frame.body)) {
                auto dst_it = server_->by_endpoint.find(d->dst_endpoint_id);
                if (dst_it != server_->by_endpoint.end()) {
                    if (auto dst = dst_it->second.lock(); dst && dst->is_open()) {
                        dst->deliver_binary_from_server(
                            relay::RelayToClientFrame::make_datagrams(*endpoint_id_, d->datagrams)
                                .encode());
                    }
                }
            }
        }

        io::MockEventLoop& loop_;
        io::WsCallbacks callbacks_;
        std::shared_ptr<ServerInstance> server_;
        relay::ProtocolVersion version_ = relay::ProtocolVersion::V2;
        std::optional<relay::ServerHandshake> handshake_;
        std::optional<base::EndpointId> endpoint_id_;
        bool open_ = false;
        bool closed_ = false;
        bool authenticated_ = false;
    };

    static std::string make_ws_base(const base::RelayUrl& url) {
        auto res = relay::relay_ws_url(url);
        return res.is_ok() ? res.value() : url.as_str();
    }

    std::shared_ptr<ServerInstance> find_server_by_relay_url(const base::RelayUrl& url) const {
        auto it = servers_.find(make_ws_base(url));
        return (it == servers_.end()) ? nullptr : it->second;
    }

    static std::optional<relay::ProtocolVersion> select_version(
        const ServerInstance& srv, const std::vector<std::string>& offered) {
        std::vector<relay::ProtocolVersion> server_versions;
        for (relay::ProtocolVersion v :
             relay::offered_protocol_versions(srv.cfg.min_protocol_version)) {
            if (!relay::binds_relay_url(v) || srv.relay_urls.has_value()) {
                server_versions.push_back(v);
            }
        }
        std::optional<relay::ProtocolVersion> best;
        for (const auto& s : offered) {
            auto parsed = relay::parse_protocol_version(s);
            if (!parsed.has_value()) {
                continue;
            }
            if (std::find(server_versions.begin(), server_versions.end(), *parsed) !=
                server_versions.end()) {
                if (!best.has_value() || *parsed > *best) {
                    best = *parsed;
                }
            }
        }
        return best;
    }

    io::MockEventLoop& loop_;
    std::map<std::string, std::shared_ptr<ServerInstance>> servers_;
    size_t connect_attempts_ = 0;
    std::vector<io::WsConnectOptions> recorded_connects_;
};

}  // namespace iroh::net::relay_transport::testing
