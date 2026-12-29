#pragma once

#include <algorithm>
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

#include <gtest/gtest.h>

#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/io/http_client.hpp"
#include "iroh/io/websocket.hpp"
#include "iroh/relay/http.hpp"
#include "iroh/relay/key_cache.hpp"
#include "iroh/relay/protos/common.hpp"
#include "iroh/relay/protos/handshake.hpp"
#include "iroh/relay/protos/relay.hpp"

namespace iroh::endpoint::testing {

struct MockRelayConfig {
    base::RelayUrl relay_url;
    relay::ProtocolVersion min_protocol_version = relay::ProtocolVersion::V1;
    bool enable_v3_urls = true;
    int64_t ping_latency_ms = 10;
    int64_t delivery_delay_ms = 0;
    bool ping_reachable = true;
    std::optional<std::string> required_auth_token = std::nullopt;
    std::string auth_denial_reason = "unauthorized";
    std::function<relay::AccessDecision(const base::EndpointId&, std::optional<std::string_view>)>
        access_control = {};
};

/// Unified deterministic in-memory HTTP (relay `/ping` + Pkarr `/pkarr/<z32>`) and
/// WebSocket (full `iroh-relay` v1/v2/v3 handshake + datagram forwarding) harness
/// over `io::MockEventLoop` for offline `Endpoint` integration testing.
class MockNetworkInfra {
public:
    explicit MockNetworkInfra(io::MockEventLoop& loop)
        : loop_(loop), http_(this), ws_(this) {}

    io::MockEventLoop& loop() noexcept { return loop_; }
    io::HttpClient& http() noexcept { return http_; }
    io::WebSocketClient& ws() noexcept { return ws_; }

    void add_relay(MockRelayConfig cfg) {
        auto srv = std::make_shared<RelayServer>();
        srv->cfg = std::move(cfg);
        if (srv->cfg.enable_v3_urls) {
            auto urls = relay::RelayUrls::create(
                std::span<const base::RelayUrl>(&srv->cfg.relay_url, 1));
            if (urls.is_ok()) {
                srv->relay_urls = std::move(urls).value();
            }
        }
        const std::string ping_url = srv->cfg.relay_url.join("ping").value();
        const std::string ws_url = make_ws_base(srv->cfg.relay_url);
        relays_by_ping_[ping_url] = srv;
        relays_by_ws_[ws_url] = srv;
    }

    void remove_relay_server(const base::RelayUrl& url) {
        const std::string ping_url = url.join("ping").value();
        const std::string ws_url = make_ws_base(url);
        relays_by_ping_.erase(ping_url);
        relays_by_ws_.erase(ws_url);
    }

    void set_pkarr_prefix(std::string prefix) { pkarr_prefix_ = std::move(prefix); }

    [[nodiscard]] size_t pkarr_stored_count() const noexcept { return pkarr_records_.size(); }
    [[nodiscard]] size_t ws_connect_count() const noexcept { return ws_connects_.size(); }
    [[nodiscard]] const std::vector<io::WsConnectOptions>& ws_connects() const noexcept {
        return ws_connects_;
    }

    /// Drives `loop_` in deterministic increments until `pred()` returns true or `max_ms` elapses.
    bool drive_until(const std::function<bool()>& pred,
                     int64_t max_ms = 15'000,
                     int64_t step_ms = 5) {
        loop_.drain_ready();
        int64_t elapsed = 0;
        while (!pred() && elapsed < max_ms) {
            loop_.advance_ms(step_ms);
            elapsed += step_ms;
        }
        loop_.drain_ready();
        return pred();
    }

private:
    class MockWsConn;

    struct RelayServer {
        MockRelayConfig cfg;
        std::optional<relay::RelayUrls> relay_urls;
        relay::KeyCache key_cache{relay::kDefaultClientKeyCacheCapacity};
        std::map<base::EndpointId, std::weak_ptr<MockWsConn>> clients;
    };

