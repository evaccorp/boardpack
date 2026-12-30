#include "iroh/quic/connection.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <set>
#include <sstream>
#include <unordered_map>

#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#endif

#include <blake3.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>

namespace iroh::quic {

namespace {

constexpr size_t kLocalCidLen = 16;
constexpr size_t kMaxQueuedDatagrams = 1024;

/// Computes the exact conservative RFC 9221 DATAGRAM payload max P such that
/// `1 + quic_varint_len(P) + P <= max_frame_size`.
constexpr uint64_t max_datagram_payload_for_frame_size(uint64_t max_frame_size) noexcept {
    if (max_frame_size <= 1) {
        return 0;
    }
    if (max_frame_size <= 65) {
        return max_frame_size - 2;
    }
    if (max_frame_size == 66) {
        return 63;
    }
    if (max_frame_size <= 16386) {
        return max_frame_size - 3;
    }
    if (max_frame_size <= 16388) {
        return 16383;
    }
    if (max_frame_size <= 1073741828ULL) {
        return max_frame_size - 5;
    }
    if (max_frame_size <= 1073741832ULL) {
        return 1073741823ULL;
    }
    return max_frame_size - 9;
}

struct SslDeleter {
    void operator()(SSL* p) const { SSL_free(p); }
};
using UniqueSsl = std::unique_ptr<SSL, SslDeleter>;

struct OsslCtxDeleter {
    void operator()(ngtcp2_crypto_ossl_ctx* p) const { ngtcp2_crypto_ossl_ctx_del(p); }
};
using UniqueOsslCtx = std::unique_ptr<ngtcp2_crypto_ossl_ctx, OsslCtxDeleter>;

struct Ngtcp2ConnDeleter {
    void operator()(ngtcp2_conn* p) const { ngtcp2_conn_del(p); }
};
using UniqueNgtcp2Conn = std::unique_ptr<ngtcp2_conn, Ngtcp2ConnDeleter>;

std::string last_openssl_error() {
    std::ostringstream oss;
    unsigned long err = 0;
    bool first = true;
    while ((err = ERR_get_error()) != 0) {
        if (!first) {
            oss << "; ";
        }
        first = false;
        char buf[256];
        ERR_error_string_n(err, buf, sizeof(buf));
        oss << buf;
    }
    return oss.str().empty() ? "" : oss.str();
}

void socket_addr_to_sockaddr(const base::SocketAddr& addr,
                             sockaddr_storage& out,
                             ngtcp2_socklen& out_len) {
    std::memset(&out, 0, sizeof(out));
    if (addr.is_ipv4()) {
        auto* sin = reinterpret_cast<sockaddr_in*>(&out);
        sin->sin_family = AF_INET;
        sin->sin_port = htons(addr.port());
        std::memcpy(&sin->sin_addr, addr.as_ipv4().octets.data(), 4);
        out_len = static_cast<ngtcp2_socklen>(sizeof(sockaddr_in));
    } else {
        auto* sin6 = reinterpret_cast<sockaddr_in6*>(&out);
        sin6->sin6_family = AF_INET6;
        sin6->sin6_port = htons(addr.port());
        std::memcpy(&sin6->sin6_addr, addr.as_ipv6().octets.data(), 16);
        out_len = static_cast<ngtcp2_socklen>(sizeof(sockaddr_in6));
    }
}

base::SocketAddr sockaddr_to_socket_addr(const ngtcp2_sockaddr* sa, ngtcp2_socklen len) {
    if (!sa || len == 0) {
        return kDefaultFakeAddr;
    }
    if (sa->sa_family == AF_INET && len >= static_cast<ngtcp2_socklen>(sizeof(sockaddr_in))) {
        const auto* sin = reinterpret_cast<const sockaddr_in*>(sa);
        base::Ipv4Addr v4{};
        std::memcpy(v4.octets.data(), &sin->sin_addr, 4);
        return base::SocketAddr(v4, ntohs(sin->sin_port));
    }
    if (sa->sa_family == AF_INET6 && len >= static_cast<ngtcp2_socklen>(sizeof(sockaddr_in6))) {
        const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(sa);
        base::Ipv6Addr v6{};
        std::memcpy(v6.octets.data(), &sin6->sin6_addr, 16);
        return base::SocketAddr(v6, ntohs(sin6->sin6_port));
    }
    return kDefaultFakeAddr;
}

EcnCodepoint ecn_from_ngtcp2(uint32_t ecn) noexcept {
    switch (ecn & 0x03U) {
        case NGTCP2_ECN_ECT_1:
            return EcnCodepoint::Ect1;
        case NGTCP2_ECN_ECT_0:
            return EcnCodepoint::Ect0;
        case NGTCP2_ECN_CE:
            return EcnCodepoint::Ce;
        default:
            return EcnCodepoint::None;
    }
}

uint32_t ecn_to_ngtcp2(EcnCodepoint ecn) noexcept {
    switch (ecn) {
        case EcnCodepoint::Ect1:
            return NGTCP2_ECN_ECT_1;
        case EcnCodepoint::Ect0:
            return NGTCP2_ECN_ECT_0;
        case EcnCodepoint::Ce:
            return NGTCP2_ECN_CE;
        case EcnCodepoint::None:
        default:
            return NGTCP2_ECN_NOT_ECT;
    }
}

void compute_stateless_reset_token(uint8_t out_token[NGTCP2_STATELESS_RESET_TOKENLEN],
                                   const std::array<uint8_t, 32>& secret,
                                   const ngtcp2_cid* cid) {
    blake3_hasher h;
    blake3_hasher_init_keyed(&h, secret.data());
    blake3_hasher_update(&h, cid->data, cid->datalen);
    blake3_hasher_finalize(&h, out_token, NGTCP2_STATELESS_RESET_TOKENLEN);
}

std::string normalize_group_name(const char* raw) {
    if (!raw || raw[0] == '\0') {
        return {};
    }
    std::string_view sv(raw);
    if (sv == "x25519" || sv == "X25519") {
        return "X25519";
    }
    if (sv == "X25519MLKEM768" || sv == "x25519mlkem768") {
        return "X25519MLKEM768";
    }
    if (sv == "prime256v1" || sv == "secp256r1" || sv == "P-256") {
        return "P-256";
    }
    if (sv == "secp384r1" || sv == "P-384") {
        return "P-384";
    }
    return std::string(sv);
}

void rand_cb(uint8_t* dest, size_t destlen, const ngtcp2_rand_ctx* /*rand_ctx*/) {
    if (destlen == 0) {
        return;
    }
    if (dest == nullptr) {
        std::abort();
    }
    constexpr size_t kMaxChunk = static_cast<size_t>(std::numeric_limits<int>::max());
    size_t offset = 0;
    while (offset < destlen) {
        const size_t chunk = std::min<size_t>(destlen - offset, kMaxChunk);
        if (RAND_bytes(dest + offset, static_cast<int>(chunk)) != 1) {
            std::abort();
        }
        offset += chunk;
    }
}

}  // namespace

// --- PathInfo ---

bool PathInfo::is_relay() const noexcept {
    if (transport_addr.has_value()) {
        return transport_addr->is_relay();
    }
    return MultipathMappedAddr::from_socket_addr(remote_addr).is_relay();
}

bool PathInfo::is_ip() const noexcept {
    if (transport_addr.has_value()) {
        return transport_addr->is_ip() && !is_iroh_mapped_ula(transport_addr->as_ip());
    }
    return MultipathMappedAddr::from_socket_addr(remote_addr).is_ip() &&
           !is_iroh_mapped_ula(remote_addr);
}

bool PathInfo::is_custom() const noexcept {
    if (transport_addr.has_value()) {
        return transport_addr->is_custom();
    }
    return MultipathMappedAddr::from_socket_addr(remote_addr).is_custom();
}

// --- PathWatcher ---

struct PathWatcher::SharedState {
    static constexpr size_t kMaxBufferedPathEvents = 64;
    static constexpr size_t kMaxTrackedOpenPaths = 16;

    uint64_t version = 1;
    uint64_t base_event_seq = 0;
    std::vector<PathInfo> open_paths;
    std::deque<PathEvent> events;
    bool closed = false;
    std::vector<std::weak_ptr<std::function<void()>>> listeners;

    void notify_all() {
        ++version;
        // Lock live slots and prune expired watchers before invoking callbacks so callbacks
        // may safely replace, clear, or register listeners without iterator invalidation.
        std::vector<std::shared_ptr<std::function<void()>>> live;
        live.reserve(listeners.size());
        for (auto it = listeners.begin(); it != listeners.end();) {
            if (auto sp = it->lock()) {
                live.push_back(std::move(sp));
                ++it;
            } else {
                it = listeners.erase(it);
            }
        }
        for (auto& slot : live) {
            if (auto cb = *slot) {
                cb();
            }
        }
    }
};

PathWatcher::PathWatcher(std::shared_ptr<SharedState> state) : shared_(std::move(state)) {
    if (shared_) {
        seen_version_ = shared_->version;
        cached_snapshot_ = shared_->open_paths;
        closed_ = shared_->closed;
        has_pending_snapshot_ = !closed_;
        event_cursor_ = shared_->base_event_seq + shared_->events.size();
    } else {
        closed_ = true;
    }
}

void PathWatcher::refresh_from_shared() {
    if (!shared_) {
        closed_ = true;
        return;
    }
    if (shared_->version != seen_version_) {
        seen_version_ = shared_->version;
        cached_snapshot_ = shared_->open_paths;
        closed_ = shared_->closed;
        has_pending_snapshot_ = !closed_;
    }
}

WatchStatus PathWatcher::poll_next(std::vector<PathInfo>& out_snapshot) {
    refresh_from_shared();
    if (closed_) {
        has_pending_snapshot_ = false;
        return WatchStatus::Closed;
    }
    if (has_pending_snapshot_) {
        has_pending_snapshot_ = false;
        out_snapshot = cached_snapshot_;
        return WatchStatus::Ready;
    }
    return WatchStatus::Pending;
}

WatchStatus PathWatcher::try_wait_any(const std::function<bool(const PathInfo&)>& pred,
                                      PathInfo& out_match) {
    refresh_from_shared();
    if (closed_) {
        has_pending_snapshot_ = false;
        return WatchStatus::Closed;
    }
    // Check current snapshot without consuming `has_pending_snapshot_`.
    for (const auto& p : cached_snapshot_) {
        if (pred(p)) {
            has_pending_snapshot_ = true;
            out_match = p;
            return WatchStatus::Ready;
        }
    }
    return WatchStatus::Pending;
}

WatchStatus PathWatcher::try_wait_none(const std::function<bool(const PathInfo&)>& pred,
                                       std::vector<PathInfo>& out_snapshot) {
    refresh_from_shared();
    if (closed_) {
        has_pending_snapshot_ = false;
        return WatchStatus::Closed;
    }
    bool any = false;
    for (const auto& p : cached_snapshot_) {
        if (pred(p)) {
            any = true;
            break;
        }
    }
    if (!any) {
        has_pending_snapshot_ = true;
        out_snapshot = cached_snapshot_;
        return WatchStatus::Ready;
    }
    return WatchStatus::Pending;
}

WatchStatus PathWatcher::try_wait_closed(PathId id, std::vector<PathInfo>& out_snapshot) {
    return try_wait_none([id](const PathInfo& p) { return p.id == id; }, out_snapshot);
}

std::optional<PathEvent> PathWatcher::pop_event() {
    if (!shared_) {
        return std::nullopt;
    }
    if (event_cursor_ < shared_->base_event_seq) {
        event_cursor_ = shared_->base_event_seq;
    }
    const uint64_t end_seq = shared_->base_event_seq + shared_->events.size();
    if (event_cursor_ >= end_seq) {
        return std::nullopt;
    }
    const size_t idx = static_cast<size_t>(event_cursor_ - shared_->base_event_seq);
    ++event_cursor_;
    return shared_->events[idx];
}

void PathWatcher::set_on_change(std::function<void()> cb) {
    if (!shared_ || !cb) {
        on_change_slot_.reset();
        return;
    }
    if (!on_change_slot_) {
        on_change_slot_ = std::make_shared<std::function<void()>>(std::move(cb));
        shared_->listeners.push_back(on_change_slot_);
    } else {
        *on_change_slot_ = std::move(cb);
    }
}

bool PathWatcher::is_closed() const noexcept {
    if (!shared_) {
        return true;
    }
    return shared_->closed;
}

// --- QuicStream ---

bool QuicStream::is_bidi() const noexcept {
    return conn_ ? conn_->stream_is_bidi(id_) : false;
}

bool QuicStream::is_0rtt() const noexcept {
    return conn_ ? conn_->stream_is_0rtt(id_) : false;
}

Result<size_t, StreamError> QuicStream::write(std::span<const uint8_t> data) {
    return conn_->stream_write(id_, data);
}

Result<void, StreamError> QuicStream::finish() {
    return conn_->stream_finish(id_);
}

Result<void, StreamError> QuicStream::reset(uint64_t app_error_code) {
    return conn_->stream_reset(id_, app_error_code);
}

Result<StreamReadResult, StreamError> QuicStream::read(size_t max_bytes) {
    return conn_->stream_read(id_, max_bytes);
}

Result<void, StreamError> QuicStream::stop_sending(uint64_t app_error_code) {
    return conn_->stream_stop_sending(id_, app_error_code);
}

size_t QuicStream::buffered_tx_bytes() const noexcept {
    return conn_ ? conn_->stream_buffered_tx(id_) : 0;
}

size_t QuicStream::readable_bytes() const noexcept {
    return conn_ ? conn_->stream_readable_bytes(id_) : 0;
}

// --- QuicConnection::Impl ---

struct SendChunk {
    uint64_t base_offset = 0;
    std::vector<uint8_t> data;
    size_t sent_len = 0;
};

struct StreamState {
    StreamId id = -1;
    bool is_bidi = true;
    bool is_local = true;
    bool accepted_by_app = true;
    bool opened_in_0rtt = false;
    bool zero_rtt_rejected = false;

    // TX state (stable chunk pointers until acked_stream_data_offset releases them!)
    std::deque<SendChunk> tx_chunks;
    uint64_t write_offset = 0;
    uint64_t sent_offset = 0;
    uint64_t acked_offset = 0;
    bool fin_requested = false;
    bool fin_sent = false;
    bool tx_reset = false;
    uint64_t tx_error_code = 0;
    bool tx_stopped_by_peer = false;
    bool tx_stop_delivered = false;
    uint64_t tx_stop_error_code = 0;
    bool tx_backpressure_blocked = false;

    // RX state
    std::deque<uint8_t> rx_buf;
    bool rx_fin = false;
    bool rx_fin_delivered = false;
    bool rx_reset = false;
    bool rx_reset_delivered = false;
    uint64_t rx_reset_error_code = 0;
    bool rx_stopped_locally = false;
    uint64_t rx_stop_error_code = 0;
    bool rx_saw_0rtt_data = false;

    bool ngtcp2_closed = false;
    bool stream_credit_replenished = false;

    [[nodiscard]] size_t buffered_tx_bytes() const noexcept {
        if (tx_chunks.empty() || tx_reset || tx_stopped_by_peer || zero_rtt_rejected ||
            ngtcp2_closed) {
            return 0;
        }
        return write_offset >= acked_offset ? static_cast<size_t>(write_offset - acked_offset) : 0;
    }

    [[nodiscard]] bool has_unsent_tx() const noexcept {
        if (tx_reset || tx_stopped_by_peer || zero_rtt_rejected || ngtcp2_closed) {
            return false;
        }
        return sent_offset < write_offset || (fin_requested && !fin_sent);
    }
};

struct QuicConnection::Impl {
    ConnectionId stable_id = 0;
    ConnectionSide side = ConnectionSide::Client;
    ConnectionState state = ConnectionState::Connecting;
    TlsContext* tls_ctx = nullptr;
    QuicTransportConfig config;
    std::array<uint8_t, 32> stateless_reset_secret{};
    CidCallbacks cid_cbs;

