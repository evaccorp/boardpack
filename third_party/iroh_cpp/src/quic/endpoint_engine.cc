#include "iroh/quic/endpoint_engine.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <unordered_map>

#include <blake3.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>

namespace iroh::quic {

namespace {

constexpr size_t kLocalCidLen = 16;
constexpr uint8_t kRetryTokenMagic = 0x52;  // 'R'
constexpr size_t kRetryNonceLen = 16;
constexpr size_t kRetryMacLen = BLAKE3_OUT_LEN;  // 32 bytes
constexpr std::string_view kRetryMacDomain = "iroh-quic-retry-v1";
constexpr size_t kMaxStatelessOutboundQueue = 1024;

struct CidKey {
    std::array<uint8_t, NGTCP2_MAX_CIDLEN> bytes{};
    uint8_t len = 0;

    static CidKey from_span(std::span<const uint8_t> s) {
        CidKey k;
        k.len = static_cast<uint8_t>(std::min<size_t>(s.size(), NGTCP2_MAX_CIDLEN));
        if (k.len > 0) {
            std::memcpy(k.bytes.data(), s.data(), k.len);
        }
        return k;
    }

    bool operator==(const CidKey& other) const noexcept {
        return len == other.len && std::memcmp(bytes.data(), other.bytes.data(), len) == 0;
    }
};

struct CidKeyHash {
    size_t operator()(const CidKey& k) const noexcept {
        uint64_t h = 14695981039346656037ULL;
        h ^= k.len;
        h *= 1099511628211ULL;
        for (uint8_t i = 0; i < k.len; ++i) {
            h ^= k.bytes[i];
            h *= 1099511628211ULL;
        }
        return static_cast<size_t>(h);
    }
};

void write_be32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xff);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xff);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xff);
    p[3] = static_cast<uint8_t>(v & 0xff);
}

void write_be64(uint8_t* p, uint64_t v) {
    for (int i = 7; i >= 0; --i) {
        p[7 - i] = static_cast<uint8_t>((v >> (i * 8)) & 0xff);
    }
}

uint64_t read_be64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v = (v << 8) | static_cast<uint64_t>(p[i]);
    }
    return v;
}

void hash_socket_addr(blake3_hasher& h, const base::SocketAddr& addr) {
    uint8_t fam = addr.is_ipv4() ? 4 : 6;
    blake3_hasher_update(&h, &fam, 1);
    if (addr.is_ipv4()) {
        blake3_hasher_update(&h, addr.as_ipv4().octets.data(), 4);
    } else {
        blake3_hasher_update(&h, addr.as_ipv6().octets.data(), 16);
    }
    uint8_t port_be[2] = {
        static_cast<uint8_t>((addr.port() >> 8) & 0xff),
        static_cast<uint8_t>(addr.port() & 0xff),
    };
    blake3_hasher_update(&h, port_be, 2);
}

void compute_retry_mac(uint8_t out_mac[kRetryMacLen],
                       const std::array<uint8_t, 32>& retry_secret,
                       uint32_t quic_version,
                       const base::SocketAddr& remote_addr,
                       std::span<const uint8_t> retry_scid,
                       std::span<const uint8_t> token_prefix) {
    blake3_hasher h;
    blake3_hasher_init_keyed(&h, retry_secret.data());
    blake3_hasher_update(&h, kRetryMacDomain.data(), kRetryMacDomain.size());
    uint8_t ver_be[4];
    write_be32(ver_be, quic_version);
    blake3_hasher_update(&h, ver_be, sizeof(ver_be));
    hash_socket_addr(h, remote_addr);
    uint8_t scid_len = static_cast<uint8_t>(retry_scid.size());
    blake3_hasher_update(&h, &scid_len, 1);
    if (!retry_scid.empty()) {
        blake3_hasher_update(&h, retry_scid.data(), retry_scid.size());
    }
    blake3_hasher_update(&h, token_prefix.data(), token_prefix.size());
    blake3_hasher_finalize(&h, out_mac, kRetryMacLen);
}

}  // namespace