    class MockWsConn final : public io::WebSocketConnection,
                             public std::enable_shared_from_this<MockWsConn> {
    public:
        MockWsConn(io::MockEventLoop& loop,
                   io::WsCallbacks cbs,
                   std::shared_ptr<RelayServer> server)
            : loop_(loop), cbs_(std::move(cbs)), server_(std::move(server)) {}

        void start_handshake(const io::WsConnectOptions& options,
                             std::optional<std::string> extracted_token) {
            if (!server_) {
                loop_.post([self = shared_from_this()]() {
                    self->emit_error(io::IoErrorCode::kConnectFailed, "Relay server unreachable");
                });
                return;
            }

            // Protocol negotiation: choose highest mutually supported version.
            std::vector<relay::ProtocolVersion> server_versions;
            for (auto v : relay::offered_protocol_versions(server_->cfg.min_protocol_version)) {
                if (!relay::binds_relay_url(v) || server_->relay_urls.has_value()) {
                    server_versions.push_back(v);
                }
            }
            std::optional<relay::ProtocolVersion> chosen;
            for (const auto& sp : options.subprotocols) {
                auto parsed = relay::parse_protocol_version(sp);
                if (!parsed.has_value()) {
                    continue;
                }
                if (std::find(server_versions.begin(), server_versions.end(), *parsed) !=
                    server_versions.end()) {
                    if (!chosen.has_value() || *parsed > *chosen) {
                        chosen = *parsed;
                    }
                }
            }
            if (!chosen.has_value()) {
                loop_.post([self = shared_from_this()]() {
                    self->emit_error(
                        io::IoErrorCode::kProtocolError,
                        "WebSocket upgrade rejected with HTTP 426");
                });
                return;
            }

            negotiated_version_ = *chosen;
            extracted_token_ = std::move(extracted_token);

            std::optional<relay::RelayUrls> v3_urls =
                relay::binds_relay_url(negotiated_version_) ? server_->relay_urls : std::nullopt;
            server_hs_ = std::make_unique<relay::ServerHandshake>(std::move(v3_urls));

            loop_.post([self = shared_from_this(), proto = relay::to_string(negotiated_version_)]() {
                if (self->closed_) {
                    return;
                }
                self->open_ = true;
                if (auto cb = self->cbs_.on_open) {
                    cb(proto);
                }
                if (self->closed_) {
                    return;
                }
                auto start_res = self->server_hs_->start(std::nullopt, nullptr);
                if (start_res.is_err()) {
                    self->server_close(1002, start_res.error().message);
                    return;
                }
                if (start_res.value().outgoing_frame.has_value()) {
                    self->deliver_binary(*start_res.value().outgoing_frame);
                }
            });
        }

        bool send_binary(std::span<const uint8_t> data) override {
            if (!open_ || closed_) {
                return false;
            }
            std::vector<uint8_t> copy(data.begin(), data.end());
            loop_.post([self = shared_from_this(), copy = std::move(copy)]() {
                self->handle_client_binary(copy);
            });
            return true;
        }

        void close(uint16_t code, std::string_view reason) override {
            if (closed_) {
                return;
            }
            closed_ = true;
            open_ = false;
            unregister_from_server();
            auto cb = cbs_.on_close;
            cbs_ = {};
            if (cb) {
                loop_.post([cb = std::move(cb), code, r = std::string(reason)]() mutable {
                    cb(code, r);
                });
            }
        }

        bool is_open() const override { return open_ && !closed_; }

        void deliver_binary(std::vector<uint8_t> frame) {
            if (closed_) {
                return;
            }
            const int64_t delay = server_ ? server_->cfg.delivery_delay_ms : 0;
            auto fire = [self = shared_from_this(), frame = std::move(frame)]() {
                if (self->closed_ || !self->open_) {
                    return;
                }
                if (auto cb = self->cbs_.on_binary) {
                    cb(frame);
                }
            };
            if (delay > 0) {
                loop_.schedule_after(delay, std::move(fire));
            } else {
                loop_.post(std::move(fire));
            }
        }

        void server_close(uint16_t code, std::string reason) {
            if (closed_) {
                return;
            }
            closed_ = true;
            open_ = false;
            unregister_from_server();
            auto cb = cbs_.on_close;
            cbs_ = {};
            if (cb) {
                loop_.post([cb = std::move(cb), code, reason = std::move(reason)]() mutable {
                    cb(code, reason);
                });
            }
        }

    private:
        void emit_error(io::IoErrorCode /*code*/, std::string msg) {
            if (closed_) {
                return;
            }
            closed_ = true;
            open_ = false;
            auto cb = cbs_.on_error;
            cbs_ = {};
            if (cb) {
                cb(msg);
            }
        }

        void unregister_from_server() {
            if (!server_ || !authed_id_.has_value()) {
                return;
            }
            auto it = server_->clients.find(*authed_id_);
            if (it != server_->clients.end()) {
                if (auto locked = it->second.lock(); !locked || locked.get() == this) {
                    server_->clients.erase(it);
                }
            }
        }

        void handle_client_binary(const std::vector<uint8_t>& raw) {
            if (closed_ || !server_) {
                return;
            }
            if (!authed_id_.has_value()) {
                std::optional<std::vector<uint8_t>> denial_frame;
                auto verify_res = server_hs_->on_client_frame(raw, denial_frame);
                if (verify_res.is_err()) {
                    if (denial_frame.has_value()) {
                        deliver_binary(*denial_frame);
                    }
                    server_close(1002, verify_res.error().message);
                    return;
                }
                const base::EndpointId peer_id = verify_res.value().client_key;

                // Evaluate access control / auth token.
                relay::AccessDecision decision = relay::AccessDecision::allow_access();
                if (server_->cfg.access_control) {
                    std::optional<std::string_view> tok =
                        extracted_token_.has_value()
                            ? std::optional<std::string_view>(*extracted_token_)
                            : std::nullopt;
                    decision = server_->cfg.access_control(peer_id, tok);
                } else if (server_->cfg.required_auth_token.has_value()) {
                    if (!extracted_token_.has_value() ||
                        *extracted_token_ != *server_->cfg.required_auth_token) {
                        decision = relay::AccessDecision::deny_access(
                            server_->cfg.auth_denial_reason);
                    }
                }

                auto authz_res = server_hs_->authorize(decision);
                if (authz_res.is_err()) {
                    server_close(1002, authz_res.error().message);
                    return;
                }
                deliver_binary(authz_res.value().outgoing_frame);
                if (!decision.allow) {
                    const std::string deny_msg = decision.deny_reason.value_or("denied");
                    loop_.post([self = shared_from_this(), deny_msg]() {
                        self->server_close(1008, deny_msg);
                    });
                    return;
                }

                authed_id_ = peer_id;
                // Notify previous connection with same EndpointId (v2+) and replace active slot!
                auto existing = server_->clients.find(peer_id);
                if (existing != server_->clients.end()) {
                    if (auto prev = existing->second.lock();
                        prev && prev.get() != this && prev->is_open()) {
                        if (prev->negotiated_version_ >= relay::ProtocolVersion::V2) {
                            auto st_frame = relay::RelayToClientFrame::make_status(
                                                relay::StatusCode::same_endpoint_id_connected())
                                                .encode();
                            prev->deliver_binary(std::move(st_frame));
                        }
                    }
                }
                server_->clients[peer_id] = weak_from_this();
                return;
            }

            // Steady-state relay frame handling.
            auto dec = relay::ClientToRelayFrame::decode(raw, server_->key_cache);
            if (dec.is_err()) {
                server_close(1002, dec.error().message);
                return;
            }
            const auto& frame = dec.value();
            if (const auto* dg = std::get_if<relay::ClientToRelayFrame::DatagramsMsg>(&frame.body)) {
                auto dst_it = server_->clients.find(dg->dst_endpoint_id);
                if (dst_it != server_->clients.end()) {
                    if (auto dst = dst_it->second.lock(); dst && dst->is_open()) {
                        auto fwd =
                            relay::RelayToClientFrame::make_datagrams(*authed_id_, dg->datagrams)
                                .encode();
                        dst->deliver_binary(std::move(fwd));
                        return;
                    }
                }
                // Match real iroh-relay: notify sender with EndpointGone when peer is absent.
                auto gone =
                    relay::RelayToClientFrame::make_endpoint_gone(dg->dst_endpoint_id).encode();
                deliver_binary(std::move(gone));
            } else if (const auto* ping =
                           std::get_if<relay::ClientToRelayFrame::PingMsg>(&frame.body)) {
                auto pong = relay::RelayToClientFrame::make_pong(ping->payload).encode();
                deliver_binary(std::move(pong));
            }
        }

        io::MockEventLoop& loop_;
        io::WsCallbacks cbs_;
        std::shared_ptr<RelayServer> server_;
        relay::ProtocolVersion negotiated_version_ = relay::ProtocolVersion::V3;
        std::optional<std::string> extracted_token_;
        std::unique_ptr<relay::ServerHandshake> server_hs_;
        std::optional<base::EndpointId> authed_id_;
        bool open_ = false;
        bool closed_ = false;
    };

