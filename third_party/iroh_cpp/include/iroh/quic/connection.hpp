#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/base/result.hpp"
#include "iroh/quic/mapped_addrs.hpp"
#include "iroh/quic/tls.hpp"
#include "iroh/quic/transport_config.hpp"

namespace iroh::quic {

/// Stable monotonic identifier for a QuicConnection within a QuicEndpoint.
using ConnectionId = uint64_t;

/// QUIC stream identifier (RFC 9000 §2.1).
using StreamId = int64_t;

/// Identifier for a network path tracked on a QuicConnection.
using PathId = uint64_t;

/// ECN codepoints matching RFC 3168 / QUIC / iroh-relay.
enum class EcnCodepoint : uint8_t {
    None = 0x00,
    Ect1 = 0x01,
    Ect0 = 0x02,
    Ce = 0x03,
};

/// An outgoing QUIC UDP datagram produced by `QuicEndpoint::poll_transmit`.
struct OutgoingPacket {
    base::SocketAddr remote_mapped_addr;
    std::vector<uint8_t> bytes;
    EcnCodepoint ecn = EcnCodepoint::None;
};

enum class ConnectionSide {
    Client,
    Server,
};

enum class ConnectionState {
    Connecting,
    ZeroRtt,
    Established,
    Closing,
    Draining,
    Closed,
};

enum class CloseKind {
    None,
    Application,
    Transport,
    IdleTimeout,
    HandshakeFailed,
    LocallyClosed,
    Refused,
};

struct CloseReason {
    CloseKind kind = CloseKind::None;
    uint64_t error_code = 0;
    uint8_t tls_alert = 0;
    std::string reason;
    bool is_local = false;

    [[nodiscard]] bool is_closed() const noexcept { return kind != CloseKind::None; }
};

struct ConnectionStats {
    uint64_t latest_rtt_us = 0;
    uint64_t min_rtt_us = 0;
    uint64_t smoothed_rtt_us = 0;
    uint64_t rttvar_us = 0;
    uint64_t cwnd = 0;
    uint64_t bytes_in_flight = 0;
    uint64_t packets_sent = 0;
    uint64_t bytes_sent = 0;
    uint64_t packets_recv = 0;
    uint64_t bytes_recv = 0;
    uint64_t packets_lost = 0;
    uint64_t bytes_lost = 0;
    uint64_t packets_discarded = 0;
    uint64_t datagrams_sent = 0;
    uint64_t datagrams_recv = 0;
};

enum class StreamErrorKind {
    NotFound,
    NotWritable,
    NotReadable,
    Finished,
    ResetByPeer,
    StoppedByPeer,
    ZeroRttRejected,
    StreamLimitBlocked,
    WriteQueueFull,
    ConnectionClosed,
    Internal,
};

struct StreamError {
    StreamErrorKind kind = StreamErrorKind::Internal;
    uint64_t app_error_code = 0;
    std::string message;

    bool operator==(const StreamError& other) const = default;
};

struct StreamReadResult {
    std::vector<uint8_t> data;
    bool fin = false;
};

enum class DatagramErrorKind {
    UnsupportedByPeer,
    TooLarge,
    ConnectionClosed,
    NotReady,
};

struct DatagramError {
    DatagramErrorKind kind = DatagramErrorKind::NotReady;
    std::string message;

    bool operator==(const DatagramError& other) const = default;
};

/// Information about an active network path associated with a connection.
struct PathInfo {
    PathId id = 0;
    base::SocketAddr local_addr;
    base::SocketAddr remote_addr;
    std::optional<base::TransportAddr> transport_addr;
    bool is_selected = false;
    bool is_validated = false;
    uint64_t rtt_us = 0;
    uint64_t bytes_sent = 0;
    uint64_t bytes_recv = 0;

    [[nodiscard]] bool is_relay() const noexcept;
    [[nodiscard]] bool is_ip() const noexcept;
    [[nodiscard]] bool is_custom() const noexcept;
};

enum class PathEventKind {
    Opened,
    Closed,
    Selected,
    Updated,
};

struct PathEvent {
    PathEventKind kind = PathEventKind::Opened;
    PathInfo info;
};

enum class WatchStatus {
    Ready,
    Pending,
    Closed,
};

/// Cancel-safe, single-threaded sans-I/O path watcher mirroring `iroh::endpoint::PathListStream`.
///
/// Yields an initial snapshot upon creation and a new snapshot whenever paths open, close,
/// or change selection. Ends (returns `WatchStatus::Closed`) once the connection closes.
class PathWatcher {
public:
    struct SharedState;

