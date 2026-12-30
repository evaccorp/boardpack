#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "iroh/base/result.hpp"
#include "iroh/quic/tls.hpp"

namespace iroh::quic {

/// Maximum 62-bit QUIC variable-length integer (RFC 9000 §16).
inline constexpr uint64_t kMaxQuicVarInt = (1ULL << 62) - 1;

/// Maximum QUIC stream count limit (RFC 9000 §4.6: cannot exceed 2^60).
inline constexpr uint64_t kMaxQuicStreamsLimit = (1ULL << 60);

/// QUIC transport configuration matching `iroh` v1.7.0 defaults.
struct QuicTransportConfig {
    /// Period of inactivity before sending a QUIC keep-alive (PING) packet.
    /// Matches `iroh`'s `HEARTBEAT_INTERVAL = 5s`. Set to 0 to disable.
    std::chrono::milliseconds keep_alive_interval{5000};

    /// Maximum idle timeout before closing the connection (default: 30s).
    /// Set to 0 to disable idle timeout.
    std::chrono::milliseconds max_idle_timeout{30000};

    /// Initial path MTU / UDP payload size (default: 1200, RFC 9000 minimum).
    uint16_t initial_mtu = 1200;

    /// Minimum guaranteed UDP payload size (default: 1200).
    uint16_t min_mtu = 1200;

    /// Maximum UDP payload size (default: 1452).
    uint16_t max_udp_payload_size = 1452;

    /// Maximum concurrent incoming bidirectional streams (default: 100).
    uint64_t max_concurrent_bidi_streams = 100;

    /// Maximum concurrent incoming unidirectional streams (default: 100).
    uint64_t max_concurrent_uni_streams = 100;

    /// Connection-level initial receive flow control window (default: 1280 KiB = 1.25 MiB).
    uint64_t initial_max_data = 1280ULL * 1024ULL;

    /// Per-stream initial receive flow control window (default: 1024 KiB = 1 MiB).
    uint64_t initial_max_stream_data = 1024ULL * 1024ULL;

    /// Maximum QUIC DATAGRAM frame size per RFC 9221 (default: 65535; 0 disables datagrams).
    uint64_t max_datagram_frame_size = 65535;

    /// Enable TLS 1.3 0-RTT early data (default: true).
    bool enable_0rtt = true;

    /// TLS 1.3 key exchange group preference (default: PostQuantumHybrid `X25519MLKEM768:...`).
    KeyExchangeGroup key_exchange_groups = KeyExchangeGroup::PostQuantumHybrid;

    /// Maximum number of cached TLS 1.3 session tickets for 0-RTT resumption (default: 256).
    size_t max_tls_tickets = kDefaultMaxTlsTickets;

    /// Lifetime of stateless QUIC Retry address validation tokens (default: 15s).
    std::chrono::milliseconds retry_token_lifetime{15000};

    /// Initial RTT estimate before the first sample (default: 333ms per RFC 9002).
    std::chrono::milliseconds initial_rtt{333};

    /// Maximum buffered outgoing stream bytes per stream before write backpressure triggers.
    /// Defaults to 0, meaning use `initial_max_stream_data`.
    size_t stream_send_buffer_limit = 0;

    /// Maximum queued application write operations per stream before rejecting with
    /// `StreamErrorKind::WriteQueueFull` (default: 1024).
    size_t max_pending_write_ops_per_stream = 1024;

    /// Maximum queued application write bytes per stream before rejecting with
    /// `StreamErrorKind::WriteQueueFull`. Defaults to 0 (auto-derived as
    /// `clamp(4 * effective_stream_send_buffer_limit(), 256 KiB, 8 MiB)`).
    size_t max_pending_write_bytes_per_stream = 0;

    /// Maximum queued application write bytes per connection before rejecting with
    /// `StreamErrorKind::WriteQueueFull`. Defaults to 0 (auto-derived as
    /// `clamp(4 * initial_max_data, 512 KiB, 16 MiB)`).
    size_t max_pending_write_bytes_per_connection = 0;

    /// Maximum queued outgoing datagram bytes before dropping oldest (default: 1 MiB).
    size_t datagram_send_buffer_size = 1024ULL * 1024ULL;

    /// Maximum queued incoming datagram bytes before dropping oldest (default: 1 MiB).
    size_t datagram_receive_buffer_size = 1024ULL * 1024ULL;

    /// Maximum number of active connection IDs advertised to the peer (default: 8, >= 2).
    uint64_t active_connection_id_limit = 8;

    /// Disable active connection migration if true (default: false).
    bool disable_active_migration = false;

    /// Maximum concurrent non-closed connections tracked on a QuicEndpoint (default: 1024).
    size_t max_concurrent_connections = 1024;

    /// Maximum concurrent unestablished incoming server handshakes on a QuicEndpoint (default: 256).
    size_t max_handshaking_connections = 256;

