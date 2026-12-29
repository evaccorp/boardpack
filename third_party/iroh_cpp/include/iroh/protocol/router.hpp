#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "iroh/base/result.hpp"
#include "iroh/endpoint/config.hpp"
#include "iroh/endpoint/connection.hpp"
#include "iroh/endpoint/endpoint.hpp"
#include "iroh/quic/endpoint_engine.hpp"

namespace iroh::protocol {

namespace detail {
struct RouterState;
}  // namespace detail

/// Verdict returned by an `IncomingFilter` for each new incoming QUIC Initial packet
/// (matches `iroh::protocol::IncomingFilterOutcome`).
enum class IncomingFilterOutcome {
    /// Accept the incoming connection and proceed with TLS/QUIC handshake.
    Accept,
    /// Require the peer to retry with a stateless BLAKE3 Retry token.
    Retry,
    /// Actively refuse the connection with `CONNECTION_REFUSED`.
    Reject,
    /// Silently drop the Initial packet (remote receives no response and times out).
    Ignore,
};

/// Filter predicate invoked on incoming QUIC Initial packets before handshake completion.
using IncomingFilter = std::function<IncomingFilterOutcome(const quic::IncomingInitialInfo&)>;

/// Base interface for application protocol handlers registered on a `Router`
/// (matches `iroh::protocol::ProtocolHandler`).
///
/// Do NOT hold a strong `Router` inside a `ProtocolHandler` (would form a reference cycle).
class ProtocolHandler {
public:
    virtual ~ProtocolHandler() = default;

    /// Optional interception point before `accept(Connection)`.
    /// Defaults to completing the incoming handshake via `incoming.accept(std::move(cb))`.
    /// Override to inspect `incoming.remote_addr()` / `local_addr()` / `remote_addr_validated()`
    /// or refuse the connection before `accept(Connection)` runs.
    virtual void on_connecting(
        endpoint::Incoming incoming,
        std::function<void(Result<endpoint::Connection, endpoint::ConnectError>)> cb);

    /// Handles an accepted incoming connection for this handler's registered ALPN.
    virtual void accept(endpoint::Connection connection) = 0;

    /// Called during `Router::shutdown()` BEFORE closing the underlying `Endpoint`.
    /// Must invoke `on_done()` once graceful handler cleanup (e.g. closing active connections
    /// with application error codes) completes. Defaults to invoking `on_done()` immediately.
    virtual void shutdown(std::function<void()> on_done);
};

/// Lambda-backed `ProtocolHandler` for concise protocol registration without subclassing.
class FunctionProtocolHandler final : public ProtocolHandler {
public:
    using AcceptFn = std::function<void(endpoint::Connection)>;
    using ShutdownFn = std::function<void(std::function<void()>)>;
    using OnConnectingFn = std::function<void(
        endpoint::Incoming,
        std::function<void(Result<endpoint::Connection, endpoint::ConnectError>)>)>;

    explicit FunctionProtocolHandler(AcceptFn on_accept,
                                     ShutdownFn on_shutdown = nullptr,
                                     OnConnectingFn on_connecting_fn = nullptr);

    void on_connecting(
        endpoint::Incoming incoming,
        std::function<void(Result<endpoint::Connection, endpoint::ConnectError>)> cb) override;
    void accept(endpoint::Connection connection) override;
    void shutdown(std::function<void()> on_done) override;

private:
    AcceptFn on_accept_;
    ShutdownFn on_shutdown_;
    OnConnectingFn on_connecting_;
};

/// Convenience factory creating a `FunctionProtocolHandler`.
[[nodiscard]] std::shared_ptr<ProtocolHandler> make_protocol_handler(
    FunctionProtocolHandler::AcceptFn on_accept,
    FunctionProtocolHandler::ShutdownFn on_shutdown = nullptr,
    FunctionProtocolHandler::OnConnectingFn on_connecting_fn = nullptr);

class Router;

/// Fluent builder for configuring ALPN protocol handlers and incoming filters on an `Endpoint`
/// (matches `iroh::protocol::RouterBuilder`).
class RouterBuilder {
public:
    static constexpr size_t kDefaultMaxPendingHandshakes = 64;

    explicit RouterBuilder(endpoint::Endpoint endpoint);

    /// Registers `handler` for `alpn`.
    /// Registration order defines server ALPN preference order (first registered = most preferred).
    RouterBuilder& accept(std::span<const uint8_t> alpn, std::shared_ptr<ProtocolHandler> handler);
    RouterBuilder& accept(std::string_view alpn, std::shared_ptr<ProtocolHandler> handler);
    RouterBuilder& accept(std::string_view alpn, FunctionProtocolHandler::AcceptFn on_accept);

    /// Installs an early `IncomingFilter` deciding `Accept` / `Retry` / `Reject` / `Ignore`.
    RouterBuilder& incoming_filter(IncomingFilter filter);

    /// Sets the maximum number of concurrent in-flight incoming handshakes (0 = unlimited).
    RouterBuilder& max_pending_handshakes(size_t max_pending);

    [[nodiscard]] const endpoint::Endpoint& endpoint() const noexcept { return endpoint_; }

    /// Configures the endpoint's ALPNs and incoming filter, starts the cooperative accept loop,
    /// and returns a `Router` handle.
    [[nodiscard]] Router spawn();

private:
    struct ProtocolEntry {
        std::vector<uint8_t> alpn;
        std::shared_ptr<ProtocolHandler> handler;
    };

    endpoint::Endpoint endpoint_;
    std::vector<ProtocolEntry> protocols_;
    IncomingFilter incoming_filter_;
    size_t max_pending_handshakes_ = kDefaultMaxPendingHandshakes;
    std::optional<Error> init_error_;
};

/// Cooperative accept loop that dispatches incoming `Endpoint` connections to registered
/// `ProtocolHandler`s by negotiated ALPN (matches `iroh::protocol::Router`).
///
/// Copyable handle backed by shared internal state. Call `shutdown()` for graceful shutdown
/// of all handlers followed by `Endpoint::close()`.
class Router {
public:
    Router() = default;
    explicit Router(std::shared_ptr<detail::RouterState> state);

    [[nodiscard]] static RouterBuilder builder(endpoint::Endpoint endpoint) {
        return RouterBuilder(std::move(endpoint));
    }

    [[nodiscard]] bool valid() const noexcept { return state_ != nullptr; }

    /// Returns the underlying `Endpoint`.
    [[nodiscard]] const endpoint::Endpoint& endpoint() const noexcept;

    /// Returns true once `shutdown()` has been initiated (or the router is invalid).
    [[nodiscard]] bool is_shutdown() const noexcept;

    /// Returns any configuration/initialization error encountered during `RouterBuilder::spawn()`
    /// (for example, an invalid >255-byte ALPN or `Endpoint::set_alpns()` failure).
    [[nodiscard]] std::optional<Error> init_error() const;

    /// Gracefully shuts down the router:
    /// 1. Stops accepting new connections immediately (`is_shutdown() == true`).
    /// 2. Invokes `ProtocolHandler::shutdown()` on all registered handlers concurrently.
    /// 3. Once all handlers finish shutting down, calls `Endpoint::close()`.
    /// 4. Invokes `on_done()` once endpoint shutdown completes.
    void shutdown(std::function<void()> on_done = nullptr);

private:
    std::shared_ptr<detail::RouterState> state_;
};

}  // namespace iroh::protocol
