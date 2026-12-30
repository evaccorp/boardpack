#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/base/result.hpp"
#include "iroh/quic/connection.hpp"
#include "iroh/quic/mapped_addrs.hpp"
#include "iroh/quic/tls.hpp"
#include "iroh/quic/transport_config.hpp"

namespace iroh::quic {

/// Action decided for an incoming QUIC Initial packet.
enum class IncomingAction {
    /// Accept the connection (standard 1-RTT or resumed handshake).
    Accept,
    /// Accept the connection into 0-RTT / 0.5-RTT mode immediately so streams can be
    /// accepted before the handshake completes.
    AcceptZeroRtt,
    /// Reject the connection immediately with a stateless Initial `CONNECTION_CLOSE`
    /// (`CONNECTION_REFUSED`, error code `0x02`).
    Reject,
    /// Respond with a stateless QUIC `Retry` packet carrying a BLAKE3 keyed-MAC
    /// address validation token.
    Retry,
    /// Silently drop the Initial packet (emit zero packets in response).
    Ignore,
};

/// Metadata extracted from an incoming QUIC Initial packet passed to `IncomingFilter`.
struct IncomingInitialInfo {
    base::SocketAddr remote_mapped_addr;
    uint32_t quic_version = 0;
    std::vector<uint8_t> dcid;
    std::vector<uint8_t> scid;
    /// True when the Initial packet carried a valid, unexpired BLAKE3 Retry token
    /// bound to `remote_mapped_addr`, `quic_version`, and `dcid`.
    bool remote_addr_validated = false;
};

/// Filter callback deciding how to handle each new incoming QUIC Initial packet.
using IncomingFilter = std::function<IncomingAction(const IncomingInitialInfo&)>;

/// Outcome of processing an incoming packet in `QuicEndpoint::handle_packet`.
enum class PacketHandleOutcome {
    Dropped,
    StatelessClose,
    StatelessRetry,
    MatchedAuthenticated,
    AcceptedNewConnection,
};

/// Result returned by `QuicEndpoint::handle_packet`.
struct PacketHandleResult {
    PacketHandleOutcome outcome = PacketHandleOutcome::Dropped;
    std::optional<ConnectionId> conn_id;
};

/// Sans-I/O multi-connection QUIC endpoint engine managing client & server connections
/// keyed by QUIC Destination/Source Connection IDs (DCID/SCID).
///
/// 100% single-threaded and WASM-safe (zero threads, zero sockets).
class QuicEndpoint {
public:
    ~QuicEndpoint();

    QuicEndpoint(const QuicEndpoint&) = delete;
    QuicEndpoint& operator=(const QuicEndpoint&) = delete;
    QuicEndpoint(QuicEndpoint&&) noexcept;
    QuicEndpoint& operator=(QuicEndpoint&&) noexcept;

    /// Creates a new sans-I/O `QuicEndpoint`.
    [[nodiscard]] static Result<std::unique_ptr<QuicEndpoint>, Error> create(
        const base::SecretKey& secret_key,
        std::vector<std::vector<uint8_t>> server_alpns = {},
        QuicTransportConfig config = {},
        base::SocketAddr local_addr = kDefaultFakeAddr);

    [[nodiscard]] const base::EndpointId& local_id() const noexcept;
    [[nodiscard]] const base::SocketAddr& local_addr() const noexcept;
    [[nodiscard]] const QuicTransportConfig& config() const noexcept;
    [[nodiscard]] TlsContext& tls_context() noexcept;
    [[nodiscard]] const TlsContext& tls_context() const noexcept;
    [[nodiscard]] SessionTicketStore& session_ticket_store() noexcept;

    /// Sets the filter callback invoked on every new incoming QUIC Initial packet.
    /// Default action when no filter is set: `IncomingAction::Accept`.
    void set_incoming_filter(IncomingFilter filter);

    /// Sets a callback invoked whenever a new incoming connection is accepted.
    void set_on_incoming_connection(std::function<void(QuicConnection*)> cb);