    PathWatcher() = default;
    explicit PathWatcher(std::shared_ptr<SharedState> state);

    /// Polls the next unseen snapshot of open paths.
    /// Returns `Ready` with `out_snapshot` populated, `Pending` if unchanged, or `Closed`
    /// once the connection has closed.
    [[nodiscard]] WatchStatus poll_next(std::vector<PathInfo>& out_snapshot);

    /// Checks whether any open path in the latest snapshot matches `pred`.
    /// Cancel-safe: does NOT consume the snapshot (the next `poll_next()` still yields it).
    [[nodiscard]] WatchStatus try_wait_any(
        const std::function<bool(const PathInfo&)>& pred,
        PathInfo& out_match);

    /// Checks whether NO open path in the latest snapshot matches `pred`.
    /// Cancel-safe: does NOT consume the snapshot.
    [[nodiscard]] WatchStatus try_wait_none(
        const std::function<bool(const PathInfo&)>& pred,
        std::vector<PathInfo>& out_snapshot);

    /// Checks whether path `id` is closed (no longer present in the latest snapshot).
    /// Cancel-safe: does NOT consume the snapshot.
    [[nodiscard]] WatchStatus try_wait_closed(PathId id, std::vector<PathInfo>& out_snapshot);

    /// Pops the next queued individual `PathEvent`, if any.
    [[nodiscard]] std::optional<PathEvent> pop_event();

    /// Registers a notification callback invoked whenever path state changes or closes.
    void set_on_change(std::function<void()> cb);

    /// Returns true once the underlying connection has closed.
    [[nodiscard]] bool is_closed() const noexcept;

private:
    void refresh_from_shared();

    std::shared_ptr<SharedState> shared_;
    std::shared_ptr<std::function<void()>> on_change_slot_;
    uint64_t seen_version_ = 0;
    uint64_t event_cursor_ = 0;
    bool has_pending_snapshot_ = false;
    std::vector<PathInfo> cached_snapshot_;
    bool closed_ = false;
};

class QuicConnection;
class QuicEndpoint;

/// Lightweight non-owning handle to a stream on a `QuicConnection`.
class QuicStream {
public:
    QuicStream(QuicConnection* conn, StreamId id) noexcept : conn_(conn), id_(id) {}

    [[nodiscard]] StreamId id() const noexcept { return id_; }
    [[nodiscard]] bool is_bidi() const noexcept;
    [[nodiscard]] bool is_0rtt() const noexcept;

    [[nodiscard]] Result<size_t, StreamError> write(std::span<const uint8_t> data);
    [[nodiscard]] Result<void, StreamError> finish();
    [[nodiscard]] Result<void, StreamError> reset(uint64_t app_error_code);
    [[nodiscard]] Result<StreamReadResult, StreamError> read(size_t max_bytes = 65536);
    [[nodiscard]] Result<void, StreamError> stop_sending(uint64_t app_error_code);

    [[nodiscard]] size_t buffered_tx_bytes() const noexcept;
    [[nodiscard]] size_t readable_bytes() const noexcept;

private:
    QuicConnection* conn_ = nullptr;
    StreamId id_ = -1;
};

/// Single sans-I/O QUIC RFC 9000 + TLS 1.3 RFC 7250 RPK connection backed by `ngtcp2` + OpenSSL.
class QuicConnection {
public:
    ~QuicConnection();

    QuicConnection(const QuicConnection&) = delete;
    QuicConnection& operator=(const QuicConnection&) = delete;
    QuicConnection(QuicConnection&&) = delete;
    QuicConnection& operator=(QuicConnection&&) = delete;

    // --- Identity & Handshake State ---
    [[nodiscard]] ConnectionId stable_id() const noexcept;
    [[nodiscard]] ConnectionSide side() const noexcept;
    [[nodiscard]] ConnectionState state() const noexcept;
    [[nodiscard]] bool is_established() const noexcept;
    [[nodiscard]] bool is_handshake_confirmed() const noexcept;
    [[nodiscard]] bool is_closed() const noexcept;

    /// Returns the authenticated peer EndpointId (available after handshake completes,
    /// or immediately on client / resumed server 0-RTT).
    [[nodiscard]] std::optional<base::EndpointId> remote_id() const noexcept;