    class MockHttp final : public io::HttpClient {
    public:
        explicit MockHttp(MockNetworkInfra* owner) : owner_(owner) {}

        io::RequestHandle send(io::HttpRequest request,
                               std::function<void(io::HttpResponse)> callback) override {
            auto state = std::make_shared<io::RequestHandle::State>();

            // 1. Relay `/ping` probe.
            if (request.method == io::HttpMethod::kGet) {
                auto it = owner_->relays_by_ping_.find(request.url);
                if (it != owner_->relays_by_ping_.end()) {
                    const auto& cfg = it->second->cfg;
                    if (!cfg.ping_reachable) {
                        owner_->loop_.post([state, cb = std::move(callback)]() mutable {
                            if (state->cancelled.load()) return;
                            io::HttpResponse resp;
                            resp.error =
                                io::IoError::Make(io::IoErrorCode::kConnectFailed, "unreachable");
                            if (cb) cb(std::move(resp));
                        });
                        return io::RequestHandle(state);
                    }
                    owner_->loop_.schedule_after(
                        cfg.ping_latency_ms,
                        [state, cb = std::move(callback)]() mutable {
                            if (state->cancelled.load()) return;
                            io::HttpResponse resp;
                            resp.status_code = 200;
                            if (cb) cb(std::move(resp));
                        });
                    return io::RequestHandle(state);
                }
            }

            // 2. Mock Pkarr HTTP relay (`PUT/GET <pkarr_prefix>/<z32>`).
            if (!owner_->pkarr_prefix_.empty() &&
                request.url.rfind(owner_->pkarr_prefix_, 0) == 0) {
                const std::string key = request.url.substr(owner_->pkarr_prefix_.size());
                if (request.method == io::HttpMethod::kPut) {
                    owner_->pkarr_records_[key] = request.body;
                    owner_->loop_.schedule_after(
                        5, [state, cb = std::move(callback)]() mutable {
                            if (state->cancelled.load()) return;
                            io::HttpResponse resp;
                            resp.status_code = 200;
                            if (cb) cb(std::move(resp));
                        });
                    return io::RequestHandle(state);
                }
                if (request.method == io::HttpMethod::kGet) {
                    auto rec_it = owner_->pkarr_records_.find(key);
                    io::HttpResponse resp;
                    if (rec_it != owner_->pkarr_records_.end()) {
                        resp.status_code = 200;
                        resp.body = rec_it->second;
                    } else {
                        resp.status_code = 404;
                    }
                    owner_->loop_.schedule_after(
                        5, [state, resp = std::move(resp), cb = std::move(callback)]() mutable {
                            if (state->cancelled.load()) return;
                            if (cb) cb(std::move(resp));
                        });
                    return io::RequestHandle(state);
                }
            }

            // Unknown host -> connection refused.
            owner_->loop_.post([state, cb = std::move(callback)]() mutable {
                if (state->cancelled.load()) return;
                io::HttpResponse resp;
                resp.error = io::IoError::Make(io::IoErrorCode::kConnectFailed, "unknown host");
                if (cb) cb(std::move(resp));
            });
            return io::RequestHandle(state);
        }