struct QuicEndpoint::Impl {
    std::unique_ptr<TlsContext> tls_ctx;
    QuicTransportConfig config;
    base::SocketAddr local_addr;

    std::array<uint8_t, 32> retry_secret{};
    std::array<uint8_t, 32> stateless_reset_secret{};

    ConnectionId next_conn_id = 1;
    std::unordered_map<ConnectionId, std::unique_ptr<QuicConnection>> connections;
    std::unordered_map<CidKey, ConnectionId, CidKeyHash> cid_to_conn;
    std::deque<ConnectionId> incoming_queue;
    std::deque<OutgoingPacket> stateless_outbound;
    uint32_t dispatch_depth = 0;
    bool deferred_reap_needed = false;

    IncomingFilter incoming_filter;
    std::function<void(QuicConnection*)> on_incoming_connection;

    struct ScopedEndpointDispatch {
        Impl& impl;
        explicit ScopedEndpointDispatch(Impl& i) noexcept : impl(i) { ++impl.dispatch_depth; }
        ~ScopedEndpointDispatch() {
            --impl.dispatch_depth;
            if (impl.dispatch_depth == 0 && impl.deferred_reap_needed) {
                impl.reap_closed_impl();
            }
        }
    };

    ~Impl() {
        // Destroy connections before cleansing endpoint secrets.
        connections.clear();
        cid_to_conn.clear();
        OPENSSL_cleanse(retry_secret.data(), retry_secret.size());
        OPENSSL_cleanse(stateless_reset_secret.data(), stateless_reset_secret.size());
    }

    size_t reap_closed_impl() {
        deferred_reap_needed = false;
        size_t removed = 0;
        for (auto it = connections.begin(); it != connections.end();) {
            if (it->second->is_closed()) {
                if (it->second->is_in_dispatch()) {
                    deferred_reap_needed = true;
                    ++it;
                    continue;
                }
                for (const auto& cid : it->second->active_local_cids()) {
                    cid_to_conn.erase(CidKey::from_span(cid));
                }
                it = connections.erase(it);
                ++removed;
            } else {
                ++it;
            }
        }
        // Prune any closed or already-reaped ConnectionIds from incoming_queue.
        for (auto qit = incoming_queue.begin(); qit != incoming_queue.end();) {
            auto cit = connections.find(*qit);
            if (cit == connections.end() || cit->second->is_closed()) {
                qit = incoming_queue.erase(qit);
            } else {
                ++qit;
            }
        }
        return removed;
    }

    QuicConnection::CidCallbacks make_cid_callbacks() {
        return QuicConnection::CidCallbacks{
            .on_add_cid =
                [this](std::span<const uint8_t> cid, ConnectionId id) {
                    cid_to_conn[CidKey::from_span(cid)] = id;
                },
            .on_remove_cid =
                [this](std::span<const uint8_t> cid) {
                    cid_to_conn.erase(CidKey::from_span(cid));
                },
        };
    }

    void enqueue_stateless_close(const base::SocketAddr& remote_addr,
                                 const ngtcp2_pkt_hd& hd,
                                 uint64_t error_code) {
        if (stateless_outbound.size() >= kMaxStatelessOutboundQueue) {
            return;
        }
        std::array<uint8_t, 1280> buf{};
        ngtcp2_ssize nwrite = ngtcp2_crypto_write_connection_close(
            buf.data(), buf.size(), hd.version, &hd.scid, &hd.dcid, error_code, nullptr, 0);
        if (nwrite > 0) {
            OutgoingPacket pkt;
            pkt.remote_mapped_addr = remote_addr;
            pkt.bytes.assign(buf.data(), buf.data() + nwrite);
            pkt.ecn = EcnCodepoint::None;
            stateless_outbound.push_back(std::move(pkt));
        }
    }