    // Addresses
    base::SocketAddr local_addr;
    base::SocketAddr remote_addr;
    sockaddr_storage local_sa{};
    ngtcp2_socklen local_salen = 0;
    sockaddr_storage remote_sa{};
    ngtcp2_socklen remote_salen = 0;
    uint16_t migration_port_counter = 1;
    // Pending probed migration path (remote -> local) when migrate_path(..., immediate=false)
    // is awaiting PATH_RESPONSE validation.
    std::optional<std::pair<base::SocketAddr, base::SocketAddr>> pending_probe_path;

    // TLS / ngtcp2 state (declaration order controls destruction order!)
    PeerVerifyState verify_state;
    std::function<void(SSL*, SSL_SESSION*)> client_ticket_cb;
    ngtcp2_crypto_conn_ref conn_ref{};
    UniqueSsl ssl;
    UniqueOsslCtx ossl_ctx;
    UniqueNgtcp2Conn conn;

    // Local CIDs currently registered with QuicEndpoint
    std::vector<std::vector<uint8_t>> local_cids;

    // Handshake / 0-RTT metadata
    bool initial_tx_done = false;
    bool handshake_completed = false;
    bool handshake_confirmed = false;
    bool early_data_attempted = false;
    bool early_data_accepted = false;
    bool session_resumed = false;
    bool client_used_cached_ticket = false;
    bool zero_rtt_ready_notified = false;
    bool closed_notified = false;
    uint32_t quic_version = NGTCP2_PROTO_VER_V1;

    // Cached negotiated info (preserved even after closing)
    std::vector<uint8_t> negotiated_alpn;
    std::string negotiated_group;
    std::string negotiated_tls_version;
    std::string negotiated_cipher;
    int client_cert_type = -1;
    int server_cert_type = -1;
    bool sni_absent = true;

    // Closing / draining state
    bool pending_close = false;
    bool close_pkt_sent = false;
    std::string pending_close_reason;
    ngtcp2_ccerr pending_ccerr{};
    CloseReason close_reason;
    uint64_t close_drain_expiry_ns = std::numeric_limits<uint64_t>::max();
    uint64_t last_now_ns = 0;

    // Streams
    std::map<StreamId, StreamState> streams;
    std::set<StreamId> tx_ready_streams;
    std::deque<StreamId> incoming_bidi;
    std::deque<StreamId> incoming_uni;
    std::deque<StreamId> stopped_tombstone_order;
    StreamId rr_last_stream_id = -1;

    // Reentrancy & UAF dispatch pins
    uint32_t dispatch_depth = 0;
    bool in_ngtcp2_io = false;

    struct ScopedDispatchGuard {
        Impl& impl;
        explicit ScopedDispatchGuard(Impl& i) noexcept : impl(i) { ++impl.dispatch_depth; }
        ~ScopedDispatchGuard() { --impl.dispatch_depth; }
    };

    struct ScopedNgtcp2IoGuard {
        Impl& impl;
        explicit ScopedNgtcp2IoGuard(Impl& i) noexcept : impl(i) { impl.in_ngtcp2_io = true; }
        ~ScopedNgtcp2IoGuard() { impl.in_ngtcp2_io = false; }
    };

    // Datagrams (RFC 9221)
    std::deque<std::vector<uint8_t>> tx_datagrams;
    size_t tx_datagram_bytes = 0;
    std::deque<std::vector<uint8_t>> rx_datagrams;
    size_t rx_datagram_bytes = 0;
    uint64_t datagrams_sent = 0;
    uint64_t datagrams_recv = 0;
    uint64_t next_dgram_id = 1;

    // Path tracking & PathWatcher shared state
    std::shared_ptr<PathWatcher::SharedState> path_state =
        std::make_shared<PathWatcher::SharedState>();
    PathId next_path_id = 1;
    PathId selected_path_id = 0;

    // User callbacks
    std::function<void(StreamId)> on_readable;
    std::function<void(StreamId)> on_writable;
    std::function<void(StreamId, bool)> on_stream_opened;
    std::function<void(StreamId, uint64_t)> on_stream_reset;
    std::function<void(StreamId, uint64_t)> on_stream_stopped;
    std::function<void(std::span<const uint8_t>)> on_datagram;
    std::function<void()> on_handshake_completed;
    std::function<void()> on_0rtt_ready;
    std::function<void(const CloseReason&)> on_closed;
    std::function<void(const PathEvent&)> on_path_event;

    ~Impl() {
        // Mark path_state closed without firing user callbacks from destructor.
        if (path_state && !path_state->closed) {
            path_state->closed = true;
            path_state->open_paths.clear();
            ++path_state->version;
        }
        // Clear all OpenSSL ex_data/app_data pointers BEFORE freeing SSL or ngtcp2_conn
        // (required by ngtcp2_crypto_ossl_configure_*_session documentation).
        if (ssl) {
            // RFC 9001 §4.2 forbids TLS close_notify in QUIC; mark shutdown so SSL_free() does
            // not treat normal QUIC teardown as a bad session and flip `not_resumable = 1`.
            SSL_set_shutdown(ssl.get(), SSL_SENT_SHUTDOWN | SSL_RECEIVED_SHUTDOWN);
            SSL_set_app_data(ssl.get(), nullptr);
            SSL_set_ex_data(ssl.get(), TlsContext::peer_verify_ex_data_index(), nullptr);
            SSL_set_ex_data(ssl.get(), TlsContext::ticket_handler_ex_data_index(), nullptr);
            SSL_set_ex_data(ssl.get(), TlsContext::quic_version_ex_data_index(), nullptr);
        }
        // Destroy ngtcp2_conn before ossl_ctx and ssl so callbacks never see dead objects.
        conn.reset();
        ossl_ctx.reset();
        ssl.reset();
        OPENSSL_cleanse(stateless_reset_secret.data(), stateless_reset_secret.size());
    }

    void drop_unsent_tx_tail(StreamState& st) {
        size_t dropped_bytes = 0;
        while (!st.tx_chunks.empty() && st.tx_chunks.back().sent_len == 0) {
            dropped_bytes += st.tx_chunks.back().data.size();
            st.tx_chunks.pop_back();
        }
        if (dropped_bytes <= st.write_offset) {
            st.write_offset -= dropped_bytes;
        } else {
            st.write_offset = st.sent_offset;
        }
        if (st.write_offset < st.acked_offset) {
            st.acked_offset = st.write_offset;
        }
    }

    void sync_tx_ready(const StreamState& st) {
        if (st.has_unsent_tx()) {
            tx_ready_streams.insert(st.id);
        } else {
            tx_ready_streams.erase(st.id);
        }
    }

    void release_stream_rx_buf(StreamState& st) {
        if (!st.rx_buf.empty()) {
            if (conn) {
                ngtcp2_conn_extend_max_offset(conn.get(), st.rx_buf.size());
            }
            st.rx_buf.clear();
        }
    }

    void mark_remote_stream_accepted(StreamState& st) {
        if (!st.is_local && !st.accepted_by_app) {
            st.accepted_by_app = true;
            auto& q = st.is_bidi ? incoming_bidi : incoming_uni;
            q.erase(std::remove(q.begin(), q.end(), st.id), q.end());
        }
    }

    void maybe_finalize_stream(StreamId sid) {
        auto it = streams.find(sid);
        if (it == streams.end()) {
            return;
        }
        auto& st = it->second;
        if (!st.ngtcp2_closed) {
            return;
        }
        if (!st.is_local && !st.accepted_by_app) {
            return;
        }
        const bool rx_done = (st.is_local && !st.is_bidi) ||
                             (st.rx_buf.empty() &&
                              (st.rx_fin_delivered || st.rx_reset_delivered ||
                               st.rx_stopped_locally));
        if (!rx_done) {
            return;
        }
        const bool awaiting_stop_observation =
            (st.is_bidi || st.is_local) && st.tx_stopped_by_peer &&
            !st.tx_stop_delivered && !st.fin_requested && !st.tx_reset;

        if (!st.is_local && !st.stream_credit_replenished && conn) {
            st.stream_credit_replenished = true;
            if (st.is_bidi) {
                ngtcp2_conn_extend_max_streams_bidi(conn.get(), 1);
            } else {
                ngtcp2_conn_extend_max_streams_uni(conn.get(), 1);
            }
        }

        if (awaiting_stop_observation) {
            constexpr size_t kMaxStoppedTombstones = 64;
            stopped_tombstone_order.push_back(sid);
            while (stopped_tombstone_order.size() > kMaxStoppedTombstones) {
                const StreamId old_sid = stopped_tombstone_order.front();
                stopped_tombstone_order.pop_front();
                if (old_sid == sid) {
                    continue;
                }
                tx_ready_streams.erase(old_sid);
                if (auto oit = streams.find(old_sid); oit != streams.end()) {
                    release_stream_rx_buf(oit->second);
                    streams.erase(oit);
                }
            }
            return;
        }

        release_stream_rx_buf(st);
        tx_ready_streams.erase(sid);
        streams.erase(it);
    }

    static ngtcp2_conn* get_conn_cb(ngtcp2_crypto_conn_ref* ref) {
        return static_cast<Impl*>(ref->user_data)->conn.get();
    }

    void register_cid(const uint8_t* data, size_t len) {
        std::vector<uint8_t> cid(data, data + len);
        local_cids.push_back(cid);
        if (cid_cbs.on_add_cid) {
            cid_cbs.on_add_cid(cid, stable_id);
        }
    }

    void unregister_cid(const uint8_t* data, size_t len) {
        std::vector<uint8_t> target(data, data + len);
        local_cids.erase(std::remove(local_cids.begin(), local_cids.end(), target),
                         local_cids.end());
        if (cid_cbs.on_remove_cid) {
            cid_cbs.on_remove_cid(target);
        }
    }

    void emit_path_event(const PathEvent& ev) {
        if (auto ps = path_state) {
            ps->events.push_back(ev);
            while (ps->events.size() > PathWatcher::SharedState::kMaxBufferedPathEvents) {
                ps->events.pop_front();
                ++ps->base_event_seq;
            }
        }
        if (auto cb = on_path_event) {
            cb(ev);
        }
    }

    uint64_t current_rtt_us() const noexcept {
        if (!conn) {
            return static_cast<uint64_t>(config.initial_rtt.count()) * 1000ULL;
        }
        ngtcp2_conn_info ci{};
        ngtcp2_conn_get_conn_info2(conn.get(), &ci);
        return ci.smoothed_rtt / 1000ULL;
    }

    PathId ensure_path_open(const base::SocketAddr& rem,
                            const base::SocketAddr& loc,
                            bool mark_selected,
                            bool mark_validated,
                            std::optional<base::TransportAddr> taddr = std::nullopt) {
        auto ps = path_state;
        if (!ps || ps->closed) {
            return 0;
        }
        for (auto& p : ps->open_paths) {
            if (p.remote_addr == rem && p.local_addr == loc) {
                const PathId id = p.id;
                bool changed = false;
                std::optional<PathInfo> selected_snapshot;
                if (taddr.has_value() && !p.transport_addr.has_value()) {
                    p.transport_addr = taddr;
                    changed = true;
                }
                if (mark_validated && !p.is_validated) {
                    p.is_validated = true;
                    changed = true;
                }
                if (mark_selected && !p.is_selected) {
                    for (auto& other : ps->open_paths) {
                        other.is_selected = false;
                    }
                    p.is_selected = true;
                    selected_path_id = id;
                    p.rtt_us = current_rtt_us();
                    selected_snapshot = p;
                    changed = true;
                }
                if (selected_snapshot.has_value()) {
                    emit_path_event(PathEvent{PathEventKind::Selected, *selected_snapshot});
                }
                if (changed && !ps->closed) {
                    ps->notify_all();
                }
                return id;
            }
        }

        while (ps->open_paths.size() >= PathWatcher::SharedState::kMaxTrackedOpenPaths) {
            auto evict_it = std::find_if(
                ps->open_paths.begin(), ps->open_paths.end(),
                [](const PathInfo& p) { return !p.is_selected && !p.is_validated; });
            if (evict_it == ps->open_paths.end()) {
                evict_it = std::find_if(
                    ps->open_paths.begin(), ps->open_paths.end(),
                    [](const PathInfo& p) { return !p.is_selected; });
            }
            if (evict_it == ps->open_paths.end()) {
                break;
            }
            PathInfo evicted = *evict_it;
            ps->open_paths.erase(evict_it);
            emit_path_event(PathEvent{PathEventKind::Closed, evicted});
            if (ps->closed) {
                return 0;
            }
        }

        if (ps->closed) {
            return 0;
        }

        PathInfo info;
        info.id = next_path_id++;
        info.local_addr = loc;
        info.remote_addr = rem;
        info.transport_addr = std::move(taddr);
        info.is_validated = mark_validated;
        info.is_selected = mark_selected;
        info.rtt_us = current_rtt_us();

        if (mark_selected) {
            for (auto& other : ps->open_paths) {
                other.is_selected = false;
            }
            selected_path_id = info.id;
        }

        const PathId id = info.id;
        ps->open_paths.push_back(info);
        emit_path_event(PathEvent{PathEventKind::Opened, info});
        if (mark_selected && !ps->closed) {
            emit_path_event(PathEvent{PathEventKind::Selected, info});
        }
        if (!ps->closed) {
            ps->notify_all();
        }
        return id;
    }

    void close_all_paths_on_conn_close() {
        auto ps = path_state;
        if (!ps || ps->closed) {
            return;
        }
        const uint64_t rtt = current_rtt_us();
        auto paths_snapshot = std::move(ps->open_paths);
        ps->open_paths.clear();
        ps->closed = true;
        for (auto& p : paths_snapshot) {
            p.rtt_us = rtt;
            emit_path_event(PathEvent{PathEventKind::Closed, p});
        }
        ps->notify_all();
    }

    void update_negotiated_tls_metadata() {
        if (!ssl) {
            return;
        }
        const unsigned char* alpn_ptr = nullptr;
        unsigned int alpn_len = 0;
        SSL_get0_alpn_selected(ssl.get(), &alpn_ptr, &alpn_len);
        if (alpn_ptr && alpn_len > 0) {
            negotiated_alpn.assign(alpn_ptr, alpn_ptr + alpn_len);
        }

        const char* ver = SSL_get_version(ssl.get());
        if (ver) {
            negotiated_tls_version = ver;
        }
        const char* cipher = SSL_get_cipher_name(ssl.get());
        if (cipher) {
            negotiated_cipher = cipher;
        }
        const char* grp = SSL_get0_group_name(ssl.get());
        if (grp) {
            negotiated_group = normalize_group_name(grp);
        }

        client_cert_type = SSL_get_negotiated_client_cert_type(ssl.get());
        server_cert_type = SSL_get_negotiated_server_cert_type(ssl.get());
        if (side == ConnectionSide::Server) {
            sni_absent = (SSL_get_servername(ssl.get(), TLSEXT_NAMETYPE_host_name) == nullptr);
        } else {
            sni_absent = true;
        }
        session_resumed = (SSL_session_reused(ssl.get()) == 1);
    }

    void mark_0rtt_streams_rejected() {
        std::vector<StreamId> rejected_ids;
        for (auto& [sid, st] : streams) {
            if (st.opened_in_0rtt) {
                st.zero_rtt_rejected = true;
                st.tx_chunks.clear();
                release_stream_rx_buf(st);
                tx_ready_streams.erase(sid);
                rejected_ids.push_back(sid);
            }
        }
        auto w_cb = on_writable;
        auto r_cb = on_readable;
        for (StreamId sid : rejected_ids) {
            if (w_cb) {
                w_cb(sid);
            }
            if (r_cb) {
                r_cb(sid);
            }
        }
    }