    private:
        MockNetworkInfra* owner_ = nullptr;
    };

    class MockWs final : public io::WebSocketClient {
    public:
        explicit MockWs(MockNetworkInfra* owner) : owner_(owner) {}

        std::shared_ptr<io::WebSocketConnection> connect(io::WsConnectOptions options,
                                                         io::WsCallbacks callbacks) override {
            owner_->ws_connects_.push_back(options);

            const std::string_view full(options.url);
            const size_t qpos = full.find('?');
            const std::string base_url(full.substr(0, qpos));
            const std::string query =
                qpos != std::string_view::npos ? std::string(full.substr(qpos + 1)) : "";

            // Extract auth token from auth_token, Authorization header, or `?token=` query param.
            std::optional<std::string> token;
            if (!options.auth_token.empty()) {
                token = options.auth_token;
            }
            if (!token.has_value()) {
                for (const auto& h : options.extra_headers) {
                    if ((h.name == "Authorization" || h.name == "authorization") &&
                        h.value.rfind("Bearer ", 0) == 0) {
                        token = h.value.substr(7);
                        break;
                    }
                }
            }
            if (!token.has_value() && query.rfind("token=", 0) == 0) {
                token = query.substr(6);
            }

            std::shared_ptr<RelayServer> srv;
            if (auto it = owner_->relays_by_ws_.find(base_url); it != owner_->relays_by_ws_.end()) {
                srv = it->second;
            }

            auto conn = std::make_shared<MockWsConn>(owner_->loop_, std::move(callbacks), srv);
            conn->start_handshake(options, std::move(token));
            return conn;
        }

    private:
        MockNetworkInfra* owner_ = nullptr;
    };

    static std::string make_ws_base(const base::RelayUrl& url) {
        return url.to_websocket_url("relay").value();
    }

    io::MockEventLoop& loop_;
    MockHttp http_;
    MockWs ws_;
    std::string pkarr_prefix_ = "https://dns.iroh.link/pkarr/";
    std::map<std::string, std::shared_ptr<RelayServer>> relays_by_ping_;
    std::map<std::string, std::shared_ptr<RelayServer>> relays_by_ws_;
    std::map<std::string, std::vector<uint8_t>> pkarr_records_;
    std::vector<io::WsConnectOptions> ws_connects_;
};

inline base::SecretKey make_test_key(uint8_t seed_byte) {
    std::array<uint8_t, 32> seed{};
    seed.fill(seed_byte);
    return base::SecretKey::from_bytes(seed);
}

inline base::RelayUrl parse_relay_url(std::string_view s) {
    auto res = base::RelayUrl::parse(s);
    EXPECT_TRUE(res.is_ok()) << "Invalid relay URL: " << s;
    return res.value();
}

}  // namespace iroh::endpoint::testing