    void enqueue_stateless_retry(const base::SocketAddr& remote_addr,
                                 const ngtcp2_pkt_hd& hd,
                                 uint64_t now_ns) {
        if (stateless_outbound.size() >= kMaxStatelessOutboundQueue) {
            return;
        }
        ngtcp2_cid retry_scid{};
        retry_scid.datalen = kLocalCidLen;
        if (RAND_bytes(retry_scid.data, static_cast<int>(retry_scid.datalen)) != 1) {
            return;
        }
        auto token = generate_retry_token_impl(
            hd.version,
            remote_addr,
            std::span<const uint8_t>(retry_scid.data, retry_scid.datalen),
            std::span<const uint8_t>(hd.dcid.data, hd.dcid.datalen),
            now_ns);

        std::array<uint8_t, 1280> buf{};
        ngtcp2_ssize nwrite = ngtcp2_crypto_write_retry(buf.data(),
                                                        buf.size(),
                                                        hd.version,
                                                        &hd.scid,
                                                        &retry_scid,
                                                        &hd.dcid,
                                                        token.data(),
                                                        token.size());
        if (nwrite > 0) {
            OutgoingPacket pkt;
            pkt.remote_mapped_addr = remote_addr;
            pkt.bytes.assign(buf.data(), buf.data() + nwrite);
            pkt.ecn = EcnCodepoint::None;
            stateless_outbound.push_back(std::move(pkt));
        }
    }

    std::vector<uint8_t> generate_retry_token_impl(uint32_t quic_version,
                                                   const base::SocketAddr& remote_addr,
                                                   std::span<const uint8_t> retry_scid,
                                                   std::span<const uint8_t> odcid,
                                                   uint64_t now_ns) const {
        // Layout:
        // [0] magic (1B)
        // [1..9) issued_ts_ns BE (8B)
        // [9] odcid_len (1B)
        // [10..10+odcid_len) odcid
        // [..+16) random nonce
        // [..+32) BLAKE3 keyed MAC
        const size_t prefix_len = 1 + 8 + 1 + odcid.size() + kRetryNonceLen;
        std::vector<uint8_t> token(prefix_len + kRetryMacLen);

        token[0] = kRetryTokenMagic;
        write_be64(token.data() + 1, now_ns);
        token[9] = static_cast<uint8_t>(odcid.size());
        if (!odcid.empty()) {
            std::memcpy(token.data() + 10, odcid.data(), odcid.size());
        }
        if (RAND_bytes(token.data() + 10 + odcid.size(), static_cast<int>(kRetryNonceLen)) != 1) {
            std::abort();
        }

        compute_retry_mac(token.data() + prefix_len,
                          retry_secret,
                          quic_version,
                          remote_addr,
                          retry_scid,
                          std::span<const uint8_t>(token.data(), prefix_len));
        return token;
    }

    std::optional<std::vector<uint8_t>> verify_retry_token_impl(
        std::span<const uint8_t> token,
        uint32_t quic_version,
        const base::SocketAddr& remote_addr,
        std::span<const uint8_t> retry_scid,
        uint64_t now_ns) const {
        constexpr size_t kMinLen = 1 + 8 + 1 + kRetryNonceLen + kRetryMacLen;
        if (token.size() < kMinLen) {
            return std::nullopt;
        }
        if (token[0] != kRetryTokenMagic) {
            return std::nullopt;
        }
        const uint64_t issued_ts_ns = read_be64(token.data() + 1);
        const size_t odcid_len = token[9];
        if (odcid_len < NGTCP2_MIN_INITIAL_DCIDLEN || odcid_len > NGTCP2_MAX_CIDLEN) {
            return std::nullopt;
        }
        const size_t prefix_len = 1 + 8 + 1 + odcid_len + kRetryNonceLen;
        if (token.size() != prefix_len + kRetryMacLen) {
            return std::nullopt;
        }

        // Verify expiration window.
        const uint64_t lifetime_ns =
            static_cast<uint64_t>(config.retry_token_lifetime.count()) * NGTCP2_MILLISECONDS;
        if (now_ns < issued_ts_ns || (now_ns - issued_ts_ns) > lifetime_ns) {
            return std::nullopt;
        }

        // Verify BLAKE3 keyed MAC in constant time.
        uint8_t expected_mac[kRetryMacLen];
        compute_retry_mac(expected_mac,
                          retry_secret,
                          quic_version,
                          remote_addr,
                          retry_scid,
                          token.subspan(0, prefix_len));
        if (CRYPTO_memcmp(expected_mac, token.data() + prefix_len, kRetryMacLen) != 0) {
            return std::nullopt;
        }

        return std::vector<uint8_t>(token.data() + 10, token.data() + 10 + odcid_len);
    }
};