    /// Validates configuration invariants.
    [[nodiscard]] Result<void, Error> validate() const {
        if (initial_mtu < 1200) {
            return make_err(Error("initial_mtu must be at least 1200"));
        }
        if (min_mtu < 1200) {
            return make_err(Error("min_mtu must be at least 1200"));
        }
        if (max_udp_payload_size < 1200) {
            return make_err(Error("max_udp_payload_size must be at least 1200"));
        }
        if (min_mtu > initial_mtu) {
            return make_err(Error("min_mtu must be <= initial_mtu"));
        }
        if (initial_mtu > max_udp_payload_size) {
            return make_err(Error("initial_mtu must be <= max_udp_payload_size"));
        }
        if (active_connection_id_limit < 2 || active_connection_id_limit > kMaxQuicVarInt) {
            return make_err(Error("active_connection_id_limit must be in [2, 2^62 - 1]"));
        }
        if (max_concurrent_bidi_streams > kMaxQuicStreamsLimit) {
            return make_err(Error("max_concurrent_bidi_streams exceeds QUIC 2^60 limit"));
        }
        if (max_concurrent_uni_streams > kMaxQuicStreamsLimit) {
            return make_err(Error("max_concurrent_uni_streams exceeds QUIC 2^60 limit"));
        }
        if (initial_max_data > kMaxQuicVarInt) {
            return make_err(Error("initial_max_data exceeds QUIC 62-bit varint limit"));
        }
        if (initial_max_stream_data > kMaxQuicVarInt) {
            return make_err(Error("initial_max_stream_data exceeds QUIC 62-bit varint limit"));
        }
        if (max_datagram_frame_size > kMaxQuicVarInt) {
            return make_err(Error("max_datagram_frame_size exceeds QUIC 62-bit varint limit"));
        }
        constexpr uint64_t kMaxDurationMsForNs =
            std::numeric_limits<uint64_t>::max() / 1'000'000ULL;
        constexpr uint64_t kMaxVarIntDurationMs = kMaxQuicVarInt / 1'000'000ULL;
        if (keep_alive_interval.count() < 0 ||
            static_cast<uint64_t>(keep_alive_interval.count()) > kMaxDurationMsForNs) {
            return make_err(Error("keep_alive_interval is negative or overflows nanoseconds"));
        }
        if (max_idle_timeout.count() < 0 ||
            static_cast<uint64_t>(max_idle_timeout.count()) > kMaxVarIntDurationMs) {
            return make_err(Error("max_idle_timeout is negative or exceeds QUIC varint limit"));
        }
        if (retry_token_lifetime.count() <= 0 ||
            static_cast<uint64_t>(retry_token_lifetime.count()) > kMaxDurationMsForNs) {
            return make_err(Error("retry_token_lifetime must be positive and within 64-bit ns"));
        }
        if (initial_rtt.count() <= 0 ||
            static_cast<uint64_t>(initial_rtt.count()) > kMaxDurationMsForNs) {
            return make_err(Error("initial_rtt must be positive and within 64-bit ns"));
        }
        if (max_concurrent_connections == 0) {
            return make_err(Error("max_concurrent_connections must be at least 1"));
        }
        if (max_handshaking_connections == 0) {
            return make_err(Error("max_handshaking_connections must be at least 1"));
        }
        if (max_pending_write_ops_per_stream == 0) {
            return make_err(Error("max_pending_write_ops_per_stream must be at least 1"));
        }
        return Result<void, Error>::ok();
    }

    /// Returns the effective per-stream TX backpressure buffer limit (saturated to SIZE_MAX on 32-bit WASM).
    [[nodiscard]] size_t effective_stream_send_buffer_limit() const noexcept {
        if (stream_send_buffer_limit > 0) {
            return stream_send_buffer_limit;
        }
        const uint64_t base_limit = initial_max_stream_data > 0 ? initial_max_stream_data
                                                                : 65536ULL;
        const uint64_t max_sz = static_cast<uint64_t>(std::numeric_limits<size_t>::max());
        return static_cast<size_t>(std::min<uint64_t>(base_limit, max_sz));
    }

    /// Returns the effective per-stream pending application write byte cap
    /// (overflow-safe in uint64_t and saturated to SIZE_MAX on 32-bit WASM).
    [[nodiscard]] size_t effective_max_pending_write_bytes_per_stream() const noexcept {
        if (max_pending_write_bytes_per_stream > 0) {
            return max_pending_write_bytes_per_stream;
        }
        const uint64_t base = static_cast<uint64_t>(effective_stream_send_buffer_limit());
        const uint64_t sat_mul4 =
            (base > std::numeric_limits<uint64_t>::max() / 4ULL)
                ? std::numeric_limits<uint64_t>::max()
                : (base * 4ULL);
        constexpr uint64_t kMinBytes = 256ULL * 1024ULL;
        constexpr uint64_t kMaxBytes = 8ULL * 1024ULL * 1024ULL;
        const uint64_t clamped = std::clamp<uint64_t>(sat_mul4, kMinBytes, kMaxBytes);
        const uint64_t max_sz = static_cast<uint64_t>(std::numeric_limits<size_t>::max());
        return static_cast<size_t>(std::min<uint64_t>(clamped, max_sz));
    }

    /// Returns the effective per-connection pending application write byte cap
    /// (overflow-safe in uint64_t and saturated to SIZE_MAX on 32-bit WASM).
    [[nodiscard]] size_t effective_max_pending_write_bytes_per_connection() const noexcept {
        if (max_pending_write_bytes_per_connection > 0) {
            return max_pending_write_bytes_per_connection;
        }
        const uint64_t base = initial_max_data;
        const uint64_t sat_mul4 =
            (base > std::numeric_limits<uint64_t>::max() / 4ULL)
                ? std::numeric_limits<uint64_t>::max()
                : (base * 4ULL);
        constexpr uint64_t kMinBytes = 512ULL * 1024ULL;
        constexpr uint64_t kMaxBytes = 16ULL * 1024ULL * 1024ULL;
        const uint64_t clamped = std::clamp<uint64_t>(sat_mul4, kMinBytes, kMaxBytes);
        const uint64_t max_sz = static_cast<uint64_t>(std::numeric_limits<size_t>::max());
        return static_cast<size_t>(std::min<uint64_t>(clamped, max_sz));
    }
};

}  // namespace iroh::quic
