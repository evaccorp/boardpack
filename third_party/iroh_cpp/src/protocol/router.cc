#include "iroh/protocol/router.hpp"

#include <algorithm>
#include <map>
#include <unordered_set>
#include <utility>

namespace iroh::protocol {

namespace detail {

struct RouterState : public std::enable_shared_from_this<RouterState> {
    endpoint::Endpoint endpoint;
    std::vector<std::vector<uint8_t>> alpns;
    std::map<std::vector<uint8_t>, std::shared_ptr<ProtocolHandler>> handlers;
    size_t max_pending_handshakes = RouterBuilder::kDefaultMaxPendingHandshakes;
    size_t pending_handshakes = 0;
    std::optional<Error> init_error;
    bool init_failed = false;
    bool shutdown_started = false;
    bool shutdown_complete = false;
    std::vector<std::function<void()>> shutdown_waiters;

    struct PendingHandshakeGuard {
        std::weak_ptr<RouterState> state;

        explicit PendingHandshakeGuard(std::weak_ptr<RouterState> s) : state(std::move(s)) {}
        PendingHandshakeGuard(const PendingHandshakeGuard&) = delete;
        PendingHandshakeGuard& operator=(const PendingHandshakeGuard&) = delete;
        PendingHandshakeGuard(PendingHandshakeGuard&&) = delete;
        PendingHandshakeGuard& operator=(PendingHandshakeGuard&&) = delete;

        ~PendingHandshakeGuard() {
            if (auto s = state.lock(); s && s->pending_handshakes > 0) {
                --s->pending_handshakes;
            }
        }
    };

    ~RouterState() { shutdown_started = true; }

    void start_accept_loop() {
        if (shutdown_started || init_failed || endpoint.is_closed()) {
            return;
        }
        std::weak_ptr<RouterState> weak_self = weak_from_this();
        endpoint.accept([weak_self](std::optional<endpoint::Incoming> inc) {
            auto self = weak_self.lock();
            if (!self) {
                if (inc.has_value()) {
                    inc->refuse(0, "router dropped");
                }
                return;
            }
            if (!inc.has_value()) {
                // Endpoint closed.
                return;
            }
            if (self->shutdown_started) {
                inc->refuse(0, "router shutting down");
                return;
            }

            // Re-arm accept immediately so concurrent handshakes proceed in parallel.
            self->start_accept_loop();
            self->handle_incoming(std::move(*inc));
        });
    }

    void handle_incoming(endpoint::Incoming incoming) {
        if (max_pending_handshakes > 0 && pending_handshakes >= max_pending_handshakes) {
            incoming.refuse(0, "too many pending handshakes");
            return;
        }
        ++pending_handshakes;
        std::weak_ptr<RouterState> weak_self = weak_from_this();
        auto guard = std::make_shared<PendingHandshakeGuard>(weak_self);

        // Complete the TLS/QUIC handshake first so we can inspect the negotiated ALPN.
        // `incoming` is copyable and `Incoming::accept` is idempotent once established,
        // so the matched handler's `on_connecting(incoming, ...)` still receives the full
        // `Incoming` metadata (`local_addr`, `remote_addr`, `remote_addr_validated`, `refuse`).
        incoming.accept([weak_self, incoming, guard = std::move(guard)](
                            Result<endpoint::Connection, endpoint::ConnectError> res) mutable {
            auto self = weak_self.lock();
            if (!self) {
                if (res.is_ok()) {
                    res.value().close(0, "router dropped");
                }
                return;
            }
            if (res.is_err()) {
                return;
            }
            endpoint::Connection conn = res.value();
            if (self->shutdown_started) {
                conn.close(0, "router shutting down");
                return;
            }

            const std::vector<uint8_t> alpn = conn.alpn();
            auto it = self->handlers.find(alpn);
            if (it == self->handlers.end() || !it->second) {
                conn.close(0, "unsupported ALPN");
                return;
            }

            std::shared_ptr<ProtocolHandler> handler = it->second;
            handler->on_connecting(
                std::move(incoming),
                [weak_self, handler, conn, guard = std::move(guard)](
                    Result<endpoint::Connection, endpoint::ConnectError> accepted) mutable {
                    // Handshake + on_connecting finished; release the pending-handshake slot
                    // before dispatching into application handler->accept().
                    guard.reset();
                    auto locked = weak_self.lock();
                    if (!locked || locked->shutdown_started) {
                        if (accepted.is_ok()) {
                            accepted.value().close(0, "router shutting down");
                        } else if (!conn.is_closed()) {
                            conn.close(0, "router shutting down");
                        }
                        return;
                    }
                    if (accepted.is_err()) {
                        if (!conn.is_closed()) {
                            conn.close(0, "rejected by protocol handler");
                        }
                        return;
                    }
                    handler->accept(accepted.value());
                });
        });
    }