QuicEndpoint::QuicEndpoint(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
QuicEndpoint::~QuicEndpoint() = default;
QuicEndpoint::QuicEndpoint(QuicEndpoint&&) noexcept = default;
QuicEndpoint& QuicEndpoint::operator=(QuicEndpoint&&) noexcept = default;

Result<std::unique_ptr<QuicEndpoint>, Error> QuicEndpoint::create(
    const base::SecretKey& secret_key,
    std::vector<std::vector<uint8_t>> server_alpns,
    QuicTransportConfig config,
    base::SocketAddr local_addr) {
    if (auto v = config.validate(); !v) {
        return make_err(v.error());
    }

    TlsContextConfig tls_cfg;
    tls_cfg.secret_key = secret_key;
    tls_cfg.server_alpns = std::move(server_alpns);
    tls_cfg.key_exchange_groups = config.key_exchange_groups;
    tls_cfg.enable_0rtt = config.enable_0rtt;
    tls_cfg.max_tls_tickets = config.max_tls_tickets;

    auto tls_ctx = TlsContext::create(std::move(tls_cfg));
    if (!tls_ctx) {
        return make_err(tls_ctx.error());
    }

    auto impl = std::make_unique<Impl>();
    impl->tls_ctx = std::move(tls_ctx.value());
    impl->config = config;
    impl->local_addr = local_addr;
    if (RAND_bytes(impl->retry_secret.data(), static_cast<int>(impl->retry_secret.size())) != 1 ||
        RAND_bytes(impl->stateless_reset_secret.data(),
                   static_cast<int>(impl->stateless_reset_secret.size())) != 1) {
        return make_err(Error("CSPRNG RAND_bytes failed initializing QuicEndpoint secrets"));
    }

    return std::unique_ptr<QuicEndpoint>(new QuicEndpoint(std::move(impl)));
}

const base::EndpointId& QuicEndpoint::local_id() const noexcept {
    return impl_->tls_ctx->local_id();
}

const base::SocketAddr& QuicEndpoint::local_addr() const noexcept {
    return impl_->local_addr;
}

const QuicTransportConfig& QuicEndpoint::config() const noexcept {
    return impl_->config;
}

TlsContext& QuicEndpoint::tls_context() noexcept {
    return *impl_->tls_ctx;
}

const TlsContext& QuicEndpoint::tls_context() const noexcept {
    return *impl_->tls_ctx;
}

SessionTicketStore& QuicEndpoint::session_ticket_store() noexcept {
    return impl_->tls_ctx->session_ticket_store();
}

void QuicEndpoint::set_incoming_filter(IncomingFilter filter) {
    impl_->incoming_filter = std::move(filter);
}

void QuicEndpoint::set_on_incoming_connection(std::function<void(QuicConnection*)> cb) {
    impl_->on_incoming_connection = std::move(cb);
}

Result<QuicConnection*, Error> QuicEndpoint::connect(
    const base::EndpointId& remote_id,
    const base::SocketAddr& remote_mapped_addr,
    const std::vector<std::vector<uint8_t>>& alpns,
    uint64_t now_ns,
    bool allow_0rtt,
    std::optional<QuicTransportConfig> transport_config_override) {
    if (remote_id.is_small_order()) {
        return make_err(Error("Refusing to connect to small-order Ed25519 EndpointId"));
    }
    if (transport_config_override.has_value()) {
        if (auto v = transport_config_override->validate(); !v) {
            return make_err(v.error());
        }
    }
    const QuicTransportConfig& effective_cfg =
        transport_config_override.has_value() ? *transport_config_override : impl_->config;

    // Enforce max_concurrent_connections on outbound connect(), reaping closed
    // non-dispatching connections first when not inside a dispatch callback.
    if (impl_->dispatch_depth == 0) {
        impl_->reap_closed_impl();
    }
    size_t active_conns = 0;
    for (const auto& [_, existing] : impl_->connections) {
        if (!existing->is_closed()) {
            ++active_conns;
        }
    }
    if (active_conns >= impl_->config.max_concurrent_connections) {
        return make_err(Error("max_concurrent_connections limit reached"));
    }

    const ConnectionId cid = impl_->next_conn_id++;
    auto conn_res = QuicConnection::create_client(cid,
                                                  *impl_->tls_ctx,
                                                  effective_cfg,
                                                  remote_id,
                                                  impl_->local_addr,
                                                  remote_mapped_addr,
                                                  alpns,
                                                  now_ns,
                                                  allow_0rtt,
                                                  impl_->stateless_reset_secret,
                                                  impl_->make_cid_callbacks());
    if (!conn_res) {
        return make_err(conn_res.error());
    }
    QuicConnection* raw = conn_res.value().get();
    impl_->connections.emplace(cid, std::move(conn_res.value()));
    return raw;
}

PacketHandleResult QuicEndpoint::handle_packet(const base::SocketAddr& remote_mapped_addr,
                                               std::span<const uint8_t> packet_bytes,
                                               uint64_t now_ns,
                                               EcnCodepoint ecn) {
    if (packet_bytes.empty()) {
        return {PacketHandleOutcome::Dropped, std::nullopt};
    }
    Impl::ScopedEndpointDispatch ep_dispatch(*impl_);

    ngtcp2_version_cid vc{};
    int rv = ngtcp2_pkt_decode_version_cid(
        &vc, packet_bytes.data(), packet_bytes.size(), kLocalCidLen);
    if (rv == NGTCP2_ERR_VERSION_NEGOTIATION) {
        // Unsupported QUIC version — silently ignore for now.
        return {PacketHandleOutcome::Dropped, std::nullopt};
    }
    if (rv != 0) {
        return {PacketHandleOutcome::Dropped, std::nullopt};
    }

    // 1. Route to existing connection by Destination Connection ID.
    CidKey dcid_key = CidKey::from_span(std::span<const uint8_t>(vc.dcid, vc.dcidlen));
    if (auto it = impl_->cid_to_conn.find(dcid_key); it != impl_->cid_to_conn.end()) {
        if (auto cit = impl_->connections.find(it->second); cit != impl_->connections.end()) {
            const ConnectionId matched_cid = it->second;
            if (cit->second->handle_packet(remote_mapped_addr, packet_bytes, now_ns, ecn)) {
                return {PacketHandleOutcome::MatchedAuthenticated, matched_cid};
            }
            return {PacketHandleOutcome::Dropped, std::nullopt};
        }
    }

    // 2. Unknown DCID: check if this is an acceptable QUIC Initial packet.
    ngtcp2_pkt_hd hd{};
    if (ngtcp2_accept(&hd, packet_bytes.data(), packet_bytes.size()) != 0) {
        return {PacketHandleOutcome::Dropped, std::nullopt};
    }

    // 3. Validate Retry token if present.
    std::optional<std::vector<uint8_t>> retry_odcid;
    bool addr_validated = false;
    if (hd.tokenlen > 0) {
        retry_odcid = impl_->verify_retry_token_impl(
            std::span<const uint8_t>(hd.token, hd.tokenlen),
            hd.version,
            remote_mapped_addr,
            std::span<const uint8_t>(hd.dcid.data, hd.dcid.datalen),
            now_ns);
        if (!retry_odcid.has_value()) {
            // Invalid, forged, wrong-address, or expired Retry token: RFC 9000 §8.1.3.
            impl_->enqueue_stateless_close(remote_mapped_addr, hd, NGTCP2_INVALID_TOKEN);
            return {PacketHandleOutcome::StatelessClose, std::nullopt};
        }
        addr_validated = true;
    }

    // 4. Evaluate IncomingFilter.
    IncomingAction action = IncomingAction::Accept;
    if (impl_->incoming_filter) {
        IncomingInitialInfo info;
        info.remote_mapped_addr = remote_mapped_addr;
        info.quic_version = hd.version;
        info.dcid.assign(hd.dcid.data, hd.dcid.data + hd.dcid.datalen);
        info.scid.assign(hd.scid.data, hd.scid.data + hd.scid.datalen);
        info.remote_addr_validated = addr_validated;
        action = impl_->incoming_filter(info);
    }

    switch (action) {
        case IncomingAction::Ignore:
            return {PacketHandleOutcome::Dropped, std::nullopt};
        case IncomingAction::Reject:
            impl_->enqueue_stateless_close(remote_mapped_addr, hd, NGTCP2_CONNECTION_REFUSED);
            return {PacketHandleOutcome::StatelessClose, std::nullopt};
        case IncomingAction::Retry:
            if (addr_validated) {
                // Already validated by a valid Retry token; refuse duplicate retry loop.
                impl_->enqueue_stateless_close(remote_mapped_addr, hd, NGTCP2_INVALID_TOKEN);
                return {PacketHandleOutcome::StatelessClose, std::nullopt};
            }
            impl_->enqueue_stateless_retry(remote_mapped_addr, hd, now_ns);
            return {PacketHandleOutcome::StatelessRetry, std::nullopt};
        case IncomingAction::Accept:
        case IncomingAction::AcceptZeroRtt:
            break;
    }

    // 5. Enforce active & handshaking connection caps against Initial floods before allocating SSL*.
    size_t active_conns = 0;
    size_t handshaking_server_conns = 0;
    for (const auto& [_, existing] : impl_->connections) {
        if (existing->is_closed()) {
            continue;
        }
        ++active_conns;
        if (existing->side() == ConnectionSide::Server &&
            (existing->state() == ConnectionState::Connecting ||
             existing->state() == ConnectionState::ZeroRtt)) {
            ++handshaking_server_conns;
        }
    }
    if (active_conns >= impl_->config.max_concurrent_connections ||
        handshaking_server_conns >= impl_->config.max_handshaking_connections) {
        impl_->enqueue_stateless_close(remote_mapped_addr, hd, NGTCP2_CONNECTION_REFUSED);
        return {PacketHandleOutcome::StatelessClose, std::nullopt};
    }

    // 6. Create new server QuicConnection and feed this Initial (+ any coalesced 0-RTT) packet.
    const ConnectionId cid = impl_->next_conn_id++;
    auto conn_res = QuicConnection::create_server(
        cid,
        *impl_->tls_ctx,
        impl_->config,
        impl_->local_addr,
        remote_mapped_addr,
        hd.version,
        std::span<const uint8_t>(hd.scid.data, hd.scid.datalen),
        std::span<const uint8_t>(hd.dcid.data, hd.dcid.datalen),
        std::move(retry_odcid),
        action == IncomingAction::AcceptZeroRtt,
        now_ns,
        impl_->stateless_reset_secret,
        impl_->make_cid_callbacks());
    if (!conn_res) {
        impl_->enqueue_stateless_close(remote_mapped_addr, hd, NGTCP2_INTERNAL_ERROR);
        return {PacketHandleOutcome::StatelessClose, std::nullopt};
    }

    QuicConnection* raw = conn_res.value().get();
    impl_->connections.emplace(cid, std::move(conn_res.value()));
    if (!impl_->on_incoming_connection) {
        impl_->incoming_queue.push_back(cid);
    }

    if (auto cb = impl_->on_incoming_connection) {
        cb(raw);
    }

    // Re-lookup `cid` in case `on_incoming_connection` mutated `impl_->connections`.
    if (auto cit = impl_->connections.find(cid); cit != impl_->connections.end()) {
        (void)cit->second->handle_packet(remote_mapped_addr, packet_bytes, now_ns, ecn);
    }
    return {PacketHandleOutcome::AcceptedNewConnection, cid};
}

std::vector<OutgoingPacket> QuicEndpoint::poll_transmit(uint64_t now_ns) {
    Impl::ScopedEndpointDispatch ep_dispatch(*impl_);
    std::vector<OutgoingPacket> out;
    while (!impl_->stateless_outbound.empty()) {
        out.push_back(std::move(impl_->stateless_outbound.front()));
        impl_->stateless_outbound.pop_front();
    }
    // Snapshot connection IDs before iterating so callbacks that call connect() or
    // reap_closed_connections() cannot invalidate the unordered_map iterator.
    std::vector<ConnectionId> ids;
    ids.reserve(impl_->connections.size());
    for (const auto& [id, _] : impl_->connections) {
        ids.push_back(id);
    }
    for (ConnectionId id : ids) {
        auto it = impl_->connections.find(id);
        if (it != impl_->connections.end()) {
            it->second->poll_transmit(now_ns, out);
        }
    }
    return out;
}

uint64_t QuicEndpoint::next_expiry_ns() const noexcept {
    uint64_t earliest = std::numeric_limits<uint64_t>::max();
    for (const auto& [id, conn] : impl_->connections) {
        earliest = std::min(earliest, conn->next_expiry_ns());
    }
    return earliest;
}

void QuicEndpoint::handle_expiry(uint64_t now_ns) {
    Impl::ScopedEndpointDispatch ep_dispatch(*impl_);
    std::vector<ConnectionId> ids;
    ids.reserve(impl_->connections.size());
    for (const auto& [id, _] : impl_->connections) {
        ids.push_back(id);
    }
    for (ConnectionId id : ids) {
        auto it = impl_->connections.find(id);
        if (it != impl_->connections.end() && it->second->next_expiry_ns() <= now_ns) {
            it->second->handle_expiry(now_ns);
        }
    }
}

QuicConnection* QuicEndpoint::accept() {
    while (!impl_->incoming_queue.empty()) {
        ConnectionId id = impl_->incoming_queue.front();
        impl_->incoming_queue.pop_front();
        if (auto it = impl_->connections.find(id); it != impl_->connections.end()) {
            return it->second.get();
        }
    }
    return nullptr;
}

QuicConnection* QuicEndpoint::find_connection(ConnectionId id) const noexcept {
    auto it = impl_->connections.find(id);
    return it != impl_->connections.end() ? it->second.get() : nullptr;
}

std::vector<QuicConnection*> QuicEndpoint::connections() const {
    std::vector<QuicConnection*> out;
    out.reserve(impl_->connections.size());
    for (const auto& [id, conn] : impl_->connections) {
        out.push_back(conn.get());
    }
    return out;
}

size_t QuicEndpoint::reap_closed_connections() {
    return impl_->reap_closed_impl();
}

void QuicEndpoint::close_all(uint64_t app_error_code, std::string_view reason) {
    Impl::ScopedEndpointDispatch ep_dispatch(*impl_);
    std::vector<ConnectionId> ids;
    ids.reserve(impl_->connections.size());
    for (const auto& [id, _] : impl_->connections) {
        ids.push_back(id);
    }
    for (ConnectionId id : ids) {
        auto it = impl_->connections.find(id);
        if (it != impl_->connections.end()) {
            it->second->close(app_error_code, reason);
        }
    }
}

std::vector<uint8_t> QuicEndpoint::generate_retry_token(uint32_t quic_version,
                                                        const base::SocketAddr& remote_addr,
                                                        std::span<const uint8_t> retry_scid,
                                                        std::span<const uint8_t> odcid,
                                                        uint64_t now_ns) const {
    return impl_->generate_retry_token_impl(quic_version, remote_addr, retry_scid, odcid, now_ns);
}

std::optional<std::vector<uint8_t>> QuicEndpoint::verify_retry_token(
    std::span<const uint8_t> token,
    uint32_t quic_version,
    const base::SocketAddr& remote_addr,
    std::span<const uint8_t> retry_scid,
    uint64_t now_ns) const {
    return impl_->verify_retry_token_impl(token, quic_version, remote_addr, retry_scid, now_ns);
}

}  // namespace iroh::quic