    /// Initiates a new outbound QUIC connection to `remote_id` at `remote_mapped_addr`.
    ///
    /// - `alpns`: non-empty list of ALPN protocol byte strings (client preference order).
    /// - `now_ns`: monotonic timestamp in nanoseconds.
    /// - `allow_0rtt`: if true and `SessionTicketStore` holds a matching ticket for `remote_id`,
    ///   immediately enters `ConnectionState::ZeroRtt` so 0-RTT streams can be opened before
    ///   calling `poll_transmit()`.
    /// - `transport_config_override`: optional per-connection `QuicTransportConfig` override
    ///   (validated via `QuicTransportConfig::validate()` when provided).
    [[nodiscard]] Result<QuicConnection*, Error> connect(
        const base::EndpointId& remote_id,
        const base::SocketAddr& remote_mapped_addr,
        const std::vector<std::vector<uint8_t>>& alpns,
        uint64_t now_ns,
        bool allow_0rtt = true,
        std::optional<QuicTransportConfig> transport_config_override = std::nullopt);

    /// Feeds an incoming UDP/relay packet from `remote_mapped_addr` at timestamp `now_ns`.
    ///
    /// Routes to an existing `QuicConnection` by DCID, or processes a new QUIC Initial packet
    /// through `IncomingFilter` (supporting Accept, AcceptZeroRtt, Reject, Retry, Ignore).
    PacketHandleResult handle_packet(const base::SocketAddr& remote_mapped_addr,
                                     std::span<const uint8_t> packet_bytes,
                                     uint64_t now_ns,
                                     EcnCodepoint ecn = EcnCodepoint::None);

    /// Drains all outgoing packets (stateless Retry / CONNECTION_REFUSED packets and packets
    /// from all active `QuicConnection`s) ready to transmit at `now_ns`.
    [[nodiscard]] std::vector<OutgoingPacket> poll_transmit(uint64_t now_ns);

    /// Returns the earliest expiry timestamp (in ns) across all active connections,
    /// or `UINT64_MAX` if no timer is pending.
    [[nodiscard]] uint64_t next_expiry_ns() const noexcept;

    /// Advances QUIC timers (loss detection, PTO, keep-alive, idle timeout, closing/draining)
    /// for all connections whose expiry <= `now_ns`.
    void handle_expiry(uint64_t now_ns);

    /// Pops the next newly accepted incoming `QuicConnection*`, if any.
    [[nodiscard]] QuicConnection* accept();

    /// Looks up a connection by its `stable_id`.
    [[nodiscard]] QuicConnection* find_connection(ConnectionId id) const noexcept;

    /// Returns pointers to all currently tracked connections.
    [[nodiscard]] std::vector<QuicConnection*> connections() const;

    /// Removes and destroys connections that are in `ConnectionState::Closed`.
    /// Returns the number of connections reaped.
    size_t reap_closed_connections();

    /// Closes all active connections with the given application error code and reason.
    void close_all(uint64_t app_error_code = 0, std::string_view reason = {});

    /// Generates a stateless BLAKE3 keyed-MAC QUIC Retry token (exposed for unit testing).
    [[nodiscard]] std::vector<uint8_t> generate_retry_token(
        uint32_t quic_version,
        const base::SocketAddr& remote_addr,
        std::span<const uint8_t> retry_scid,
        std::span<const uint8_t> odcid,
        uint64_t now_ns) const;

    /// Validates a BLAKE3 keyed-MAC QUIC Retry token and returns the recovered original DCID
    /// on success, or `std::nullopt` if forged, mismatched, or expired.
    [[nodiscard]] std::optional<std::vector<uint8_t>> verify_retry_token(
        std::span<const uint8_t> token,
        uint32_t quic_version,
        const base::SocketAddr& remote_addr,
        std::span<const uint8_t> retry_scid,
        uint64_t now_ns) const;

private:
    struct Impl;
    explicit QuicEndpoint(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace iroh::quic