    void handle_new_session_ticket(SSL* s, SSL_SESSION* session) {
        if (!tls_ctx || !conn || !handshake_completed ||
            !verify_state.expected_peer.has_value() ||
            !verify_state.verified_peer.has_value() ||
            verify_state.verified_peer->is_small_order() ||
            *verify_state.verified_peer != *verify_state.expected_peer) {
            return;
        }
        if (SSL_SESSION_get_max_early_data(session) == 0) {
            return;
        }
        update_negotiated_tls_metadata();
        if (negotiated_alpn.empty()) {
            return;
        }
        std::array<uint8_t, 512> tp_buf{};
        ngtcp2_ssize tp_len =
            ngtcp2_conn_encode_0rtt_transport_params2(conn.get(), tp_buf.data(), tp_buf.size());
        if (tp_len < 0) {
            return;
        }

        // Duplicate the SSL_SESSION so teardown of this connection's SSL* can never mutate
        // `not_resumable` on the ticket stored in SessionTicketStore.
        SSL_SESSION* dup_session = SSL_SESSION_dup(session);
        if (!dup_session) {
            return;
        }

        CachedSessionTicket entry;
        entry.bucket_name = encode_sni_name(*verify_state.expected_peer);
        entry.alpn = negotiated_alpn;
        entry.quic_0rtt_transport_params.assign(tp_buf.data(), tp_buf.data() + tp_len);
        entry.session = std::shared_ptr<ssl_session_st>(
            dup_session, [](ssl_session_st* p) { SSL_SESSION_free(p); });

        tls_ctx->session_ticket_store().put(*verify_state.expected_peer, std::move(entry));
        (void)s;
    }

    void enter_closed_or_draining(ConnectionState next_state,
                                  const CloseReason& reason,
                                  uint64_t now_ns) {
        if (state == ConnectionState::Closed) {
            return;
        }
        if (!close_reason.is_closed()) {
            close_reason = reason;
        }
        state = next_state;
        if (next_state == ConnectionState::Closing || next_state == ConnectionState::Draining) {
            uint64_t pto = conn ? ngtcp2_conn_get_pto2(conn.get())
                                : 300ULL * NGTCP2_MILLISECONDS;
            if (pto == 0) {
                pto = 100ULL * NGTCP2_MILLISECONDS;
            }
            close_drain_expiry_ns = now_ns + 3ULL * pto;
        } else {
            close_drain_expiry_ns = std::numeric_limits<uint64_t>::max();
        }
        close_all_paths_on_conn_close();
        if (!closed_notified) {
            closed_notified = true;
            if (auto cb = on_closed) {
                const CloseReason reason_copy = close_reason;
                cb(reason_copy);
            }
        }
    }

    void populate_close_reason_from_ccerr(const ngtcp2_ccerr* ccerr) {
        if (!ccerr) {
            return;
        }
        CloseReason cr;
        cr.is_local = false;
        cr.error_code = ccerr->error_code;
        if (ccerr->reason && ccerr->reasonlen > 0) {
            cr.reason.assign(reinterpret_cast<const char*>(ccerr->reason), ccerr->reasonlen);
        }
        if (ccerr->type == NGTCP2_CCERR_TYPE_APPLICATION) {
            cr.kind = CloseKind::Application;
        } else if (ccerr->type == NGTCP2_CCERR_TYPE_IDLE_CLOSE) {
            cr.kind = CloseKind::IdleTimeout;
        } else {
            if (ccerr->error_code == NGTCP2_CONNECTION_REFUSED) {
                cr.kind = CloseKind::Refused;
            } else if (ccerr->error_code >= 0x100 && ccerr->error_code <= 0x1ff) {
                cr.tls_alert = static_cast<uint8_t>(ccerr->error_code - 0x100);
                cr.kind = handshake_completed ? CloseKind::Transport : CloseKind::HandshakeFailed;
            } else {
                cr.kind = handshake_completed ? CloseKind::Transport : CloseKind::HandshakeFailed;
            }
        }
        close_reason = std::move(cr);
    }

    // --- ngtcp2 callbacks ---

    static int cb_get_new_cid(ngtcp2_conn* /*c*/,
                              ngtcp2_cid* cid,
                              uint8_t* token,
                              size_t cidlen,
                              void* user_data) {
        auto* self = static_cast<Impl*>(user_data);
        if (RAND_bytes(cid->data, static_cast<int>(cidlen)) != 1) {
            return NGTCP2_ERR_CALLBACK_FAILURE;
        }
        cid->datalen = cidlen;
        compute_stateless_reset_token(token, self->stateless_reset_secret, cid);
        self->register_cid(cid->data, cid->datalen);
        return 0;
    }

    static int cb_remove_cid(ngtcp2_conn* /*c*/, const ngtcp2_cid* cid, void* user_data) {
        auto* self = static_cast<Impl*>(user_data);
        self->unregister_cid(cid->data, cid->datalen);
        return 0;
    }

