#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/base/result.hpp"
#include "iroh/endpoint/config.hpp"
#include "iroh/quic/connection.hpp"

namespace iroh::endpoint {

namespace detail {
struct ConnectionShared;
}  // namespace detail

/// Write half of a QUIC bidirectional or unidirectional stream.
class SendStream {
public:
    SendStream() = default;
    SendStream(std::shared_ptr<detail::ConnectionShared> conn, quic::StreamId id);

    [[nodiscard]] bool valid() const noexcept { return conn_ != nullptr && id_ >= 0; }
    [[nodiscard]] quic::StreamId id() const noexcept { return id_; }

    /// Writes bytes non-blockingly and immediately pumps QUIC transmit packets.
    [[nodiscard]] Result<size_t, quic::StreamError> write(std::span<const uint8_t> data);

    /// Asynchronously writes all bytes (handling QUIC flow-control backpressure via `on_writable`).
    void write_all(std::vector<uint8_t> data,
                   std::function<void(Result<void, quic::StreamError>)> cb);
    void write_all(std::string_view data,
                   std::function<void(Result<void, quic::StreamError>)> cb);

    /// Signals end-of-stream (FIN) and immediately pumps QUIC transmit packets.
    [[nodiscard]] Result<void, quic::StreamError> finish();

    /// Abruptly resets the send half with `RESET_STREAM(app_error_code)` and pumps TX.
    [[nodiscard]] Result<void, quic::StreamError> reset(uint64_t app_error_code);

    /// Registers a callback invoked when the peer sends `STOP_SENDING(code)`, or with
    /// `std::nullopt` if the connection closes first.
    void on_stopped(std::function<void(std::optional<uint64_t>)> cb);

private:
    std::shared_ptr<detail::ConnectionShared> conn_;
    quic::StreamId id_ = -1;
};

/// Read half of a QUIC bidirectional or unidirectional stream.
class RecvStream {
public:
    RecvStream() = default;
    RecvStream(std::shared_ptr<detail::ConnectionShared> conn, quic::StreamId id);

    [[nodiscard]] bool valid() const noexcept { return conn_ != nullptr && id_ >= 0; }
    [[nodiscard]] quic::StreamId id() const noexcept { return id_; }

    /// Asynchronously reads up to `max_bytes` (or returns `fin = true` on clean EOF).
    void read(size_t max_bytes,
              std::function<void(Result<quic::StreamReadResult, quic::StreamError>)> cb);

    /// Asynchronously reads exactly `num_bytes`, failing with `Finished` on premature EOF.
    void read_exact(size_t num_bytes,
                    std::function<void(Result<std::vector<uint8_t>, quic::StreamError>)> cb);

    /// Asynchronously reads until stream FIN, failing if total bytes exceed `max_len`.
    void read_to_end(size_t max_len,
                     std::function<void(Result<std::vector<uint8_t>, quic::StreamError>)> cb);

    /// Sends `STOP_SENDING(app_error_code)` to the peer and pumps TX.
    [[nodiscard]] Result<void, quic::StreamError> stop(uint64_t app_error_code);

private:
    std::shared_ptr<detail::ConnectionShared> conn_;
    quic::StreamId id_ = -1;
};

/// High-level handle to an established (or 0-RTT) peer QUIC connection.
///
/// Copyable handle backed by shared state; safe to keep alive after connection or endpoint close.
class Connection {
public:
    Connection() = default;
    explicit Connection(std::shared_ptr<detail::ConnectionShared> shared);

    [[nodiscard]] bool valid() const noexcept { return shared_ != nullptr; }
    [[nodiscard]] quic::ConnectionId stable_id() const noexcept;

    // --- Identity & TLS/QUIC State ---
    [[nodiscard]] base::EndpointId remote_id() const;
    [[nodiscard]] std::optional<base::EndpointId> try_remote_id() const noexcept;
    [[nodiscard]] std::vector<uint8_t> alpn() const;
    [[nodiscard]] std::string negotiated_group() const;
    [[nodiscard]] std::string tls_version() const;
    [[nodiscard]] std::string cipher_name() const;
    [[nodiscard]] bool is_0rtt_attempted() const noexcept;
    [[nodiscard]] bool is_0rtt_accepted() const noexcept;
    [[nodiscard]] bool is_established() const noexcept;
    [[nodiscard]] bool is_closed() const noexcept;
    [[nodiscard]] quic::CloseReason close_reason() const;

    // --- Metrics, Paths, Keying Material ---
    [[nodiscard]] uint64_t rtt_us() const noexcept;
    [[nodiscard]] quic::ConnectionStats stats() const noexcept;
    [[nodiscard]] std::vector<quic::PathInfo> paths() const;
    [[nodiscard]] quic::PathWatcher watch_paths() const;
    [[nodiscard]] Result<std::vector<uint8_t>, Error> export_keying_material(
        std::string_view label,
        std::span<const uint8_t> context,
        size_t out_len) const;

    // --- Streams ---
    [[nodiscard]] Result<std::pair<SendStream, RecvStream>, quic::StreamError> open_bi();
    void accept_bi(
        std::function<void(Result<std::pair<SendStream, RecvStream>, quic::StreamError>)> cb);
    [[nodiscard]] Result<SendStream, quic::StreamError> open_uni();
    void accept_uni(std::function<void(Result<RecvStream, quic::StreamError>)> cb);

    // --- QUIC Datagrams (RFC 9221) ---
    [[nodiscard]] Result<void, quic::DatagramError> send_datagram(std::span<const uint8_t> data);
    void read_datagram(
        std::function<void(Result<std::vector<uint8_t>, quic::DatagramError>)> cb);
    [[nodiscard]] std::optional<size_t> max_datagram_size() const noexcept;

    // --- Lifecycle ---
    /// Initiates a graceful `APPLICATION_CLOSE(app_error_code, reason)` and immediately pumps TX.
    void close(uint64_t app_error_code = 0, std::string_view reason = {});

    /// Registers a callback invoked once the connection closes. Callbacks may be deferred onto
    /// the `EventLoop` via `loop->post` even if the connection is already closed (`EP-1`
    /// reentrancy safety).
    void on_closed(std::function<void(const quic::CloseReason&)> cb);

private:
    std::shared_ptr<detail::ConnectionShared> shared_;
};

/// Incoming peer connection yielded by `Endpoint::accept()`.
class Incoming {
public:
    Incoming() = default;
    explicit Incoming(std::shared_ptr<detail::ConnectionShared> shared);

    [[nodiscard]] bool valid() const noexcept { return shared_ != nullptr; }

    /// Local transport address on which the initial packet arrived.
    [[nodiscard]] LocalTransportAddr local_addr() const;

    /// Remote transport address from which the initial packet arrived.
    [[nodiscard]] std::optional<base::TransportAddr> remote_addr() const;

    /// True when the incoming connection passed stateless Retry address validation.
    [[nodiscard]] bool remote_addr_validated() const noexcept;

    /// Completes the handshake (and runs `EndpointHooks::after_handshake`) before yielding
    /// the authenticated `Connection`.
    void accept(std::function<void(Result<Connection, ConnectError>)> cb);

    /// Delivers the `Connection` as soon as 0-RTT or full handshake is ready.
    void accept_0rtt(std::function<void(Result<Connection, ConnectError>)> cb);

    /// Refuses the incoming connection immediately.
    void refuse(uint64_t error_code = 0, std::string_view reason = "refused");

private:
    std::shared_ptr<detail::ConnectionShared> shared_;
};

}  // namespace iroh::endpoint