    /// Returns the negotiated ALPN protocol bytes (empty until negotiated).
    [[nodiscard]] std::vector<uint8_t> alpn() const;

    /// Returns the negotiated TLS 1.3 key exchange group name (e.g. `"X25519MLKEM768"` or `"X25519"`).
    [[nodiscard]] std::string negotiated_group() const;

    /// Returns the negotiated TLS version string (e.g. `"TLSv1.3"`).
    [[nodiscard]] std::string tls_version() const;

    /// Returns the negotiated TLS 1.3 cipher suite name.
    [[nodiscard]] std::string cipher_name() const;

    /// True if client attempted 0-RTT (or server received 0-RTT early data).
    [[nodiscard]] bool is_0rtt_attempted() const noexcept;

    /// True if TLS 1.3 0-RTT early data was accepted by the server.
    [[nodiscard]] bool is_0rtt_accepted() const noexcept;

    /// True if this connection resumed a prior TLS 1.3 session via PSK.
    [[nodiscard]] bool is_session_resumed() const noexcept;

    /// True if no SNI extension was received on the wire (always true for iroh peers).
    [[nodiscard]] bool sni_absent_on_wire() const noexcept;

    /// Negotiated RFC 7250 client/server certificate types (`2` = RPK on full handshake).
    [[nodiscard]] int negotiated_client_cert_type() const noexcept;
    [[nodiscard]] int negotiated_server_cert_type() const noexcept;

    /// Returns true if an X.509 certificate was presented by peer (always false in RPK-only mode).
    [[nodiscard]] bool has_peer_x509_certificate() const noexcept;

    /// Returns true if a peer Raw Public Key is available on the TLS session.
    [[nodiscard]] bool has_peer_rpk() const noexcept;

    /// Returns the close reason if closing/draining/closed.
    [[nodiscard]] const CloseReason& close_reason() const noexcept;

    /// Returns the smoothed RTT estimate in microseconds.
    [[nodiscard]] uint64_t rtt_us() const noexcept;

    /// Returns live QUIC connection statistics.
    [[nodiscard]] ConnectionStats stats() const noexcept;

    /// Exports TLS 1.3 keying material (RFC 5705 / RFC 8446 §7.5).
    [[nodiscard]] Result<std::vector<uint8_t>, Error> export_keying_material(
        std::string_view label,
        std::span<const uint8_t> context,
        size_t out_len) const;

    // --- Streams ---
    [[nodiscard]] Result<StreamId, StreamError> open_bi();
    [[nodiscard]] std::optional<StreamId> accept_bi();
    [[nodiscard]] Result<StreamId, StreamError> open_uni();
    [[nodiscard]] std::optional<StreamId> accept_uni();

    [[nodiscard]] QuicStream stream(StreamId id) noexcept { return QuicStream(this, id); }

    /// Writes bytes to a stream with flow-control backpressure.
    /// Returns the number of bytes accepted into the TX buffer (may be `< data.size()`,
    /// or `0` when the per-stream TX buffer is full — wait for `on_writable`).
    [[nodiscard]] Result<size_t, StreamError> stream_write(StreamId id,
                                                           std::span<const uint8_t> data);

    /// Signals end-of-stream (FIN) on the write half of `id`.
    [[nodiscard]] Result<void, StreamError> stream_finish(StreamId id);

    /// Abruptly resets the write half of `id` with `RESET_STREAM(app_error_code)`.
    [[nodiscard]] Result<void, StreamError> stream_reset(StreamId id, uint64_t app_error_code);

    /// Reads up to `max_bytes` from the receive buffer of `id` and extends flow-control windows.
    [[nodiscard]] Result<StreamReadResult, StreamError> stream_read(StreamId id,
                                                                    size_t max_bytes = 65536);

    /// Requests the peer stop transmitting on `id` with `STOP_SENDING(app_error_code)`.
    [[nodiscard]] Result<void, StreamError> stream_stop_sending(StreamId id,
                                                                uint64_t app_error_code);

    [[nodiscard]] size_t stream_buffered_tx(StreamId id) const noexcept;
    [[nodiscard]] size_t stream_readable_bytes(StreamId id) const noexcept;
    [[nodiscard]] bool stream_is_0rtt(StreamId id) const noexcept;
    [[nodiscard]] bool stream_is_bidi(StreamId id) const noexcept;

    // --- QUIC Datagrams (RFC 9221) ---
    [[nodiscard]] Result<void, DatagramError> send_datagram(std::span<const uint8_t> data);
    [[nodiscard]] std::optional<size_t> max_datagram_size() const noexcept;
    [[nodiscard]] std::optional<std::vector<uint8_t>> pop_datagram();