    static int cb_handshake_completed(ngtcp2_conn* c, void* user_data) {
        auto* self = static_cast<Impl*>(user_data);
        self->update_negotiated_tls_metadata();

        // Authoritatively derive whether OpenSSL actually accepted PSK session resumption.
        self->session_resumed = (SSL_session_reused(self->ssl.get()) == 1);

        // Check early data acceptance/rejection.
        const int ed_status = SSL_get_early_data_status(self->ssl.get());
        if (self->side == ConnectionSide::Client) {
            if (self->early_data_attempted) {
                self->early_data_accepted = (ed_status == SSL_EARLY_DATA_ACCEPTED);
                if (!self->early_data_accepted) {
                    // OpenSSL reports early-data rejection at handshake completion.
                    if (ngtcp2_conn_tls_early_data_rejected(c) != 0) {
                        return NGTCP2_ERR_CALLBACK_FAILURE;
                    }
                    self->mark_0rtt_streams_rejected();
                }
            }
            // On resumed TLS 1.3 sessions, OpenSSL does not re-run VerifyPeerRpkCallback.
            // The cached ticket came from the expected_peer bucket, which was verified
            // against expected_peer during the original full handshake.
            if (self->session_resumed && self->client_used_cached_ticket &&
                self->verify_state.expected_peer.has_value()) {
                // Cross-check SSL_get0_peer_rpk if OpenSSL restored it in the session.
                if (EVP_PKEY* rpk = SSL_get0_peer_rpk(self->ssl.get())) {
                    std::array<uint8_t, 32> raw{};
                    size_t raw_len = raw.size();
                    if (!EVP_PKEY_is_a(rpk, "ED25519") ||
                        EVP_PKEY_get_raw_public_key(rpk, raw.data(), &raw_len) != 1 ||
                        raw_len != 32 ||
                        raw != self->verify_state.expected_peer->as_bytes()) {
                        self->verify_state.rejected = true;
                        self->verify_state.reject_reason = "resumed peer RPK mismatch";
                        return NGTCP2_ERR_CALLBACK_FAILURE;
                    }
                }
                self->verify_state.verified_peer = self->verify_state.expected_peer;
            }
        } else {
            self->early_data_accepted = (ed_status == SSL_EARLY_DATA_ACCEPTED);
            if (self->session_resumed && self->verify_state.ticket_peer.has_value()) {
                if (EVP_PKEY* rpk = SSL_get0_peer_rpk(self->ssl.get())) {
                    std::array<uint8_t, 32> raw{};
                    size_t raw_len = raw.size();
                    if (!EVP_PKEY_is_a(rpk, "ED25519") ||
                        EVP_PKEY_get_raw_public_key(rpk, raw.data(), &raw_len) != 1 ||
                        raw_len != 32 ||
                        raw != self->verify_state.ticket_peer->as_bytes()) {
                        self->verify_state.rejected = true;
                        self->verify_state.reject_reason = "resumed server peer RPK mismatch";
                        return NGTCP2_ERR_CALLBACK_FAILURE;
                    }
                }
                self->verify_state.verified_peer = self->verify_state.ticket_peer;
            }
        }

        // Strict verification checks on full (non-resumed) handshakes (including fallback from
        // a decrypted ticket when OpenSSL chose a full handshake):
        if (!self->session_resumed) {
            if (!self->verify_state.full_rpk_verified) {
                self->verify_state.rejected = true;
                self->verify_state.reject_reason =
                    "full handshake did not pass RFC 7250 RPK verification";
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            if (self->client_cert_type != TLSEXT_cert_type_rpk ||
                self->server_cert_type != TLSEXT_cert_type_rpk) {
                self->verify_state.rejected = true;
                self->verify_state.reject_reason =
                    "RFC 7250 Raw Public Keys were not negotiated on both sides";
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            if (SSL_get0_peer_certificate(self->ssl.get()) != nullptr) {
                self->verify_state.rejected = true;
                self->verify_state.reject_reason = "unexpected X.509 certificate in RPK-only mode";
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
        }

        if (!self->verify_state.verified_peer.has_value() ||
            self->verify_state.verified_peer->is_small_order()) {
            self->verify_state.rejected = true;
            self->verify_state.reject_reason =
                "peer EndpointId was not authenticated or is a small-order torsion point";
            return NGTCP2_ERR_CALLBACK_FAILURE;
        }
        if (self->negotiated_alpn.empty()) {
            self->verify_state.rejected = true;
            self->verify_state.reject_reason = "no ALPN negotiated";
            return NGTCP2_ERR_CALLBACK_FAILURE;
        }

        self->handshake_completed = true;
        if (self->state == ConnectionState::Connecting || self->state == ConnectionState::ZeroRtt) {
            self->state = ConnectionState::Established;
        }
        // Mark initial path validated now that handshake succeeded.
        self->ensure_path_open(self->remote_addr, self->local_addr, true, true);

        if (auto cb = self->on_handshake_completed) {
            cb();
        }
        return 0;
    }

    static int cb_handshake_confirmed(ngtcp2_conn* /*c*/, void* user_data) {
        auto* self = static_cast<Impl*>(user_data);
        self->handshake_confirmed = true;
        return 0;
    }

    static int cb_tls_early_data_rejected(ngtcp2_conn* /*c*/, void* user_data) {
        auto* self = static_cast<Impl*>(user_data);
        self->early_data_accepted = false;
        self->mark_0rtt_streams_rejected();
        return 0;
    }

    static int cb_stream_open(ngtcp2_conn* c, int64_t stream_id, void* user_data) {
        auto* self = static_cast<Impl*>(user_data);
        const bool bidi = (ngtcp2_is_bidi_stream(stream_id) != 0);
        const bool local = (ngtcp2_conn_is_local_stream2(c, stream_id) != 0);
        StreamState st;
        st.id = stream_id;
        st.is_bidi = bidi;
        st.is_local = local;
        st.accepted_by_app = local;
        st.opened_in_0rtt = !self->handshake_completed;
        self->streams.insert_or_assign(stream_id, std::move(st));
        if (!local) {
            if (bidi) {
                self->incoming_bidi.push_back(stream_id);
            } else {
                self->incoming_uni.push_back(stream_id);
            }
        }
        if (auto cb = self->on_stream_opened) {
            cb(stream_id, bidi);
        }
        return 0;
    }

    static int cb_recv_stream_data(ngtcp2_conn* c,
                                   uint32_t flags,
                                   int64_t stream_id,
                                   uint64_t /*offset*/,
                                   const uint8_t* data,
                                   size_t datalen,
                                   void* user_data,
                                   void* /*stream_user_data*/) {
        auto* self = static_cast<Impl*>(user_data);
        auto it = self->streams.find(stream_id);
        if (it == self->streams.end()) {
            // Defensive: create stream state if somehow not created by stream_open.
            const bool local = (ngtcp2_conn_is_local_stream2(c, stream_id) != 0);
            StreamState st;
            st.id = stream_id;
            st.is_bidi = (ngtcp2_is_bidi_stream(stream_id) != 0);
            st.is_local = local;
            st.accepted_by_app = local;
            st.opened_in_0rtt = ((flags & NGTCP2_STREAM_DATA_FLAG_0RTT) != 0);
            it = self->streams.emplace(stream_id, std::move(st)).first;
        }
        auto& st = it->second;
        if (flags & NGTCP2_STREAM_DATA_FLAG_0RTT) {
            st.rx_saw_0rtt_data = true;
            if (self->side == ConnectionSide::Server) {
                self->early_data_attempted = true;
                self->early_data_accepted = true;
            }
        }
        if (datalen > 0 && !st.rx_stopped_locally && !st.rx_reset) {
            st.rx_buf.insert(st.rx_buf.end(), data, data + datalen);
        } else if (datalen > 0) {
            // Immediately return connection-level flow control credit for discarded bytes.
            ngtcp2_conn_extend_max_offset(c, datalen);
        }
        if (flags & NGTCP2_STREAM_DATA_FLAG_FIN) {
            st.rx_fin = true;
        }
        if (auto cb = self->on_readable) {
            cb(stream_id);
        }
        return 0;
    }

    static int cb_acked_stream_data_offset(ngtcp2_conn* /*c*/,
                                           int64_t stream_id,
                                           uint64_t offset,
                                           uint64_t datalen,
                                           void* user_data,
                                           void* /*stream_user_data*/) {
        auto* self = static_cast<Impl*>(user_data);
        auto it = self->streams.find(stream_id);
        if (it == self->streams.end()) {
            return 0;
        }
        auto& st = it->second;
        const size_t limit = self->config.effective_stream_send_buffer_limit();
        const bool was_full = st.buffered_tx_bytes() >= limit || st.tx_backpressure_blocked;

        uint64_t new_acked = offset + datalen;
        if (new_acked > st.acked_offset) {
            st.acked_offset = new_acked;
        }

        // Release chunks whose entire byte range has been ACKed by peer.
        while (!st.tx_chunks.empty()) {
            const auto& front = st.tx_chunks.front();
            if (front.base_offset + front.data.size() <= st.acked_offset) {
                st.tx_chunks.pop_front();
            } else {
                break;
            }
        }

        if (was_full && st.buffered_tx_bytes() < limit) {
            st.tx_backpressure_blocked = false;
            if (auto cb = self->on_writable) {
                cb(stream_id);
            }
        }
        return 0;
    }

    static int cb_extend_max_stream_data(ngtcp2_conn* /*c*/,
                                         int64_t stream_id,
                                         uint64_t /*max_data*/,
                                         void* user_data,
                                         void* /*stream_user_data*/) {
        auto* self = static_cast<Impl*>(user_data);
        if (auto cb = self->on_writable) {
            cb(stream_id);
        }
        return 0;
    }

    static int cb_stream_reset(ngtcp2_conn* /*c*/,
                               int64_t stream_id,
                               uint64_t /*final_size*/,
                               uint64_t app_error_code,
                               void* user_data,
                               void* /*stream_user_data*/) {
        auto* self = static_cast<Impl*>(user_data);
        auto it = self->streams.find(stream_id);
        if (it != self->streams.end()) {
            it->second.rx_reset = true;
            it->second.rx_reset_error_code = app_error_code;
            // Immediately discard unread buffered bytes and return connection-level MAX_DATA
            // credit so reset streams can never deadlock connection flow control.
            self->release_stream_rx_buf(it->second);
        }
        if (auto cb = self->on_stream_reset) {
            cb(stream_id, app_error_code);
        }
        if (auto cb = self->on_readable) {
            cb(stream_id);
        }
        return 0;
    }

    static int cb_recv_stop_sending(ngtcp2_conn* c,
                                    int64_t stream_id,
                                    uint64_t app_error_code,
                                    void* user_data,
                                    void* /*stream_user_data*/) {
        auto* self = static_cast<Impl*>(user_data);
        bool should_shutdown = false;
        auto it = self->streams.find(stream_id);
        if (it != self->streams.end()) {
            auto& st = it->second;
            st.tx_stopped_by_peer = true;
            st.tx_stop_error_code = app_error_code;
            self->sync_tx_ready(st);
            should_shutdown = !st.tx_reset && !st.ngtcp2_closed;
        }
        if (should_shutdown && c) {
            int rv = ngtcp2_conn_shutdown_stream_write(c, 0, stream_id, app_error_code);
            if (rv != 0 && rv != NGTCP2_ERR_STREAM_NOT_FOUND &&
                rv != NGTCP2_ERR_STREAM_SHUT_WR) {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
            // Re-lookup in case cb_stream_close2 fired synchronously during shutdown.
            it = self->streams.find(stream_id);
        } else {
            it = self->streams.find(stream_id);
        }
        if (it != self->streams.end()) {
            self->drop_unsent_tx_tail(it->second);
            self->sync_tx_ready(it->second);
        }
        if (auto cb = self->on_stream_stopped) {
            cb(stream_id, app_error_code);
        }
        if (auto cb = self->on_writable) {
            cb(stream_id);
        }
        return 0;
    }

    static int cb_stream_close2(ngtcp2_conn* /*c*/,
                                uint32_t flags,
                                int64_t stream_id,
                                uint64_t rx_app_error_code,
                                uint64_t tx_app_error_code,
                                void* user_data,
                                void* /*stream_user_data*/) {
        auto* self = static_cast<Impl*>(user_data);
        auto it = self->streams.find(stream_id);
        if (it != self->streams.end()) {
            auto& st = it->second;
            st.ngtcp2_closed = true;
            st.tx_chunks.clear();
            self->tx_ready_streams.erase(stream_id);
            if ((flags & NGTCP2_STREAM_CLOSE2_FLAG_RX_APP_ERROR_CODE_SET) && !st.rx_reset) {
                st.rx_reset = true;
                st.rx_reset_error_code = rx_app_error_code;
                self->release_stream_rx_buf(st);
            }
            if ((flags & NGTCP2_STREAM_CLOSE2_FLAG_TX_APP_ERROR_CODE_SET) &&
                !st.tx_stopped_by_peer && !st.tx_reset) {
                st.tx_stopped_by_peer = true;
                st.tx_stop_error_code = tx_app_error_code;
            }
            // Note: MAX_STREAMS credit is ONLY replenished (and StreamState erased) inside
            // `maybe_finalize_stream()` AFTER the local application has accepted and finished
            // consuming the stream, preventing unaccepted stream-flood memory/CPU DoS.
            self->maybe_finalize_stream(stream_id);
        }
        return 0;
    }

    static int cb_recv_datagram(ngtcp2_conn* /*c*/,
                                uint32_t flags,
                                const uint8_t* data,
                                size_t datalen,
                                void* user_data) {
        auto* self = static_cast<Impl*>(user_data);
        if ((flags & NGTCP2_DATAGRAM_FLAG_0RTT) && self->side == ConnectionSide::Server) {
            self->early_data_attempted = true;
            self->early_data_accepted = true;
        }
        ++self->datagrams_recv;
        const size_t max_buf = self->config.datagram_receive_buffer_size;
        if (max_buf > 0 && datalen <= max_buf) {
            while (!self->rx_datagrams.empty() &&
                   (self->rx_datagrams.size() >= kMaxQueuedDatagrams ||
                    self->rx_datagram_bytes > max_buf - datalen)) {
                self->rx_datagram_bytes -= self->rx_datagrams.front().size();
                self->rx_datagrams.pop_front();
            }
            self->rx_datagrams.emplace_back(data, data + datalen);
            self->rx_datagram_bytes += datalen;
        }
        if (auto cb = self->on_datagram) {
            cb(std::span<const uint8_t>(data, datalen));
        }
        return 0;
    }

    static int cb_path_validation(ngtcp2_conn* /*c*/,
                                  uint32_t /*flags*/,
                                  const ngtcp2_path* path,
                                  const ngtcp2_path* /*old_path*/,
                                  ngtcp2_path_validation_result res,
                                  void* user_data) {
        auto* self = static_cast<Impl*>(user_data);
        self->pending_probe_path.reset();
        if (res == NGTCP2_PATH_VALIDATION_RESULT_SUCCESS && path != nullptr) {
            auto loc = sockaddr_to_socket_addr(path->local.addr, path->local.addrlen);
            auto rem = sockaddr_to_socket_addr(path->remote.addr, path->remote.addrlen);
            self->local_addr = loc;
            self->remote_addr = rem;
            socket_addr_to_sockaddr(loc, self->local_sa, self->local_salen);
            socket_addr_to_sockaddr(rem, self->remote_sa, self->remote_salen);
            self->ensure_path_open(rem, loc, true, true);
        }
        return 0;
    }

    void populate_common_callbacks(ngtcp2_callbacks& cb) const {
        cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
        cb.encrypt = ngtcp2_crypto_encrypt_cb;
        cb.decrypt = ngtcp2_crypto_decrypt_cb;
        cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
        cb.update_key = ngtcp2_crypto_update_key_cb;
        cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
        cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
        cb.get_path_challenge_data2 = ngtcp2_crypto_get_path_challenge_data2_cb;
        cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
        cb.rand = rand_cb;
        cb.get_new_connection_id = &Impl::cb_get_new_cid;
        cb.remove_connection_id = &Impl::cb_remove_cid;
        cb.handshake_completed = &Impl::cb_handshake_completed;
        cb.handshake_confirmed = &Impl::cb_handshake_confirmed;
        cb.tls_early_data_rejected = &Impl::cb_tls_early_data_rejected;
        cb.stream_open = &Impl::cb_stream_open;
        cb.recv_stream_data = &Impl::cb_recv_stream_data;
        cb.acked_stream_data_offset = &Impl::cb_acked_stream_data_offset;
        cb.extend_max_stream_data = &Impl::cb_extend_max_stream_data;
        cb.stream_reset = &Impl::cb_stream_reset;
        cb.recv_stop_sending = &Impl::cb_recv_stop_sending;
        cb.stream_close2 = &Impl::cb_stream_close2;
        cb.recv_datagram = &Impl::cb_recv_datagram;
        cb.path_validation = &Impl::cb_path_validation;
    }

    void populate_settings_and_params(ngtcp2_settings& settings,
                                      ngtcp2_transport_params& params,
                                      uint64_t now_ns) const {
        ngtcp2_settings_default(&settings);
        settings.initial_ts = now_ns;
        settings.initial_rtt =
            static_cast<ngtcp2_duration>(config.initial_rtt.count()) * NGTCP2_MILLISECONDS;
        settings.max_tx_udp_payload_size = config.max_udp_payload_size;

        ngtcp2_transport_params_default(&params);
        params.initial_max_data = config.initial_max_data;
        params.initial_max_stream_data_bidi_local = config.initial_max_stream_data;
        params.initial_max_stream_data_bidi_remote = config.initial_max_stream_data;
        params.initial_max_stream_data_uni = config.initial_max_stream_data;
        params.initial_max_streams_bidi = config.max_concurrent_bidi_streams;
        params.initial_max_streams_uni = config.max_concurrent_uni_streams;
        params.max_idle_timeout =
            static_cast<ngtcp2_duration>(config.max_idle_timeout.count()) * NGTCP2_MILLISECONDS;
        params.max_udp_payload_size = config.max_udp_payload_size;
        params.max_datagram_frame_size = config.max_datagram_frame_size;
        params.active_connection_id_limit = config.active_connection_id_limit;
        params.disable_active_migration = config.disable_active_migration ? 1 : 0;
    }

    ngtcp2_path current_path() {
        ngtcp2_path path{};
        path.local.addr = reinterpret_cast<ngtcp2_sockaddr*>(&local_sa);
        path.local.addrlen = local_salen;
        path.remote.addr = reinterpret_cast<ngtcp2_sockaddr*>(&remote_sa);
        path.remote.addrlen = remote_salen;
        return path;
    }
};

QuicConnection::QuicConnection(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
QuicConnection::~QuicConnection() = default;

Result<std::unique_ptr<QuicConnection>, Error> QuicConnection::create_client(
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
    CidCallbacks cid_cbs) {
    if (remote_id.is_small_order()) {
        return make_err(Error("Refusing to connect to small-order Ed25519 EndpointId"));
    }
    auto alpn_wire = TlsContext::encode_alpn_wire(alpns);
    if (!alpn_wire) {
        return make_err(alpn_wire.error());
    }

    auto impl = std::make_unique<Impl>();
    impl->stable_id = stable_id;
    impl->side = ConnectionSide::Client;
    impl->state = ConnectionState::Connecting;
    impl->tls_ctx = &tls_ctx;
    impl->config = config;
    impl->stateless_reset_secret = stateless_reset_secret;
    impl->cid_cbs = std::move(cid_cbs);
    impl->local_addr = local_addr;
    impl->remote_addr = remote_addr;
    impl->last_now_ns = now_ns;
    socket_addr_to_sockaddr(local_addr, impl->local_sa, impl->local_salen);
    socket_addr_to_sockaddr(remote_addr, impl->remote_sa, impl->remote_salen);
    ngtcp2_ccerr_default(&impl->pending_ccerr);

    impl->verify_state.expected_peer = remote_id;

    impl->ssl.reset(SSL_new(tls_ctx.raw_client_ctx()));
    if (!impl->ssl) {
        return make_err(Error("Client SSL_new failed: " + last_openssl_error()));
    }
    if (ngtcp2_crypto_ossl_configure_client_session(impl->ssl.get()) != 0) {
        return make_err(Error("ngtcp2_crypto_ossl_configure_client_session failed"));
    }
    const std::string kex_groups(key_exchange_groups_list(config.key_exchange_groups));
    if (SSL_set1_groups_list(impl->ssl.get(), kex_groups.c_str()) != 1) {
        return make_err(Error("SSL_set1_groups_list(" + kex_groups + ") failed: " +
                              last_openssl_error()));
    }
    SSL_set_connect_state(impl->ssl.get());

    // Set ALPN; intentionally DO NOT set SNI on the wire (iroh disables wire SNI).
    if (SSL_set_alpn_protos(impl->ssl.get(),
                            alpn_wire.value().data(),
                            static_cast<unsigned int>(alpn_wire.value().size())) != 0) {
        return make_err(Error("SSL_set_alpn_protos failed"));
    }

    // Attach per-connection verification & ticket handlers via SSL ex_data.
    if (SSL_set_ex_data(impl->ssl.get(),
                        TlsContext::peer_verify_ex_data_index(),
                        &impl->verify_state) != 1) {
        return make_err(Error("SSL_set_ex_data(peer_verify) failed: " + last_openssl_error()));
    }
    Impl* raw_impl = impl.get();
    impl->client_ticket_cb = [raw_impl](SSL* s, SSL_SESSION* sess) {
        raw_impl->handle_new_session_ticket(s, sess);
    };
    if (SSL_set_ex_data(impl->ssl.get(),
                        TlsContext::ticket_handler_ex_data_index(),
                        &impl->client_ticket_cb) != 1) {
        return make_err(Error("SSL_set_ex_data(ticket_handler) failed: " + last_openssl_error()));
    }
    if (SSL_set_ex_data(impl->ssl.get(),
                        TlsContext::quic_version_ex_data_index(),
                        reinterpret_cast<void*>(static_cast<uintptr_t>(NGTCP2_PROTO_VER_V1))) !=
        1) {
        return make_err(Error("SSL_set_ex_data(quic_version) failed: " + last_openssl_error()));
    }

    // Check SessionTicketStore for a cached 0-RTT ticket in this peer's local bucket.
    std::optional<CachedSessionTicket> cached_ticket;
    if (allow_0rtt && config.enable_0rtt && tls_ctx.is_0rtt_enabled()) {
        cached_ticket = tls_ctx.session_ticket_store().take(remote_id, alpns);
        if (cached_ticket.has_value() && cached_ticket->session != nullptr) {
            if (SSL_set_session(impl->ssl.get(), cached_ticket->session.get()) == 1 &&
                SSL_SESSION_get_max_early_data(cached_ticket->session.get()) > 0) {
                if (SSL_set_quic_tls_early_data_enabled(impl->ssl.get(), 1) != 1) {
                    return make_err(Error("SSL_set_quic_tls_early_data_enabled(1) failed: " +
                                          last_openssl_error()));
                }
                impl->early_data_attempted = true;
                impl->client_used_cached_ticket = true;
            } else {
                cached_ticket.reset();
            }
        }
    }

    ngtcp2_crypto_ossl_ctx* raw_ossl_ctx = nullptr;
    if (ngtcp2_crypto_ossl_ctx_new(&raw_ossl_ctx, impl->ssl.get()) != 0) {
        return make_err(Error("ngtcp2_crypto_ossl_ctx_new failed"));
    }
    impl->ossl_ctx.reset(raw_ossl_ctx);

    impl->conn_ref.get_conn = &Impl::get_conn_cb;
    impl->conn_ref.user_data = impl.get();
    if (SSL_set_app_data(impl->ssl.get(), &impl->conn_ref) != 1) {
        return make_err(Error("SSL_set_app_data failed: " + last_openssl_error()));
    }

    ngtcp2_callbacks cb{};
    impl->populate_common_callbacks(cb);
    cb.client_initial = ngtcp2_crypto_client_initial_cb;
    cb.recv_retry = ngtcp2_crypto_recv_retry_cb;

    ngtcp2_settings settings{};
    ngtcp2_transport_params params{};
    impl->populate_settings_and_params(settings, params, now_ns);

    ngtcp2_cid dcid{};
    dcid.datalen = kLocalCidLen;
    if (RAND_bytes(dcid.data, static_cast<int>(dcid.datalen)) != 1) {
        return make_err(Error("CSPRNG RAND_bytes failed generating client QUIC DCID"));
    }

    ngtcp2_cid scid{};
    scid.datalen = kLocalCidLen;
    if (RAND_bytes(scid.data, static_cast<int>(scid.datalen)) != 1) {
        return make_err(Error("CSPRNG RAND_bytes failed generating client QUIC SCID"));
    }

    ngtcp2_path path = impl->current_path();
    ngtcp2_conn* raw_conn = nullptr;
    int rv = ngtcp2_conn_client_new(&raw_conn,
                                    &dcid,
                                    &scid,
                                    &path,
                                    NGTCP2_PROTO_VER_V1,
                                    &cb,
                                    &settings,
                                    &params,
                                    nullptr,
                                    impl.get());
    if (rv != 0) {
        return make_err(Error(std::string("ngtcp2_conn_client_new failed: ") +
                              ngtcp2_strerror(rv)));
    }
    impl->conn.reset(raw_conn);
    ngtcp2_conn_set_tls_native_handle(impl->conn.get(), impl->ossl_ctx.get());

    if (config.keep_alive_interval.count() > 0) {
        ngtcp2_conn_set_keep_alive_timeout(
            impl->conn.get(),
            static_cast<ngtcp2_duration>(config.keep_alive_interval.count()) *
                NGTCP2_MILLISECONDS);
    }

    // Apply cached 0-RTT transport parameters immediately so the caller can open 0-RTT streams
    // before the first poll_transmit() call.
    if (impl->early_data_attempted && cached_ticket.has_value() &&
        !cached_ticket->quic_0rtt_transport_params.empty()) {
        int tprv = ngtcp2_conn_decode_and_set_0rtt_transport_params(
            impl->conn.get(),
            cached_ticket->quic_0rtt_transport_params.data(),
            cached_ticket->quic_0rtt_transport_params.size());
        if (tprv == 0) {
            impl->state = ConnectionState::ZeroRtt;
        } else {
            impl->early_data_attempted = false;
            if (SSL_set_quic_tls_early_data_enabled(impl->ssl.get(), 0) != 1) {
                return make_err(Error("SSL_set_quic_tls_early_data_enabled(0) failed: " +
                                      last_openssl_error()));
            }
        }
    }

    impl->register_cid(scid.data, scid.datalen);
    impl->ensure_path_open(remote_addr, local_addr, true, false);

    return std::unique_ptr<QuicConnection>(new QuicConnection(std::move(impl)));
}

Result<std::unique_ptr<QuicConnection>, Error> QuicConnection::create_server(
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
    CidCallbacks cid_cbs) {
    auto impl = std::make_unique<Impl>();
    impl->stable_id = stable_id;
    impl->side = ConnectionSide::Server;
    impl->state = accept_0rtt ? ConnectionState::ZeroRtt : ConnectionState::Connecting;
    impl->tls_ctx = &tls_ctx;
    impl->config = config;
    impl->stateless_reset_secret = stateless_reset_secret;
    impl->cid_cbs = std::move(cid_cbs);
    impl->local_addr = local_addr;
    impl->remote_addr = remote_addr;
    impl->quic_version = quic_version;
    impl->last_now_ns = now_ns;
    socket_addr_to_sockaddr(local_addr, impl->local_sa, impl->local_salen);
    socket_addr_to_sockaddr(remote_addr, impl->remote_sa, impl->remote_salen);
    ngtcp2_ccerr_default(&impl->pending_ccerr);

    impl->verify_state.expected_peer = std::nullopt;

    impl->ssl.reset(SSL_new(tls_ctx.raw_server_ctx()));
    if (!impl->ssl) {
        return make_err(Error("Server SSL_new failed: " + last_openssl_error()));
    }
    if (ngtcp2_crypto_ossl_configure_server_session(impl->ssl.get()) != 0) {
        return make_err(Error("ngtcp2_crypto_ossl_configure_server_session failed"));
    }
    SSL_set_accept_state(impl->ssl.get());
    const bool server_can_issue_0rtt_tickets = config.enable_0rtt && tls_ctx.is_0rtt_enabled();
    const int server_0rtt_enabled = (accept_0rtt && server_can_issue_0rtt_tickets) ? 1 : 0;
    if (SSL_set_quic_tls_early_data_enabled(impl->ssl.get(), server_0rtt_enabled) != 1) {
        return make_err(Error("SSL_set_quic_tls_early_data_enabled failed: " +
                              last_openssl_error()));
    }
    if (!server_0rtt_enabled && server_can_issue_0rtt_tickets) {
        // Keep `early_data_state == SSL_EARLY_DATA_NONE` so incoming 0-RTT is rejected on this
        // connection (`IncomingAction::Accept`), while restoring `max_early_data = UINT32_MAX`
        // so post-handshake NewSessionTickets remain usable for future `AcceptZeroRtt` handshakes.
        if (SSL_set_max_early_data(impl->ssl.get(), UINT32_MAX) != 1) {
            return make_err(Error("SSL_set_max_early_data failed: " + last_openssl_error()));
        }
    }

    if (SSL_set_ex_data(impl->ssl.get(),
                        TlsContext::peer_verify_ex_data_index(),
                        &impl->verify_state) != 1) {
        return make_err(Error("SSL_set_ex_data(peer_verify) failed: " + last_openssl_error()));
    }
    if (SSL_set_ex_data(impl->ssl.get(),
                        TlsContext::quic_version_ex_data_index(),
                        reinterpret_cast<void*>(static_cast<uintptr_t>(quic_version))) != 1) {
        return make_err(Error("SSL_set_ex_data(quic_version) failed: " + last_openssl_error()));
    }

    ngtcp2_crypto_ossl_ctx* raw_ossl_ctx = nullptr;
    if (ngtcp2_crypto_ossl_ctx_new(&raw_ossl_ctx, impl->ssl.get()) != 0) {
        return make_err(Error("ngtcp2_crypto_ossl_ctx_new failed"));
    }
    impl->ossl_ctx.reset(raw_ossl_ctx);

    impl->conn_ref.get_conn = &Impl::get_conn_cb;
    impl->conn_ref.user_data = impl.get();
    if (SSL_set_app_data(impl->ssl.get(), &impl->conn_ref) != 1) {
        return make_err(Error("SSL_set_app_data failed: " + last_openssl_error()));
    }

    ngtcp2_callbacks cb{};
    impl->populate_common_callbacks(cb);
    cb.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;

    ngtcp2_settings settings{};
    ngtcp2_transport_params params{};
    impl->populate_settings_and_params(settings, params, now_ns);

    ngtcp2_cid c_dcid{};
    ngtcp2_cid_init(&c_dcid, client_dcid.data(), client_dcid.size());
    ngtcp2_cid c_scid{};
    ngtcp2_cid_init(&c_scid, client_scid.data(), client_scid.size());

    if (retry_odcid.has_value()) {
        ngtcp2_cid_init(&params.original_dcid, retry_odcid->data(), retry_odcid->size());
        params.retry_scid = c_dcid;
        params.retry_scid_present = 1;
    } else {
        params.original_dcid = c_dcid;
    }
    params.original_dcid_present = 1;

    ngtcp2_cid scid{};
    scid.datalen = kLocalCidLen;
    if (RAND_bytes(scid.data, static_cast<int>(scid.datalen)) != 1) {
        return make_err(Error("CSPRNG RAND_bytes failed generating server QUIC SCID"));
    }

    compute_stateless_reset_token(params.stateless_reset_token, stateless_reset_secret, &scid);
    params.stateless_reset_token_present = 1;

    ngtcp2_path path = impl->current_path();
    ngtcp2_conn* raw_conn = nullptr;
    int rv = ngtcp2_conn_server_new(&raw_conn,
                                    &c_scid,
                                    &scid,
                                    &path,
                                    quic_version,
                                    &cb,
                                    &settings,
                                    &params,
                                    nullptr,
                                    impl.get());
    if (rv != 0) {
        return make_err(Error(std::string("ngtcp2_conn_server_new failed: ") +
                              ngtcp2_strerror(rv)));
    }
    impl->conn.reset(raw_conn);
    ngtcp2_conn_set_tls_native_handle(impl->conn.get(), impl->ossl_ctx.get());

    if (config.keep_alive_interval.count() > 0) {
        ngtcp2_conn_set_keep_alive_timeout(
            impl->conn.get(),
            static_cast<ngtcp2_duration>(config.keep_alive_interval.count()) *
                NGTCP2_MILLISECONDS);
    }

    // Register BOTH server's chosen SCID and client's Initial DCID so retransmitted Initials
    // and separate 0-RTT packets addressed to client_dcid route to this connection.
    impl->register_cid(scid.data, scid.datalen);
    if (c_dcid.datalen != scid.datalen ||
        std::memcmp(c_dcid.data, scid.data, scid.datalen) != 0) {
        impl->register_cid(c_dcid.data, c_dcid.datalen);
    }
    impl->ensure_path_open(remote_addr, local_addr, true, retry_odcid.has_value());

    return std::unique_ptr<QuicConnection>(new QuicConnection(std::move(impl)));
}

// --- Packet I/O & Timers ---

bool QuicConnection::handle_packet(const base::SocketAddr& remote_addr,
                                   std::span<const uint8_t> packet_bytes,
                                   uint64_t now_ns,
                                   EcnCodepoint ecn) {
    if (!impl_->conn || impl_->state == ConnectionState::Closed || impl_->in_ngtcp2_io) {
        return false;
    }
    Impl::ScopedDispatchGuard dispatch_guard(*impl_);
    impl_->last_now_ns = now_ns;

    sockaddr_storage pkt_local_sa{};
    ngtcp2_socklen pkt_local_salen = 0;
    base::SocketAddr pkt_local_addr = impl_->local_addr;
    if (impl_->pending_probe_path.has_value() && impl_->pending_probe_path->first == remote_addr) {
        pkt_local_addr = impl_->pending_probe_path->second;
        socket_addr_to_sockaddr(pkt_local_addr, pkt_local_sa, pkt_local_salen);
    } else {
        pkt_local_sa = impl_->local_sa;
        pkt_local_salen = impl_->local_salen;
    }

    sockaddr_storage pkt_remote_sa{};
    ngtcp2_socklen pkt_remote_salen = 0;
    socket_addr_to_sockaddr(remote_addr, pkt_remote_sa, pkt_remote_salen);

    ngtcp2_path path{};
    path.local.addr = reinterpret_cast<ngtcp2_sockaddr*>(&pkt_local_sa);
    path.local.addrlen = pkt_local_salen;
    path.remote.addr = reinterpret_cast<ngtcp2_sockaddr*>(&pkt_remote_sa);
    path.remote.addrlen = pkt_remote_salen;

    ngtcp2_pkt_info pi{};
    pi.ecn = ecn_to_ngtcp2(ecn);

    ngtcp2_conn_info ci_before{};
    ngtcp2_conn_get_conn_info2(impl_->conn.get(), &ci_before);

    int rv = 0;
    {
        Impl::ScopedNgtcp2IoGuard io_guard(*impl_);
        rv = ngtcp2_conn_read_pkt(
            impl_->conn.get(), &path, &pi, packet_bytes.data(), packet_bytes.size(), now_ns);
    }

    ngtcp2_conn_info ci_after{};
    ngtcp2_conn_get_conn_info2(impl_->conn.get(), &ci_after);
    const bool authenticated =
        (ci_after.pkt_recv > ci_before.pkt_recv) &&
        (rv == 0 || rv == NGTCP2_ERR_DRAINING || rv == NGTCP2_ERR_CLOSING);

    // Refresh live negotiated metadata and enforce QUIC-1 server 0-RTT PSK invariant:
    // Once OpenSSL finishes parsing ClientHello, if PSK session resumption was NOT accepted
    // (`SSL_session_reused(ssl) != 1`), clear `ticket_peer` and demote `ZeroRtt` -> `Connecting`.
    bool client_hello_processed = false;
    if (impl_->ssl) {
        const OSSL_HANDSHAKE_STATE hst = SSL_get_state(impl_->ssl.get());
        client_hello_processed =
            (hst != TLS_ST_BEFORE && hst != TLS_ST_SR_CLNT_HELLO);
        if (impl_->state == ConnectionState::ZeroRtt ||
            impl_->state == ConnectionState::Established ||
            (impl_->side == ConnectionSide::Server && client_hello_processed)) {
            impl_->update_negotiated_tls_metadata();
        }
        if (impl_->side == ConnectionSide::Server && client_hello_processed &&
            !impl_->session_resumed && !impl_->handshake_completed) {
            impl_->verify_state.ticket_peer.reset();
            if (impl_->state == ConnectionState::ZeroRtt) {
                impl_->state = ConnectionState::Connecting;
            }
        }
    }

    // Track passive peer address changes ONLY after at least one packet in this datagram
    // passed AEAD decryption (`pkt_recv` increased, excluding discarded packets) on an
    // authenticated connection.
    if (rv == 0 && ci_after.pkt_recv > ci_before.pkt_recv &&
        (impl_->handshake_completed || impl_->session_resumed) &&
        remote_addr != impl_->remote_addr &&
        !(impl_->pending_probe_path.has_value() &&
          impl_->pending_probe_path->first == remote_addr)) {
        impl_->ensure_path_open(remote_addr, pkt_local_addr, false, false);
    }

    if (rv == 0) {
        if (ngtcp2_conn_in_draining_period2(impl_->conn.get())) {
            impl_->populate_close_reason_from_ccerr(ngtcp2_conn_get_ccerr2(impl_->conn.get()));
            impl_->enter_closed_or_draining(
                ConnectionState::Draining, impl_->close_reason, now_ns);
            return authenticated;
        }
        if (impl_->side == ConnectionSide::Server && client_hello_processed &&
            !impl_->zero_rtt_ready_notified &&
            impl_->state == ConnectionState::ZeroRtt &&
            impl_->session_resumed &&
            impl_->verify_state.ticket_peer.has_value() &&
            !impl_->handshake_completed) {
            impl_->zero_rtt_ready_notified = true;
            if (auto cb = impl_->on_0rtt_ready) {
                cb();
            }
        }
        return authenticated;
    }

    if (rv == NGTCP2_ERR_DRAINING) {
        impl_->populate_close_reason_from_ccerr(ngtcp2_conn_get_ccerr2(impl_->conn.get()));
        impl_->enter_closed_or_draining(ConnectionState::Draining, impl_->close_reason, now_ns);
        return authenticated;
    }

    if (rv == NGTCP2_ERR_CLOSING) {
        if (impl_->state != ConnectionState::Closing && impl_->state != ConnectionState::Closed) {
            impl_->populate_close_reason_from_ccerr(ngtcp2_conn_get_ccerr2(impl_->conn.get()));
            impl_->enter_closed_or_draining(ConnectionState::Closing, impl_->close_reason, now_ns);
        }
        return authenticated;
    }

    if (rv == NGTCP2_ERR_DROP_CONN) {
        CloseReason cr;
        cr.kind = impl_->handshake_completed ? CloseKind::Transport : CloseKind::HandshakeFailed;
        cr.reason = ngtcp2_strerror(rv);
        impl_->enter_closed_or_draining(ConnectionState::Closed, cr, now_ns);
        return false;
    }

    // Fatal protocol or TLS/RPK error: schedule CONNECTION_CLOSE so peer learns immediately.
    uint8_t alert = ngtcp2_conn_get_tls_alert2(impl_->conn.get());
    CloseReason cr;
    cr.is_local = true;
    cr.tls_alert = alert;
    cr.kind = impl_->handshake_completed ? CloseKind::Transport : CloseKind::HandshakeFailed;
    if (alert != 0) {
        ngtcp2_ccerr_set_tls_alert(&impl_->pending_ccerr, alert, nullptr, 0);
        cr.error_code = 0x100ULL + alert;
        cr.reason = !impl_->verify_state.reject_reason.empty()
                        ? impl_->verify_state.reject_reason
                        : (std::string("TLS alert ") + std::to_string(alert));
    } else {
        ngtcp2_ccerr_set_liberr(&impl_->pending_ccerr, rv, nullptr, 0);
        cr.error_code = ngtcp2_err_infer_quic_transport_error_code(rv);
        cr.reason = !impl_->verify_state.reject_reason.empty()
                        ? impl_->verify_state.reject_reason
                        : ngtcp2_strerror(rv);
    }
    impl_->pending_close = true;
    impl_->enter_closed_or_draining(ConnectionState::Closing, cr, now_ns);
    return false;
}

void QuicConnection::poll_transmit(uint64_t now_ns, std::vector<OutgoingPacket>& out_packets) {
    if (!impl_->conn || impl_->state == ConnectionState::Closed ||
        impl_->state == ConnectionState::Draining || impl_->in_ngtcp2_io) {
        return;
    }
    Impl::ScopedDispatchGuard dispatch_guard(*impl_);
    Impl::ScopedNgtcp2IoGuard io_guard(*impl_);
    impl_->last_now_ns = now_ns;

    const size_t max_pkt_len = std::max<size_t>(impl_->config.max_udp_payload_size, 1280);
    std::vector<uint8_t> buf(max_pkt_len);
    ngtcp2_path_storage ps{};
    ngtcp2_pkt_info pi{};

    // Handle pending CONNECTION_CLOSE / APPLICATION_CLOSE first.
    if (impl_->pending_close && !impl_->close_pkt_sent) {
        ngtcp2_path_storage_zero(&ps);
        std::memset(&pi, 0, sizeof(pi));
        ngtcp2_ssize nwrite = ngtcp2_conn_write_connection_close(
            impl_->conn.get(), &ps.path, &pi, buf.data(), buf.size(), &impl_->pending_ccerr,
            now_ns);
        if (nwrite > 0) {
            impl_->close_pkt_sent = true;
            OutgoingPacket pkt;
            pkt.remote_mapped_addr =
                sockaddr_to_socket_addr(ps.path.remote.addr, ps.path.remote.addrlen);
            pkt.bytes.assign(buf.data(), buf.data() + nwrite);
            pkt.ecn = ecn_from_ngtcp2(pi.ecn);
            out_packets.push_back(std::move(pkt));
        } else if (nwrite < 0 && ngtcp2_err_is_fatal(static_cast<int>(nwrite))) {
            impl_->close_pkt_sent = true;
            impl_->enter_closed_or_draining(ConnectionState::Closed, impl_->close_reason, now_ns);
        }
        return;
    }

    if (impl_->state == ConnectionState::Closing) {
        return;
    }

    bool wrote_any = false;
    // Cap per-poll packets to prevent unbounded bursts while keeping throughput high.
    constexpr int kMaxPacketsPerPoll = 128;

    for (int iter = 0; iter < kMaxPacketsPerPoll; ++iter) {
        ngtcp2_path_storage_zero(&ps);
        std::memset(&pi, 0, sizeof(pi));

        // 1. On a client's very first transmit, drive client_initial first so TLS ClientHello
        //    (and 0-RTT TX keys, if resuming) are installed before sending 0-RTT streams.
        if (impl_->side == ConnectionSide::Client && !impl_->initial_tx_done) {
            ngtcp2_ssize wdatalen = 0;
            ngtcp2_ssize nwrite = ngtcp2_conn_writev_stream(
                impl_->conn.get(), &ps.path, &pi, buf.data(), buf.size(), &wdatalen,
                NGTCP2_WRITE_STREAM_FLAG_NONE, -1, nullptr, 0, now_ns);
            impl_->initial_tx_done = true;
            if (nwrite < 0) {
                if (nwrite == NGTCP2_ERR_WRITE_MORE) {
                    continue;
                }
                CloseReason cr;
                cr.is_local = true;
                cr.kind = CloseKind::HandshakeFailed;
                cr.error_code = ngtcp2_err_infer_quic_transport_error_code(
                    static_cast<int>(nwrite));
                cr.reason = ngtcp2_strerror(static_cast<int>(nwrite));
                ngtcp2_ccerr_set_liberr(&impl_->pending_ccerr, static_cast<int>(nwrite), nullptr, 0);
                impl_->pending_close = true;
                impl_->enter_closed_or_draining(ConnectionState::Closing, cr, now_ns);
                break;
            }
            if (nwrite > 0) {
                wrote_any = true;
                OutgoingPacket pkt;
                pkt.remote_mapped_addr =
                    sockaddr_to_socket_addr(ps.path.remote.addr, ps.path.remote.addrlen);
                pkt.bytes.assign(buf.data(), buf.data() + nwrite);
                pkt.ecn = ecn_from_ngtcp2(pi.ecn);
                out_packets.push_back(std::move(pkt));
                continue;
            }
        }

        // 2. Send queued RFC 9221 QUIC datagrams once 1-RTT or 0-RTT keys are available.
        if ((impl_->handshake_completed || impl_->state == ConnectionState::ZeroRtt) &&
            !impl_->tx_datagrams.empty()) {
            const auto& dgram = impl_->tx_datagrams.front();
            ngtcp2_vec dvec{const_cast<uint8_t*>(dgram.data()), dgram.size()};
            int accepted = 0;
            ngtcp2_ssize nwrite = ngtcp2_conn_writev_datagram(
                impl_->conn.get(), &ps.path, &pi, buf.data(), buf.size(), &accepted,
                NGTCP2_WRITE_DATAGRAM_FLAG_NONE, impl_->next_dgram_id++, &dvec, 1, now_ns);
            if (nwrite < 0) {
                if (nwrite == NGTCP2_ERR_WRITE_MORE) {
                    if (accepted) {
                        impl_->tx_datagram_bytes -= impl_->tx_datagrams.front().size();
                        impl_->tx_datagrams.pop_front();
                        ++impl_->datagrams_sent;
                    }
                    continue;
                }
                const int err = static_cast<int>(nwrite);
                if (!ngtcp2_err_is_fatal(err)) {
                    // Drop oversized/unsendable datagram instead of killing the connection.
                    impl_->tx_datagram_bytes -= impl_->tx_datagrams.front().size();
                    impl_->tx_datagrams.pop_front();
                    continue;
                }
                CloseReason cr;
                cr.is_local = true;
                cr.kind = impl_->handshake_completed ? CloseKind::Transport : CloseKind::HandshakeFailed;
                cr.error_code = ngtcp2_err_infer_quic_transport_error_code(err);
                cr.reason = ngtcp2_strerror(err);
                if (err == NGTCP2_ERR_PKT_NUM_EXHAUSTED) {
                    impl_->enter_closed_or_draining(ConnectionState::Closed, cr, now_ns);
                } else {
                    ngtcp2_ccerr_set_liberr(&impl_->pending_ccerr, err, nullptr, 0);
                    impl_->pending_close = true;
                    impl_->enter_closed_or_draining(ConnectionState::Closing, cr, now_ns);
                }
                break;
            }
            if (accepted) {
                impl_->tx_datagram_bytes -= impl_->tx_datagrams.front().size();
                impl_->tx_datagrams.pop_front();
                ++impl_->datagrams_sent;
            }
            if (nwrite > 0) {
                wrote_any = true;
                OutgoingPacket pkt;
                pkt.remote_mapped_addr =
                    sockaddr_to_socket_addr(ps.path.remote.addr, ps.path.remote.addrlen);
                pkt.bytes.assign(buf.data(), buf.data() + nwrite);
                pkt.ecn = ecn_from_ngtcp2(pi.ecn);
                out_packets.push_back(std::move(pkt));
                continue;
            }
        }

        // 3. Round-robin over streams with unsent TX data or pending FIN.
        bool sent_stream_pkt = false;
        if ((impl_->handshake_completed || impl_->state == ConnectionState::ZeroRtt) &&
            !impl_->tx_ready_streams.empty()) {
            std::vector<StreamId> ready_streams;
            ready_streams.reserve(impl_->tx_ready_streams.size());
            for (auto tit = impl_->tx_ready_streams.begin();
                 tit != impl_->tx_ready_streams.end();) {
                auto sit = impl_->streams.find(*tit);
                if (sit != impl_->streams.end() && sit->second.has_unsent_tx()) {
                    ready_streams.push_back(*tit);
                    ++tit;
                } else {
                    tit = impl_->tx_ready_streams.erase(tit);
                }
            }

            if (!ready_streams.empty()) {
                // Rotate so we start right after `rr_last_stream_id` for fairness.
                auto start_it = std::upper_bound(
                    ready_streams.begin(), ready_streams.end(), impl_->rr_last_stream_id);
                std::rotate(ready_streams.begin(), start_it, ready_streams.end());

                bool congestion_blocked = false;
                for (StreamId sid : ready_streams) {
                    auto& st = impl_->streams.at(sid);
                    // Build vector of unsent slices from stable SendChunk buffers.
                    std::array<ngtcp2_vec, 16> vecs{};
                    size_t veccnt = 0;
                    size_t total_vec_len = 0;
                    for (auto& chunk : st.tx_chunks) {
                        if (chunk.sent_len < chunk.data.size()) {
                            vecs[veccnt].base = chunk.data.data() + chunk.sent_len;
                            vecs[veccnt].len = chunk.data.size() - chunk.sent_len;
                            total_vec_len += vecs[veccnt].len;
                            ++veccnt;
                            if (veccnt == vecs.size()) {
                                break;
                            }
                        }
                    }

                    const bool all_remaining_in_vecs =
                        (st.sent_offset + total_vec_len == st.write_offset);
                    uint32_t sflags = NGTCP2_WRITE_STREAM_FLAG_NONE;
                    if (st.fin_requested && !st.fin_sent && all_remaining_in_vecs) {
                        sflags |= NGTCP2_WRITE_STREAM_FLAG_FIN;
                    }

                    ngtcp2_path_storage_zero(&ps);
                    std::memset(&pi, 0, sizeof(pi));
                    ngtcp2_ssize wdatalen = -1;
                    ngtcp2_ssize nwrite = ngtcp2_conn_writev_stream(
                        impl_->conn.get(), &ps.path, &pi, buf.data(), buf.size(), &wdatalen,
                        sflags, sid, veccnt > 0 ? vecs.data() : nullptr, veccnt, now_ns);

                    if (nwrite == NGTCP2_ERR_STREAM_DATA_BLOCKED) {
                        // This stream is flow-control blocked; try the next stream.
                        continue;
                    }
                    if (nwrite == NGTCP2_ERR_STREAM_SHUT_WR ||
                        nwrite == NGTCP2_ERR_STREAM_NOT_FOUND) {
                        st.fin_sent = true;
                        impl_->sync_tx_ready(st);
                        continue;
                    }
                    if (nwrite < 0 && nwrite != NGTCP2_ERR_WRITE_MORE) {
                        CloseReason cr;
                        cr.is_local = true;
                        cr.kind = CloseKind::Transport;
                        cr.error_code = ngtcp2_err_infer_quic_transport_error_code(
                            static_cast<int>(nwrite));
                        cr.reason = ngtcp2_strerror(static_cast<int>(nwrite));
                        ngtcp2_ccerr_set_liberr(
                            &impl_->pending_ccerr, static_cast<int>(nwrite), nullptr, 0);
                        impl_->pending_close = true;
                        impl_->enter_closed_or_draining(ConnectionState::Closing, cr, now_ns);
                        congestion_blocked = true;
                        break;
                    }

                    if (wdatalen > 0) {
                        size_t remaining = static_cast<size_t>(wdatalen);
                        st.sent_offset += remaining;
                        for (auto& chunk : st.tx_chunks) {
                            size_t avail = chunk.data.size() - chunk.sent_len;
                            if (avail == 0) {
                                continue;
                            }
                            size_t take = std::min(avail, remaining);
                            chunk.sent_len += take;
                            remaining -= take;
                            if (remaining == 0) {
                                break;
                            }
                        }
                    }

                    if ((sflags & NGTCP2_WRITE_STREAM_FLAG_FIN) && wdatalen >= 0 &&
                        static_cast<size_t>(wdatalen) == total_vec_len) {
                        st.fin_sent = true;
                    }
                    impl_->sync_tx_ready(st);

                    if (nwrite > 0) {
                        wrote_any = true;
                        sent_stream_pkt = true;
                        impl_->rr_last_stream_id = sid;
                        OutgoingPacket pkt;
                        pkt.remote_mapped_addr =
                            sockaddr_to_socket_addr(ps.path.remote.addr, ps.path.remote.addrlen);
                        pkt.bytes.assign(buf.data(), buf.data() + nwrite);
                        pkt.ecn = ecn_from_ngtcp2(pi.ecn);
                        out_packets.push_back(std::move(pkt));
                        break;
                    }
                    if (nwrite == 0) {
                        congestion_blocked = true;
                        break;
                    }
                }

                if (sent_stream_pkt) {
                    continue;
                }
                if (congestion_blocked) {
                    break;
                }
            }
        }

        // 4. Write control/handshake/ACK/PING/PATH_CHALLENGE/retransmit packets.
        ngtcp2_path_storage_zero(&ps);
        std::memset(&pi, 0, sizeof(pi));
        ngtcp2_ssize wdatalen = 0;
        ngtcp2_ssize nwrite = ngtcp2_conn_writev_stream(
            impl_->conn.get(), &ps.path, &pi, buf.data(), buf.size(), &wdatalen,
            NGTCP2_WRITE_STREAM_FLAG_NONE, -1, nullptr, 0, now_ns);
        if (nwrite < 0) {
            if (nwrite == NGTCP2_ERR_WRITE_MORE) {
                continue;
            }
            CloseReason cr;
            cr.is_local = true;
            cr.kind = impl_->handshake_completed ? CloseKind::Transport : CloseKind::HandshakeFailed;
            cr.error_code = ngtcp2_err_infer_quic_transport_error_code(static_cast<int>(nwrite));
            cr.reason = ngtcp2_strerror(static_cast<int>(nwrite));
            ngtcp2_ccerr_set_liberr(&impl_->pending_ccerr, static_cast<int>(nwrite), nullptr, 0);
            impl_->pending_close = true;
            impl_->enter_closed_or_draining(ConnectionState::Closing, cr, now_ns);
            break;
        }
        if (nwrite == 0) {
            break;
        }
        wrote_any = true;
        OutgoingPacket pkt;
        pkt.remote_mapped_addr =
            sockaddr_to_socket_addr(ps.path.remote.addr, ps.path.remote.addrlen);
        pkt.bytes.assign(buf.data(), buf.data() + nwrite);
        pkt.ecn = ecn_from_ngtcp2(pi.ecn);
        out_packets.push_back(std::move(pkt));
    }

    if (wrote_any && impl_->conn) {
        ngtcp2_conn_update_pkt_tx_time(impl_->conn.get(), now_ns);
    }

    // If an error occurred mid-loop and triggered pending_close, emit the CONNECTION_CLOSE now.
    if (impl_->pending_close && !impl_->close_pkt_sent && impl_->conn) {
        ngtcp2_path_storage_zero(&ps);
        std::memset(&pi, 0, sizeof(pi));
        ngtcp2_ssize nwrite = ngtcp2_conn_write_connection_close(
            impl_->conn.get(), &ps.path, &pi, buf.data(), buf.size(), &impl_->pending_ccerr,
            now_ns);
        if (nwrite > 0) {
            impl_->close_pkt_sent = true;
            OutgoingPacket pkt;
            pkt.remote_mapped_addr =
                sockaddr_to_socket_addr(ps.path.remote.addr, ps.path.remote.addrlen);
            pkt.bytes.assign(buf.data(), buf.data() + nwrite);
            pkt.ecn = ecn_from_ngtcp2(pi.ecn);
            out_packets.push_back(std::move(pkt));
        } else if (nwrite < 0 && ngtcp2_err_is_fatal(static_cast<int>(nwrite))) {
            impl_->close_pkt_sent = true;
            impl_->enter_closed_or_draining(ConnectionState::Closed, impl_->close_reason, now_ns);
        }
    }
}

uint64_t QuicConnection::next_expiry_ns() const noexcept {
    if (!impl_->conn || impl_->state == ConnectionState::Closed) {
        return std::numeric_limits<uint64_t>::max();
    }
    if (impl_->state == ConnectionState::Closing || impl_->state == ConnectionState::Draining) {
        return impl_->close_drain_expiry_ns;
    }
    return ngtcp2_conn_get_expiry2(impl_->conn.get());
}

void QuicConnection::handle_expiry(uint64_t now_ns) {
    if (!impl_->conn || impl_->state == ConnectionState::Closed || impl_->in_ngtcp2_io) {
        return;
    }
    Impl::ScopedDispatchGuard dispatch_guard(*impl_);
    impl_->last_now_ns = now_ns;

    if (impl_->state == ConnectionState::Closing || impl_->state == ConnectionState::Draining) {
        if (now_ns >= impl_->close_drain_expiry_ns) {
            impl_->enter_closed_or_draining(ConnectionState::Closed, impl_->close_reason, now_ns);
        }
        return;
    }

    int rv = 0;
    {
        Impl::ScopedNgtcp2IoGuard io_guard(*impl_);
        rv = ngtcp2_conn_handle_expiry(impl_->conn.get(), now_ns);
    }
    if (rv == 0) {
        return;
    }
    if (rv == NGTCP2_ERR_IDLE_CLOSE) {
        CloseReason cr;
        cr.kind = CloseKind::IdleTimeout;
        cr.reason = "idle timeout";
        impl_->enter_closed_or_draining(ConnectionState::Closed, cr, now_ns);
        return;
    }

    CloseReason cr;
    cr.is_local = true;
    cr.kind = impl_->handshake_completed ? CloseKind::Transport : CloseKind::HandshakeFailed;
    cr.error_code = ngtcp2_err_infer_quic_transport_error_code(rv);
    cr.reason = ngtcp2_strerror(rv);
    ngtcp2_ccerr_set_liberr(&impl_->pending_ccerr, rv, nullptr, 0);
    impl_->pending_close = true;
    impl_->enter_closed_or_draining(ConnectionState::Closing, cr, now_ns);
}

std::vector<std::vector<uint8_t>> QuicConnection::active_local_cids() const {
    return impl_->local_cids;
}

bool QuicConnection::is_in_dispatch() const noexcept {
    return impl_->dispatch_depth > 0;
}

// --- Identity & Inspection ---

ConnectionId QuicConnection::stable_id() const noexcept { return impl_->stable_id; }
ConnectionSide QuicConnection::side() const noexcept { return impl_->side; }
ConnectionState QuicConnection::state() const noexcept { return impl_->state; }
bool QuicConnection::is_established() const noexcept {
    return impl_->state == ConnectionState::Established;
}
bool QuicConnection::is_handshake_confirmed() const noexcept {
    return impl_->handshake_confirmed;
}
bool QuicConnection::is_closed() const noexcept {
    return impl_->state == ConnectionState::Closed;
}

std::optional<base::EndpointId> QuicConnection::remote_id() const noexcept {
    if (impl_->verify_state.verified_peer.has_value()) {
        return impl_->verify_state.verified_peer;
    }
    if (impl_->side == ConnectionSide::Client) {
        return impl_->verify_state.expected_peer;
    }
    if (impl_->state == ConnectionState::ZeroRtt &&
        impl_->session_resumed &&
        impl_->verify_state.ticket_peer.has_value()) {
        return impl_->verify_state.ticket_peer;
    }
    return std::nullopt;
}

std::vector<uint8_t> QuicConnection::alpn() const {
    if (!impl_->negotiated_alpn.empty()) {
        return impl_->negotiated_alpn;
    }
    if (impl_->ssl) {
        const unsigned char* p = nullptr;
        unsigned int len = 0;
        SSL_get0_alpn_selected(impl_->ssl.get(), &p, &len);
        if (p && len > 0) {
            return std::vector<uint8_t>(p, p + len);
        }
    }
    return {};
}

std::string QuicConnection::negotiated_group() const {
    if (!impl_->negotiated_group.empty()) {
        return impl_->negotiated_group;
    }
    if (impl_->ssl) {
        const char* g = SSL_get0_group_name(impl_->ssl.get());
        if (g) {
            return normalize_group_name(g);
        }
    }
    return {};
}

std::string QuicConnection::tls_version() const {
    if (!impl_->negotiated_tls_version.empty()) {
        return impl_->negotiated_tls_version;
    }
    if (impl_->ssl) {
        const char* v = SSL_get_version(impl_->ssl.get());
        if (v) {
            return std::string(v);
        }
    }
    return {};
}

std::string QuicConnection::cipher_name() const {
    if (!impl_->negotiated_cipher.empty()) {
        return impl_->negotiated_cipher;
    }
    if (impl_->ssl) {
        const char* c = SSL_get_cipher_name(impl_->ssl.get());
        if (c) {
            return std::string(c);
        }
    }
    return {};
}

bool QuicConnection::is_0rtt_attempted() const noexcept { return impl_->early_data_attempted; }
bool QuicConnection::is_0rtt_accepted() const noexcept { return impl_->early_data_accepted; }
bool QuicConnection::is_session_resumed() const noexcept { return impl_->session_resumed; }
bool QuicConnection::sni_absent_on_wire() const noexcept { return impl_->sni_absent; }
int QuicConnection::negotiated_client_cert_type() const noexcept { return impl_->client_cert_type; }
int QuicConnection::negotiated_server_cert_type() const noexcept { return impl_->server_cert_type; }

bool QuicConnection::has_peer_x509_certificate() const noexcept {
    return impl_->ssl && SSL_get0_peer_certificate(impl_->ssl.get()) != nullptr;
}

bool QuicConnection::has_peer_rpk() const noexcept {
    return impl_->ssl && SSL_get0_peer_rpk(impl_->ssl.get()) != nullptr;
}

const CloseReason& QuicConnection::close_reason() const noexcept { return impl_->close_reason; }

uint64_t QuicConnection::rtt_us() const noexcept { return impl_->current_rtt_us(); }

ConnectionStats QuicConnection::stats() const noexcept {
    ConnectionStats out;
    if (impl_->conn) {
        ngtcp2_conn_info ci{};
        ngtcp2_conn_get_conn_info2(impl_->conn.get(), &ci);
        out.latest_rtt_us = ci.latest_rtt / 1000ULL;
        out.min_rtt_us = ci.min_rtt / 1000ULL;
        out.smoothed_rtt_us = ci.smoothed_rtt / 1000ULL;
        out.rttvar_us = ci.rttvar / 1000ULL;
        out.cwnd = ci.cwnd;
        out.bytes_in_flight = ci.bytes_in_flight;
        out.packets_sent = ci.pkt_sent;
        out.bytes_sent = ci.bytes_sent;
        out.packets_recv = ci.pkt_recv;
        out.bytes_recv = ci.bytes_recv;
        out.packets_lost = ci.pkt_lost;
        out.bytes_lost = ci.bytes_lost;
        out.packets_discarded = ci.pkt_discarded;
    }
    out.datagrams_sent = impl_->datagrams_sent;
    out.datagrams_recv = impl_->datagrams_recv;
    return out;
}

Result<std::vector<uint8_t>, Error> QuicConnection::export_keying_material(
    std::string_view label,
    std::span<const uint8_t> context,
    size_t out_len) const {
    if (!impl_->handshake_completed) {
        return make_err(Error("Cannot export keying material before handshake completes"));
    }
    return TlsContext::export_keying_material(impl_->ssl.get(), label, context, out_len);
}

// --- Streams ---

Result<StreamId, StreamError> QuicConnection::open_bi() {
    if (!impl_->conn || impl_->state == ConnectionState::Closing ||
        impl_->state == ConnectionState::Draining || impl_->state == ConnectionState::Closed) {
        return make_err(StreamError{StreamErrorKind::ConnectionClosed, 0, "connection closed"});
    }
    int64_t sid = -1;
    int rv = ngtcp2_conn_open_bidi_stream(impl_->conn.get(), &sid, nullptr);
    if (rv == NGTCP2_ERR_STREAM_ID_BLOCKED) {
        return make_err(
            StreamError{StreamErrorKind::StreamLimitBlocked, 0, "bidi stream limit reached"});
    }
    if (rv != 0) {
        return make_err(StreamError{StreamErrorKind::Internal, 0, ngtcp2_strerror(rv)});
    }
    StreamState st;
    st.id = sid;
    st.is_bidi = true;
    st.is_local = true;
    st.opened_in_0rtt = !impl_->handshake_completed;
    impl_->streams.insert_or_assign(sid, std::move(st));
    return sid;
}

std::optional<StreamId> QuicConnection::accept_bi() {
    while (!impl_->incoming_bidi.empty()) {
        StreamId sid = impl_->incoming_bidi.front();
        impl_->incoming_bidi.pop_front();
        auto it = impl_->streams.find(sid);
        if (it == impl_->streams.end() || it->second.accepted_by_app) {
            continue;
        }
        it->second.accepted_by_app = true;
        return sid;
    }
    return std::nullopt;
}

Result<StreamId, StreamError> QuicConnection::open_uni() {
    if (!impl_->conn || impl_->state == ConnectionState::Closing ||
        impl_->state == ConnectionState::Draining || impl_->state == ConnectionState::Closed) {
        return make_err(StreamError{StreamErrorKind::ConnectionClosed, 0, "connection closed"});
    }
    int64_t sid = -1;
    int rv = ngtcp2_conn_open_uni_stream(impl_->conn.get(), &sid, nullptr);
    if (rv == NGTCP2_ERR_STREAM_ID_BLOCKED) {
        return make_err(
            StreamError{StreamErrorKind::StreamLimitBlocked, 0, "uni stream limit reached"});
    }
    if (rv != 0) {
        return make_err(StreamError{StreamErrorKind::Internal, 0, ngtcp2_strerror(rv)});
    }
    StreamState st;
    st.id = sid;
    st.is_bidi = false;
    st.is_local = true;
    st.opened_in_0rtt = !impl_->handshake_completed;
    impl_->streams.insert_or_assign(sid, std::move(st));
    return sid;
}

std::optional<StreamId> QuicConnection::accept_uni() {
    while (!impl_->incoming_uni.empty()) {
        StreamId sid = impl_->incoming_uni.front();
        impl_->incoming_uni.pop_front();
        auto it = impl_->streams.find(sid);
        if (it == impl_->streams.end() || it->second.accepted_by_app) {
            continue;
        }
        it->second.accepted_by_app = true;
        return sid;
    }
    return std::nullopt;
}

Result<size_t, StreamError> QuicConnection::stream_write(StreamId id,
                                                         std::span<const uint8_t> data) {
    if (!impl_->conn || impl_->state == ConnectionState::Closing ||
        impl_->state == ConnectionState::Draining || impl_->state == ConnectionState::Closed) {
        return make_err(StreamError{StreamErrorKind::ConnectionClosed, 0, "connection closed"});
    }
    auto it = impl_->streams.find(id);
    if (it == impl_->streams.end()) {
        return make_err(StreamError{StreamErrorKind::NotFound, 0, "stream not found"});
    }
    auto& st = it->second;
    if (st.zero_rtt_rejected) {
        return make_err(
            StreamError{StreamErrorKind::ZeroRttRejected, 0, "0-RTT data was rejected by peer"});
    }
    if (!st.is_bidi && !st.is_local) {
        return make_err(
            StreamError{StreamErrorKind::NotWritable, 0, "remote uni stream is read-only"});
    }
    if (st.tx_stopped_by_peer) {
        const uint64_t code = st.tx_stop_error_code;
        st.tx_stop_delivered = true;
        impl_->maybe_finalize_stream(id);
        return make_err(StreamError{StreamErrorKind::StoppedByPeer,
                                    code,
                                    "peer sent STOP_SENDING"});
    }
    if (st.tx_reset) {
        return make_err(
            StreamError{StreamErrorKind::NotWritable, st.tx_error_code, "stream was reset"});
    }
    if (st.fin_requested) {
        return make_err(StreamError{StreamErrorKind::Finished, 0, "stream write side finished"});
    }
    if (data.empty()) {
        return static_cast<size_t>(0);
    }

    const size_t limit = impl_->config.effective_stream_send_buffer_limit();
    const size_t buffered = st.buffered_tx_bytes();
    if (buffered >= limit) {
        st.tx_backpressure_blocked = true;
        return static_cast<size_t>(0);
    }

    const size_t avail = limit - buffered;
    const size_t to_copy = std::min(data.size(), avail);
    if (to_copy < data.size()) {
        st.tx_backpressure_blocked = true;
    }

    // Store in immutable chunks (<= 64 KiB each) so ngtcp2 pointers stay valid until ACKed.
    constexpr size_t kChunkSize = 65536;
    size_t off = 0;
    while (off < to_copy) {
        size_t n = std::min(kChunkSize, to_copy - off);
        SendChunk chunk;
        chunk.base_offset = st.write_offset;
        chunk.data.assign(data.data() + off, data.data() + off + n);
        chunk.sent_len = 0;
        st.tx_chunks.push_back(std::move(chunk));
        st.write_offset += n;
        off += n;
    }
    impl_->sync_tx_ready(st);
    return to_copy;
}

Result<void, StreamError> QuicConnection::stream_finish(StreamId id) {
    if (!impl_->conn || impl_->state == ConnectionState::Closing ||
        impl_->state == ConnectionState::Draining || impl_->state == ConnectionState::Closed) {
        return make_err(StreamError{StreamErrorKind::ConnectionClosed, 0, "connection closed"});
    }
    auto it = impl_->streams.find(id);
    if (it == impl_->streams.end()) {
        return make_err(StreamError{StreamErrorKind::NotFound, 0, "stream not found"});
    }
    auto& st = it->second;
    if (st.zero_rtt_rejected) {
        return make_err(
            StreamError{StreamErrorKind::ZeroRttRejected, 0, "0-RTT data was rejected by peer"});
    }
    if (!st.is_bidi && !st.is_local) {
        return make_err(
            StreamError{StreamErrorKind::NotWritable, 0, "remote uni stream is read-only"});
    }
    if (st.tx_stopped_by_peer) {
        const uint64_t code = st.tx_stop_error_code;
        st.tx_stop_delivered = true;
        impl_->maybe_finalize_stream(id);
        return make_err(StreamError{StreamErrorKind::StoppedByPeer,
                                    code,
                                    "peer sent STOP_SENDING"});
    }
    if (st.tx_reset) {
        return make_err(
            StreamError{StreamErrorKind::NotWritable, st.tx_error_code, "stream was reset"});
    }
    st.fin_requested = true;
    impl_->sync_tx_ready(st);
    return Result<void, StreamError>::ok();
}

Result<void, StreamError> QuicConnection::stream_reset(StreamId id, uint64_t app_error_code) {
    if (!impl_->conn) {
        return make_err(StreamError{StreamErrorKind::ConnectionClosed, 0, "connection closed"});
    }
    if (app_error_code > kMaxQuicVarInt) {
        return make_err(StreamError{StreamErrorKind::Internal, 0,
                                    "app_error_code exceeds QUIC 62-bit varint limit"});
    }
    auto it = impl_->streams.find(id);
    if (it == impl_->streams.end()) {
        return make_err(StreamError{StreamErrorKind::NotFound, 0, "stream not found"});
    }
    auto& st = it->second;
    if (!st.is_bidi && !st.is_local) {
        return make_err(
            StreamError{StreamErrorKind::NotWritable, 0, "remote uni stream cannot be reset"});
    }
    if (!st.zero_rtt_rejected && !st.ngtcp2_closed && !st.tx_reset && !st.tx_stopped_by_peer) {
        int rv = ngtcp2_conn_shutdown_stream_write(impl_->conn.get(), 0, id, app_error_code);
        if (rv != 0 && rv != NGTCP2_ERR_STREAM_NOT_FOUND && rv != NGTCP2_ERR_STREAM_SHUT_WR) {
            return make_err(StreamError{StreamErrorKind::Internal, 0, ngtcp2_strerror(rv)});
        }
        // Re-lookup in case cb_stream_close2 fired synchronously during shutdown.
        it = impl_->streams.find(id);
        if (it == impl_->streams.end()) {
            return Result<void, StreamError>::ok();
        }
    }
    it->second.tx_reset = true;
    it->second.tx_error_code = app_error_code;
    impl_->drop_unsent_tx_tail(it->second);
    impl_->tx_ready_streams.erase(id);
    impl_->maybe_finalize_stream(id);
    return Result<void, StreamError>::ok();
}

Result<StreamReadResult, StreamError> QuicConnection::stream_read(StreamId id, size_t max_bytes) {
    auto it = impl_->streams.find(id);
    if (it == impl_->streams.end()) {
        return make_err(StreamError{StreamErrorKind::NotFound, 0, "stream not found"});
    }
    auto& st = it->second;
    if (st.zero_rtt_rejected) {
        return make_err(
            StreamError{StreamErrorKind::ZeroRttRejected, 0, "0-RTT data was rejected by peer"});
    }
    if (!st.is_bidi && st.is_local) {
        return make_err(
            StreamError{StreamErrorKind::NotReadable, 0, "local uni stream is write-only"});
    }
    if (st.rx_stopped_locally) {
        return make_err(
            StreamError{StreamErrorKind::NotReadable, st.rx_stop_error_code,
                        "stream read side stopped locally"});
    }
    impl_->mark_remote_stream_accepted(st);

    if (st.rx_reset) {
        const uint64_t code = st.rx_reset_error_code;
        st.rx_reset_delivered = true;
        impl_->release_stream_rx_buf(st);
        impl_->maybe_finalize_stream(id);
        return make_err(StreamError{StreamErrorKind::ResetByPeer,
                                    code,
                                    "stream reset by peer"});
    }

    if (!st.rx_buf.empty() && max_bytes > 0) {
        const size_t n = std::min(max_bytes, st.rx_buf.size());
        StreamReadResult res;
        res.data.reserve(n);
        for (size_t i = 0; i < n; ++i) {
            res.data.push_back(st.rx_buf.front());
            st.rx_buf.pop_front();
        }
        if (impl_->conn && !st.ngtcp2_closed) {
            ngtcp2_conn_extend_max_stream_offset(impl_->conn.get(), id, n);
            ngtcp2_conn_extend_max_offset(impl_->conn.get(), n);
        } else if (impl_->conn) {
            ngtcp2_conn_extend_max_offset(impl_->conn.get(), n);
        }
        if (st.rx_fin && st.rx_buf.empty()) {
            res.fin = true;
            st.rx_fin_delivered = true;
            impl_->maybe_finalize_stream(id);
        }
        return res;
    }

    if (st.rx_fin && st.rx_buf.empty()) {
        st.rx_fin_delivered = true;
        impl_->maybe_finalize_stream(id);
        return StreamReadResult{{}, true};
    }

    if (!impl_->conn || impl_->state == ConnectionState::Closing ||
        impl_->state == ConnectionState::Draining || impl_->state == ConnectionState::Closed) {
        return make_err(StreamError{StreamErrorKind::ConnectionClosed,
                                    impl_->close_reason.error_code,
                                    "connection closed before stream finished"});
    }

    return StreamReadResult{{}, false};
}

Result<void, StreamError> QuicConnection::stream_stop_sending(StreamId id,
                                                              uint64_t app_error_code) {
    if (!impl_->conn) {
        return make_err(StreamError{StreamErrorKind::ConnectionClosed, 0, "connection closed"});
    }
    if (app_error_code > kMaxQuicVarInt) {
        return make_err(StreamError{StreamErrorKind::Internal, 0,
                                    "app_error_code exceeds QUIC 62-bit varint limit"});
    }
    auto it = impl_->streams.find(id);
    if (it == impl_->streams.end()) {
        return make_err(StreamError{StreamErrorKind::NotFound, 0, "stream not found"});
    }
    auto& st = it->second;
    if (!st.is_bidi && st.is_local) {
        return make_err(StreamError{
            StreamErrorKind::NotReadable, 0, "local uni stream does not support STOP_SENDING"});
    }
    impl_->mark_remote_stream_accepted(st);
    if (!st.zero_rtt_rejected && !st.ngtcp2_closed) {
        int rv = ngtcp2_conn_shutdown_stream_read(impl_->conn.get(), 0, id, app_error_code);
        if (rv != 0) {
            return make_err(StreamError{StreamErrorKind::Internal, 0, ngtcp2_strerror(rv)});
        }
    }
    impl_->release_stream_rx_buf(st);
    st.rx_stopped_locally = true;
    st.rx_stop_error_code = app_error_code;
    impl_->maybe_finalize_stream(id);
    return Result<void, StreamError>::ok();
}

size_t QuicConnection::stream_buffered_tx(StreamId id) const noexcept {
    auto it = impl_->streams.find(id);
    return it != impl_->streams.end() ? it->second.buffered_tx_bytes() : 0;
}

size_t QuicConnection::stream_readable_bytes(StreamId id) const noexcept {
    auto it = impl_->streams.find(id);
    return it != impl_->streams.end() ? it->second.rx_buf.size() : 0;
}

bool QuicConnection::stream_is_0rtt(StreamId id) const noexcept {
    auto it = impl_->streams.find(id);
    if (it == impl_->streams.end()) {
        return false;
    }
    return it->second.opened_in_0rtt || it->second.rx_saw_0rtt_data;
}

bool QuicConnection::stream_is_bidi(StreamId id) const noexcept {
    return ngtcp2_is_bidi_stream(id) != 0;
}

// --- QUIC Datagrams (RFC 9221) ---

std::optional<size_t> QuicConnection::max_datagram_size() const noexcept {
    if (!impl_->conn || impl_->config.max_datagram_frame_size == 0) {
        return std::nullopt;
    }
    const ngtcp2_transport_params* rp = ngtcp2_conn_get_remote_transport_params2(impl_->conn.get());
    if (!rp || rp->max_datagram_frame_size == 0) {
        return std::nullopt;
    }
    const size_t pkt_max = ngtcp2_conn_get_path_max_tx_udp_payload_size2(impl_->conn.get());
    const ngtcp2_cid* dcid = ngtcp2_conn_get_dcid2(impl_->conn.get());
    const size_t dcid_len = dcid ? dcid->datalen : 20;
    // Short header: 1B flags + dcid + 4B pkt num + 16B AEAD tag.
    size_t overhead = 1 + dcid_len + 4 + 16;
    if (impl_->state == ConnectionState::ZeroRtt && !impl_->handshake_completed) {
        // 0-RTT Long Header adds: 4B version + 2B CID lengths + scid_len + 2B pkt length varint.
        size_t scid_len =
            !impl_->local_cids.empty() ? impl_->local_cids.front().size() : NGTCP2_MAX_CIDLEN;
        const size_t n_scids = ngtcp2_conn_get_scid2(impl_->conn.get(), nullptr);
        if (n_scids > 0 && n_scids <= 16) {
            std::array<ngtcp2_cid, 16> scids{};
            ngtcp2_conn_get_scid2(impl_->conn.get(), scids.data());
            scid_len = scids[0].datalen;
        }
        overhead += 4 + 2 + scid_len + 2;
    }
    if (pkt_max <= overhead) {
        return static_cast<size_t>(0);
    }
    const uint64_t pkt_avail = static_cast<uint64_t>(pkt_max - overhead);
    const uint64_t frame_budget = std::min<uint64_t>(rp->max_datagram_frame_size, pkt_avail);
    const uint64_t payload_max = max_datagram_payload_for_frame_size(frame_budget);
    const uint64_t max_sz = static_cast<uint64_t>(std::numeric_limits<size_t>::max());
    return static_cast<size_t>(std::min<uint64_t>(payload_max, max_sz));
}

Result<void, DatagramError> QuicConnection::send_datagram(std::span<const uint8_t> data) {
    if (!impl_->conn || impl_->state == ConnectionState::Closing ||
        impl_->state == ConnectionState::Draining || impl_->state == ConnectionState::Closed) {
        return make_err(DatagramError{DatagramErrorKind::ConnectionClosed, "connection closed"});
    }
    if (impl_->state == ConnectionState::Connecting) {
        return make_err(
            DatagramError{DatagramErrorKind::NotReady, "connection not established yet"});
    }
    auto max_sz = max_datagram_size();
    if (!max_sz.has_value()) {
        return make_err(DatagramError{DatagramErrorKind::UnsupportedByPeer,
                                      "peer does not support QUIC datagrams"});
    }
    if (data.size() > *max_sz) {
        return make_err(DatagramError{DatagramErrorKind::TooLarge,
                                      "datagram exceeds max_datagram_size"});
    }

    const size_t cap = impl_->config.datagram_send_buffer_size;
    if (cap == 0 || data.size() > cap) {
        return make_err(DatagramError{DatagramErrorKind::TooLarge,
                                      "datagram exceeds datagram_send_buffer_size"});
    }
    while (!impl_->tx_datagrams.empty() &&
           (impl_->tx_datagrams.size() >= kMaxQueuedDatagrams ||
            impl_->tx_datagram_bytes > cap - data.size())) {
        impl_->tx_datagram_bytes -= impl_->tx_datagrams.front().size();
        impl_->tx_datagrams.pop_front();
    }
    impl_->tx_datagrams.emplace_back(data.begin(), data.end());
    impl_->tx_datagram_bytes += data.size();
    return Result<void, DatagramError>::ok();
}

std::optional<std::vector<uint8_t>> QuicConnection::pop_datagram() {
    if (impl_->rx_datagrams.empty()) {
        return std::nullopt;
    }
    auto dgram = std::move(impl_->rx_datagrams.front());
    impl_->rx_datagram_bytes -= dgram.size();
    impl_->rx_datagrams.pop_front();
    return dgram;
}

// --- Path Tracking & Migration ---

std::vector<PathInfo> QuicConnection::paths() const {
    auto list = impl_->path_state->open_paths;
    const uint64_t rtt = impl_->current_rtt_us();
    for (auto& p : list) {
        if (p.is_selected) {
            p.rtt_us = rtt;
        }
    }
    return list;
}

PathId QuicConnection::open_path(const base::SocketAddr& remote_addr,
                                 std::optional<base::SocketAddr> local_addr,
                                 std::optional<base::TransportAddr> transport_addr) {
    if (!impl_->path_state || impl_->path_state->closed ||
        impl_->state == ConnectionState::Closing ||
        impl_->state == ConnectionState::Draining ||
        impl_->state == ConnectionState::Closed) {
        return 0;
    }
    Impl::ScopedDispatchGuard dispatch_guard(*impl_);
    const base::SocketAddr loc = local_addr.value_or(impl_->local_addr);
    return impl_->ensure_path_open(
        remote_addr, loc, /*mark_selected=*/false, /*mark_validated=*/false,
        std::move(transport_addr));
}

Result<void, Error> QuicConnection::close_path(PathId path_id) {
    if (impl_->in_ngtcp2_io) {
        return make_err(Error("cannot close path reentrantly during QUIC packet processing"));
    }
    Impl::ScopedDispatchGuard dispatch_guard(*impl_);
    auto ps = impl_->path_state;
    if (!ps || ps->closed) {
        return make_err(Error("connection is closed"));
    }
    if (ps->open_paths.size() <= 1) {
        return make_err(Error("cannot close the last open path on a connection"));
    }
    auto& list = ps->open_paths;
    auto it = std::find_if(
        list.begin(), list.end(), [path_id](const PathInfo& p) { return p.id == path_id; });
    if (it == list.end()) {
        return make_err(Error("path not found"));
    }
    if (it->is_selected) {
        return make_err(Error("cannot close selected path; migrate_path first"));
    }
    PathInfo closed_info = *it;
    closed_info.rtt_us = impl_->current_rtt_us();
    if (impl_->pending_probe_path.has_value() &&
        impl_->pending_probe_path->first == closed_info.remote_addr &&
        impl_->pending_probe_path->second == closed_info.local_addr) {
        impl_->pending_probe_path.reset();
    }
    list.erase(it);
    impl_->emit_path_event(PathEvent{PathEventKind::Closed, closed_info});
    if (!ps->closed) {
        ps->notify_all();
    }
    return Result<void, Error>::ok();
}

Result<void, Error> QuicConnection::migrate_path(const base::SocketAddr& new_remote_addr,
                                                 uint64_t now_ns,
                                                 std::optional<base::SocketAddr> new_local_addr,
                                                 bool immediate,
                                                 std::optional<base::TransportAddr> transport_addr) {
    if (impl_->in_ngtcp2_io) {
        return make_err(Error("cannot migrate path reentrantly during QUIC packet processing"));
    }
    Impl::ScopedDispatchGuard dispatch_guard(*impl_);
    if (impl_->side != ConnectionSide::Client) {
        return make_err(Error("only client may initiate active QUIC path migration"));
    }
    if (!impl_->conn || impl_->state != ConnectionState::Established) {
        return make_err(Error("cannot migrate path unless connection is established"));
    }
    if (!impl_->handshake_confirmed) {
        return make_err(Error("cannot migrate path before QUIC handshake is confirmed"));
    }

    base::SocketAddr target_local = new_local_addr.value_or(impl_->local_addr);

    // ngtcp2 requires a distinct local address for client-initiated active QUIC migration.
    // If caller only changed the remote mapped address, bump the synthetic local port so
    // ngtcp2 initiates a real RFC 9000 PATH_CHALLENGE / PATH_RESPONSE migration.
    if (target_local == impl_->local_addr) {
        uint16_t next_port =
            static_cast<uint16_t>(kDefaultFakePort + impl_->migration_port_counter++);
        if (next_port == impl_->local_addr.port()) {
            ++next_port;
        }
        if (impl_->local_addr.is_ipv6()) {
            target_local = base::SocketAddr(impl_->local_addr.as_ipv6(), next_port);
        } else {
            target_local = base::SocketAddr(impl_->local_addr.as_ipv4(), next_port);
        }
    }

    sockaddr_storage new_loc_sa{};
    ngtcp2_socklen new_loc_len = 0;
    sockaddr_storage new_rem_sa{};
    ngtcp2_socklen new_rem_len = 0;
    socket_addr_to_sockaddr(target_local, new_loc_sa, new_loc_len);
    socket_addr_to_sockaddr(new_remote_addr, new_rem_sa, new_rem_len);

    ngtcp2_path new_path{};
    new_path.local.addr = reinterpret_cast<ngtcp2_sockaddr*>(&new_loc_sa);
    new_path.local.addrlen = new_loc_len;
    new_path.remote.addr = reinterpret_cast<ngtcp2_sockaddr*>(&new_rem_sa);
    new_path.remote.addrlen = new_rem_len;

    int rv = 0;
    {
        Impl::ScopedNgtcp2IoGuard io_guard(*impl_);
        rv = immediate
                 ? ngtcp2_conn_initiate_immediate_migration(impl_->conn.get(), &new_path, now_ns)
                 : ngtcp2_conn_initiate_migration(impl_->conn.get(), &new_path, now_ns);
    }
    if (rv != 0) {
        return make_err(Error(std::string("QUIC path migration failed: ") + ngtcp2_strerror(rv)));
    }

    if (immediate) {
        impl_->pending_probe_path.reset();
        impl_->local_addr = target_local;
        impl_->remote_addr = new_remote_addr;
        impl_->local_sa = new_loc_sa;
        impl_->local_salen = new_loc_len;
        impl_->remote_sa = new_rem_sa;
        impl_->remote_salen = new_rem_len;
        impl_->ensure_path_open(
            new_remote_addr, target_local, /*mark_selected=*/true, /*mark_validated=*/false,
            std::move(transport_addr));
    } else {
        // Defer active path switch until cb_path_validation succeeds so incoming packets on
        // the current active path keep matching impl_->local_sa.
        impl_->pending_probe_path = std::make_pair(new_remote_addr, target_local);
        impl_->ensure_path_open(
            new_remote_addr, target_local, /*mark_selected=*/false, /*mark_validated=*/false,
            std::move(transport_addr));
    }
    return Result<void, Error>::ok();
}

PathWatcher QuicConnection::watch_paths() const {
    return PathWatcher(impl_->path_state);
}

// --- Graceful Close ---

void QuicConnection::close(uint64_t app_error_code, std::string_view reason) {
    if (impl_->state == ConnectionState::Closing || impl_->state == ConnectionState::Draining ||
        impl_->state == ConnectionState::Closed) {
        return;
    }
    Impl::ScopedDispatchGuard dispatch_guard(*impl_);
    const uint64_t clamped_code = std::min<uint64_t>(app_error_code, kMaxQuicVarInt);
    // ngtcp2_ccerr_set_application_error retains a non-owning pointer to reason until
    // poll_transmit() serializes CONNECTION_CLOSE; store an owned copy in Impl.
    impl_->pending_close_reason.assign(reason.data(), reason.size());
    const auto* reason_ptr =
        impl_->pending_close_reason.empty()
            ? nullptr
            : reinterpret_cast<const uint8_t*>(impl_->pending_close_reason.data());
    ngtcp2_ccerr_set_application_error(
        &impl_->pending_ccerr, clamped_code, reason_ptr, impl_->pending_close_reason.size());
    impl_->pending_close = true;

    CloseReason cr;
    cr.kind = CloseKind::LocallyClosed;
    cr.error_code = clamped_code;
    cr.reason = impl_->pending_close_reason;
    cr.is_local = true;
    impl_->enter_closed_or_draining(ConnectionState::Closing, cr, impl_->last_now_ns);
}

// --- Event Callbacks ---

void QuicConnection::set_on_readable(std::function<void(StreamId)> cb) {
    impl_->on_readable = std::move(cb);
}
void QuicConnection::set_on_writable(std::function<void(StreamId)> cb) {
    impl_->on_writable = std::move(cb);
}
void QuicConnection::set_on_stream_opened(std::function<void(StreamId, bool)> cb) {
    impl_->on_stream_opened = std::move(cb);
}
void QuicConnection::set_on_stream_reset(std::function<void(StreamId, uint64_t)> cb) {
    impl_->on_stream_reset = std::move(cb);
}
void QuicConnection::set_on_stream_stopped(std::function<void(StreamId, uint64_t)> cb) {
    impl_->on_stream_stopped = std::move(cb);
}
void QuicConnection::set_on_datagram(std::function<void(std::span<const uint8_t>)> cb) {
    impl_->on_datagram = std::move(cb);
}
void QuicConnection::set_on_handshake_completed(std::function<void()> cb) {
    impl_->on_handshake_completed = std::move(cb);
}
void QuicConnection::set_on_0rtt_ready(std::function<void()> cb) {
    impl_->on_0rtt_ready = std::move(cb);
}
void QuicConnection::set_on_closed(std::function<void(const CloseReason&)> cb) {
    impl_->on_closed = std::move(cb);
}
void QuicConnection::set_on_path_event(std::function<void(const PathEvent&)> cb) {
    impl_->on_path_event = std::move(cb);
}

}  // namespace iroh::quic