    void begin_shutdown(std::function<void()> on_done) {
        if (on_done) {
            shutdown_waiters.push_back(std::move(on_done));
        }
        if (shutdown_complete) {
            notify_shutdown_waiters();
            return;
        }
        if (shutdown_started) {
            return;
        }
        shutdown_started = true;

        // Collect unique registered handlers so a handler registered under multiple ALPNs
        // is shut down exactly once.
        std::vector<std::shared_ptr<ProtocolHandler>> unique_handlers;
        unique_handlers.reserve(handlers.size());
        std::unordered_set<const ProtocolHandler*> seen;
        for (const auto& [_, h] : handlers) {
            if (h && seen.insert(h.get()).second) {
                unique_handlers.push_back(h);
            }
        }

        // Keep RouterState alive through asynchronous shutdown even if caller drops Router.
        auto keepalive = shared_from_this();
        if (unique_handlers.empty()) {
            close_endpoint_and_finish(std::move(keepalive));
            return;
        }

        struct ShutdownBarrier {
            size_t remaining = 0;
            std::shared_ptr<RouterState> state;
        };
        auto barrier = std::make_shared<ShutdownBarrier>();
        barrier->remaining = unique_handlers.size();
        barrier->state = std::move(keepalive);

        for (auto& handler : unique_handlers) {
            auto called = std::make_shared<bool>(false);
            handler->shutdown([barrier, called]() {
                if (*called) {
                    return;
                }
                *called = true;
                if (barrier->remaining > 0) {
                    --barrier->remaining;
                }
                if (barrier->remaining == 0 && barrier->state) {
                    auto st = std::move(barrier->state);
                    st->close_endpoint_and_finish(st);
                }
            });
        }
    }

    void close_endpoint_and_finish(std::shared_ptr<RouterState> keepalive) {
        endpoint.close([keepalive = std::move(keepalive)]() {
            keepalive->shutdown_complete = true;
            keepalive->notify_shutdown_waiters();
        });
    }

    void notify_shutdown_waiters() {
        auto waiters = std::move(shutdown_waiters);
        shutdown_waiters.clear();
        for (auto& cb : waiters) {
            if (cb) {
                cb();
            }
        }
    }
};

}  // namespace detail

namespace {

quic::IncomingAction to_quic_incoming_action(IncomingFilterOutcome outcome) noexcept {
    switch (outcome) {
        case IncomingFilterOutcome::Accept:
            return quic::IncomingAction::Accept;
        case IncomingFilterOutcome::Retry:
            return quic::IncomingAction::Retry;
        case IncomingFilterOutcome::Reject:
            return quic::IncomingAction::Reject;
        case IncomingFilterOutcome::Ignore:
            return quic::IncomingAction::Ignore;
    }
    return quic::IncomingAction::Reject;
}

}  // namespace

// -----------------------------------------------------------------------------
// ProtocolHandler & FunctionProtocolHandler
// -----------------------------------------------------------------------------

void ProtocolHandler::on_connecting(
    endpoint::Incoming incoming,
    std::function<void(Result<endpoint::Connection, endpoint::ConnectError>)> cb) {
    incoming.accept(std::move(cb));
}

void ProtocolHandler::shutdown(std::function<void()> on_done) {
    if (on_done) {
        on_done();
    }
}

FunctionProtocolHandler::FunctionProtocolHandler(AcceptFn on_accept,
                                                 ShutdownFn on_shutdown,
                                                 OnConnectingFn on_connecting_fn)
    : on_accept_(std::move(on_accept)),
      on_shutdown_(std::move(on_shutdown)),
      on_connecting_(std::move(on_connecting_fn)) {}

void FunctionProtocolHandler::on_connecting(
    endpoint::Incoming incoming,
    std::function<void(Result<endpoint::Connection, endpoint::ConnectError>)> cb) {
    if (on_connecting_) {
        auto fn = on_connecting_;
        fn(std::move(incoming), std::move(cb));
        return;
    }
    ProtocolHandler::on_connecting(std::move(incoming), std::move(cb));
}

void FunctionProtocolHandler::accept(endpoint::Connection connection) {
    if (on_accept_) {
        auto fn = on_accept_;
        fn(std::move(connection));
    }
}

void FunctionProtocolHandler::shutdown(std::function<void()> on_done) {
    if (on_shutdown_) {
        auto fn = on_shutdown_;
        fn(std::move(on_done));
        return;
    }
    ProtocolHandler::shutdown(std::move(on_done));
}

std::shared_ptr<ProtocolHandler> make_protocol_handler(
    FunctionProtocolHandler::AcceptFn on_accept,
    FunctionProtocolHandler::ShutdownFn on_shutdown,
    FunctionProtocolHandler::OnConnectingFn on_connecting_fn) {
    return std::make_shared<FunctionProtocolHandler>(std::move(on_accept), std::move(on_shutdown),
                                                     std::move(on_connecting_fn));
}

// -----------------------------------------------------------------------------
// RouterBuilder
// -----------------------------------------------------------------------------

RouterBuilder::RouterBuilder(endpoint::Endpoint endpoint) : endpoint_(std::move(endpoint)) {}

RouterBuilder& RouterBuilder::accept(std::span<const uint8_t> alpn,
                                     std::shared_ptr<ProtocolHandler> handler) {
    if (alpn.empty() || !handler) {
        return *this;
    }
    if (alpn.size() > 255) {
        if (!init_error_.has_value()) {
            init_error_ = Error("ALPN entry exceeds 255 bytes");
        }
        return *this;
    }
    std::vector<uint8_t> key(alpn.begin(), alpn.end());
    for (auto& entry : protocols_) {
        if (entry.alpn == key) {
            entry.handler = std::move(handler);
            return *this;
        }
    }
    constexpr size_t kMaxAlpnWireBytes = 65535;
    size_t total_wire = 0;
    for (const auto& entry : protocols_) {
        total_wire += 1 + entry.alpn.size();
    }
    if (total_wire > kMaxAlpnWireBytes || kMaxAlpnWireBytes - total_wire < 1 + key.size()) {
        if (!init_error_.has_value()) {
            init_error_ = Error("ALPN ProtocolNameList exceeds RFC 7301 65535-byte limit");
        }
        return *this;
    }
    protocols_.push_back(ProtocolEntry{std::move(key), std::move(handler)});
    return *this;
}

RouterBuilder& RouterBuilder::accept(std::string_view alpn,
                                     std::shared_ptr<ProtocolHandler> handler) {
    return accept(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(alpn.data()),
                                           alpn.size()),
                  std::move(handler));
}