    // --- Path Tracking & Migration ---
    [[nodiscard]] std::vector<PathInfo> paths() const;
    [[nodiscard]] PathId open_path(
        const base::SocketAddr& remote_addr,
        std::optional<base::SocketAddr> local_addr = std::nullopt,
        std::optional<base::TransportAddr> transport_addr = std::nullopt);
    [[nodiscard]] Result<void, Error> close_path(PathId path_id);
    [[nodiscard]] Result<void, Error> migrate_path(
        const base::SocketAddr& new_remote_addr,
        uint64_t now_ns,
        std::optional<base::SocketAddr> new_local_addr = std::nullopt,
        bool immediate = true,
        std::optional<base::TransportAddr> transport_addr = std::nullopt);
    [[nodiscard]] PathWatcher watch_paths() const;

    // --- Graceful Close ---
    /// Initiates a graceful application close (`APPLICATION_CLOSE` frame with `app_error_code`
    /// and UTF-8 `reason`). The close packet is emitted on the next `poll_transmit()`.
    void close(uint64_t app_error_code = 0, std::string_view reason = {});

    // --- Event Callbacks ---
    void set_on_readable(std::function<void(StreamId)> cb);
    void set_on_writable(std::function<void(StreamId)> cb);
    void set_on_stream_opened(std::function<void(StreamId, bool is_bidi)> cb);
    void set_on_stream_reset(std::function<void(StreamId, uint64_t app_error_code)> cb);
    void set_on_stream_stopped(std::function<void(StreamId, uint64_t app_error_code)> cb);
    void set_on_datagram(std::function<void(std::span<const uint8_t>)> cb);
    void set_on_handshake_completed(std::function<void()> cb);
    void set_on_0rtt_ready(std::function<void()> cb);
    void set_on_closed(std::function<void(const CloseReason&)> cb);
    void set_on_path_event(std::function<void(const PathEvent&)> cb);

    /// Returns the next timer expiry timestamp in nanoseconds (or `UINT64_MAX` if none).
    [[nodiscard]] uint64_t next_expiry_ns() const noexcept;

private:
    friend class QuicEndpoint;
    struct Impl;
    explicit QuicConnection(std::unique_ptr<Impl> impl);

    // Internal hooks invoked by QuicEndpoint.
    struct CidCallbacks {
        std::function<void(std::span<const uint8_t>, ConnectionId)> on_add_cid;
        std::function<void(std::span<const uint8_t>)> on_remove_cid;
    };

    static Result<std::unique_ptr<QuicConnection>, Error> create_client(
        ConnectionId stable_id,
        TlsContext& tls_ctx,
        const QuicTransportConfig& config,
        const base::EndpointId& remote_id,
        const base::SocketAddr& local_addr,
        const base::SocketAddr& remote_addr,
        const std::vector<std::vector<uint8_t>>& alpns,
        uint64_t now_ns,
        bool allow_0rtt,
        const std::array<uint8_t, 32>& stateless_reset_secret,
        CidCallbacks cid_cbs);

    static Result<std::unique_ptr<QuicConnection>, Error> create_server(
        ConnectionId stable_id,
        TlsContext& tls_ctx,
        const QuicTransportConfig& config,
        const base::SocketAddr& local_addr,
        const base::SocketAddr& remote_addr,
        uint32_t quic_version,
        std::span<const uint8_t> client_scid,
        std::span<const uint8_t> client_dcid,
        std::optional<std::vector<uint8_t>> retry_odcid,
        bool accept_0rtt,
        uint64_t now_ns,
        const std::array<uint8_t, 32>& stateless_reset_secret,
        CidCallbacks cid_cbs);

    [[nodiscard]] bool handle_packet(const base::SocketAddr& remote_addr,
                                     std::span<const uint8_t> packet_bytes,
                                     uint64_t now_ns,
                                     EcnCodepoint ecn = EcnCodepoint::None);
    void poll_transmit(uint64_t now_ns, std::vector<OutgoingPacket>& out_packets);
    void handle_expiry(uint64_t now_ns);
    [[nodiscard]] std::vector<std::vector<uint8_t>> active_local_cids() const;
    [[nodiscard]] bool is_in_dispatch() const noexcept;

    std::unique_ptr<Impl> impl_;
};

}  // namespace iroh::quic