RouterBuilder& RouterBuilder::accept(std::string_view alpn,
                                     FunctionProtocolHandler::AcceptFn on_accept) {
    return accept(alpn, make_protocol_handler(std::move(on_accept)));
}

RouterBuilder& RouterBuilder::incoming_filter(IncomingFilter filter) {
    incoming_filter_ = std::move(filter);
    return *this;
}

RouterBuilder& RouterBuilder::max_pending_handshakes(size_t max_pending) {
    max_pending_handshakes_ = max_pending;
    return *this;
}

Router RouterBuilder::spawn() {
    auto state = std::make_shared<detail::RouterState>();
    state->endpoint = endpoint_;
    state->max_pending_handshakes = max_pending_handshakes_;

    state->alpns.reserve(protocols_.size());
    for (auto& entry : protocols_) {
        state->alpns.push_back(entry.alpn);
        state->handlers.insert_or_assign(std::move(entry.alpn), std::move(entry.handler));
    }

    if (init_error_.has_value()) {
        state->init_error = init_error_;
    } else if (!state->endpoint.valid() || state->endpoint.is_closed()) {
        state->init_error = Error("Endpoint is invalid or closed");
    } else {
        auto alpn_res = state->endpoint.set_alpns(state->alpns);
        if (alpn_res.is_err()) {
            state->init_error = alpn_res.error();
        }
    }

    if (state->init_error.has_value()) {
        // Fail closed: never leave stale ALPNs active on the underlying Endpoint.
        state->handlers.clear();
        state->alpns.clear();
        (void)state->endpoint.set_alpns({});
        state->init_failed = true;
        state->endpoint.set_incoming_filter(
            [](const quic::IncomingInitialInfo&) { return quic::IncomingAction::Ignore; });
        return Router(std::move(state));
    }

    // Unconditionally install an incoming filter wrapping any user filter so shutdown
    // immediately ignores new QUIC Initials (even during async handler shutdown) and
    // excess concurrent handshakes are rejected before allocating connection state.
    auto filter = std::move(incoming_filter_);
    std::weak_ptr<detail::RouterState> weak_state = state;
    state->endpoint.set_incoming_filter(
        [filter = std::move(filter), weak_state](const quic::IncomingInitialInfo& info) {
            auto locked = weak_state.lock();
            if (!locked || locked->shutdown_started || locked->init_failed) {
                return quic::IncomingAction::Ignore;
            }
            const size_t pending_inc = locked->endpoint.pending_incoming_count();
            if (locked->max_pending_handshakes > 0 &&
                (locked->pending_handshakes >= locked->max_pending_handshakes ||
                 pending_inc >= locked->max_pending_handshakes - locked->pending_handshakes)) {
                return quic::IncomingAction::Reject;
            }
            if (filter) {
                return to_quic_incoming_action(filter(info));
            }
            return quic::IncomingAction::Accept;
        });

    state->start_accept_loop();
    return Router(std::move(state));
}

// -----------------------------------------------------------------------------
// Router
// -----------------------------------------------------------------------------

Router::Router(std::shared_ptr<detail::RouterState> state) : state_(std::move(state)) {}

const endpoint::Endpoint& Router::endpoint() const noexcept {
    static const endpoint::Endpoint kEmptyEndpoint;
    return state_ ? state_->endpoint : kEmptyEndpoint;
}

bool Router::is_shutdown() const noexcept {
    return !state_ || state_->shutdown_started || state_->init_failed;
}

std::optional<Error> Router::init_error() const {
    return state_ ? state_->init_error : std::nullopt;
}

void Router::shutdown(std::function<void()> on_done) {
    if (!state_) {
        if (on_done) {
            on_done();
        }
        return;
    }
    state_->begin_shutdown(std::move(on_done));
}

}  // namespace iroh::protocol
