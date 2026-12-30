#include "iroh/quic/tls.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <compare>
#include <cstdint>
#include <cstring>
#include <functional>
#include <list>
#include <set>
#include <sstream>
#include <unordered_map>

#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <openssl/crypto.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include "iroh/base/encoding.hpp"

namespace iroh::quic {

namespace {

bool ensure_ossl_initialized() {
    struct Initializer {
        bool ok = false;
        Initializer() : ok(ngtcp2_crypto_ossl_init() == 0) {}
    };
    static Initializer init;
    return init.ok;
}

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
    return oss.str().empty() ? "unknown OpenSSL error" : oss.str();
}

struct EvpPkeyDeleter {
    void operator()(EVP_PKEY* p) const { EVP_PKEY_free(p); }
};
using UniquePkey = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;

struct SslCtxDeleter {
    void operator()(SSL_CTX* p) const { SSL_CTX_free(p); }
};
using UniqueSslCtx = std::unique_ptr<SSL_CTX, SslCtxDeleter>;

uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

void write_be32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xff);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xff);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xff);
    p[3] = static_cast<uint8_t>(v & 0xff);
}

uint64_t read_be64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) {
        v = (v << 8) | static_cast<uint64_t>(p[i]);
    }
    return v;
}

void write_be64(uint8_t* p, uint64_t v) {
    for (int i = 7; i >= 0; --i) {
        p[7 - i] = static_cast<uint8_t>((v >> (i * 8)) & 0xff);
    }
}

uint64_t now_steady_ms() noexcept {
    const auto now = std::chrono::steady_clock::now().time_since_epoch();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now).count();
    return ms > 0 ? static_cast<uint64_t>(ms) : 0ULL;
}

bool alpn_matches(const std::vector<uint8_t>& ticket_alpn,
                  const std::vector<std::vector<uint8_t>>& requested_alpns) {
    if (requested_alpns.empty()) {
        return true;
    }
    for (const auto& a : requested_alpns) {
        if (a == ticket_alpn) {
            return true;
        }
    }
    return false;
}

// Server ticket appdata layout (68 bytes):
// [0..4)   4B  BE quic_version
// [4..36)  32B verified_client_endpoint_id
// [36..44) 8B  BE issued_steady_ms
// [44..52) 8B  BE monotonic ticket_seq
// [52..68) 16B CSPRNG single-use ticket_nonce
constexpr size_t kTicketNonceLen = 16;
constexpr size_t kTicketAppDataLen = 4 + base::PublicKey::kLength + 8 + 8 + kTicketNonceLen;
constexpr size_t kMaxTicketReplayWindow = 16384;
constexpr uint64_t kMaxTicketAgeMs = 2ULL * 60ULL * 60ULL * 1000ULL;  // 2 hours

int verify_peer_rpk_cb(X509_STORE_CTX* xctx, void* /*arg*/) {
    auto* ssl = static_cast<SSL*>(
        X509_STORE_CTX_get_ex_data(xctx, SSL_get_ex_data_X509_STORE_CTX_idx()));
    if (!ssl) {
        X509_STORE_CTX_set_error(xctx, X509_V_ERR_RPK_UNTRUSTED);
        return 0;
    }

    auto* state = static_cast<PeerVerifyState*>(
        SSL_get_ex_data(ssl, TlsContext::peer_verify_ex_data_index()));
    if (!state) {
        X509_STORE_CTX_set_error(xctx, X509_V_ERR_RPK_UNTRUSTED);
        return 0;
    }

    EVP_PKEY* peer_rpk = X509_STORE_CTX_get0_rpk(xctx);
    if (!peer_rpk) {
        state->rejected = true;
        state->reject_reason = "peer did not present an RFC 7250 Raw Public Key";
        X509_STORE_CTX_set_error(xctx, X509_V_ERR_RPK_UNTRUSTED);
        return 0;
    }

    if (!EVP_PKEY_is_a(peer_rpk, "ED25519")) {
        state->rejected = true;
        state->reject_reason = "peer RPK is not an Ed25519 key";
        X509_STORE_CTX_set_error(xctx, X509_V_ERR_RPK_UNTRUSTED);
        return 0;
    }

    std::array<uint8_t, base::PublicKey::kLength> raw{};
    size_t raw_len = raw.size();
    if (EVP_PKEY_get_raw_public_key(peer_rpk, raw.data(), &raw_len) != 1 ||
        raw_len != base::PublicKey::kLength) {
        state->rejected = true;
        state->reject_reason = "failed to extract raw 32-byte Ed25519 key from peer RPK";
        X509_STORE_CTX_set_error(xctx, X509_V_ERR_RPK_UNTRUSTED);
        return 0;
    }

    auto peer_key = base::EndpointId::from_bytes(raw);
    if (!peer_key || peer_key.value().is_small_order()) {
        state->rejected = true;
        state->reject_reason =
            "peer Ed25519 RPK is not a valid non-small-order Edwards25519 curve point";
        X509_STORE_CTX_set_error(xctx, X509_V_ERR_RPK_UNTRUSTED);
        return 0;
    }

    if (state->expected_peer.has_value() && peer_key.value() != *state->expected_peer) {
        state->rejected = true;
        state->reject_reason = "peer RPK EndpointId mismatch: expected " +
                               state->expected_peer->fmt_short() + ", got " +
                               peer_key.value().fmt_short();
        X509_STORE_CTX_set_error(xctx, X509_V_ERR_RPK_UNTRUSTED);
        return 0;
    }

    state->verified_peer = peer_key.value();
    state->full_rpk_verified = true;
    X509_STORE_CTX_set_error(xctx, X509_V_OK);
    return 1;
}

int client_new_session_cb(SSL* ssl, SSL_SESSION* session) {
    using TicketFn = std::function<void(SSL*, SSL_SESSION*)>;
    auto* fn = static_cast<TicketFn*>(
        SSL_get_ex_data(ssl, TlsContext::ticket_handler_ex_data_index()));
    if (fn && *fn) {
        (*fn)(ssl, session);
    }
    // Returning 0 tells OpenSSL it retains ownership of its reference (our callback uses
    // SSL_SESSION_up_ref if it saves the session).
    return 0;
}

}  // namespace

// --- SNI Local Bucket Name Codec ---

std::string encode_sni_name(const base::EndpointId& endpoint_id) {
    std::string out = base::base32_dnssec_encode(endpoint_id.as_span());
    out.append(kIrohInvalidSuffix);
    return out;
}

std::optional<base::EndpointId> decode_sni_name(std::string_view name) {
    // Must consist of exact 3 dot-separated labels: <base32_dnssec(id)>.iroh.invalid
    if (!name.ends_with(kIrohInvalidSuffix)) {
        return std::nullopt;
    }
    std::string_view label = name.substr(0, name.size() - kIrohInvalidSuffix.size());
    if (label.empty() || label.find('.') != std::string_view::npos) {
        return std::nullopt;
    }
    auto decoded = base::base32_dnssec_decode(label);
    if (!decoded || decoded.value().size() != base::PublicKey::kLength) {
        return std::nullopt;
    }
    auto id = base::EndpointId::try_from(decoded.value());
    if (!id) {
        return std::nullopt;
    }
    return id.value();
}

std::string_view key_exchange_groups_list(KeyExchangeGroup group) noexcept {
    switch (group) {
        case KeyExchangeGroup::PostQuantumHybrid:
            return "X25519MLKEM768:X25519:P-256:P-384";
        case KeyExchangeGroup::Classical:
            return "X25519:P-256:P-384";
    }
    return "X25519MLKEM768:X25519:P-256:P-384";
}

// --- SessionTicketStore ---

struct SessionTicketStore::Impl {
    struct Entry {
        std::string bucket;
        CachedSessionTicket ticket;
    };

    using LruList = std::list<Entry>;
    using LruIter = LruList::iterator;

    explicit Impl(size_t cap) : capacity(cap) {}

    size_t capacity = kDefaultMaxTlsTickets;
    // Front = most recently inserted/used; back = least recently used (eviction candidate).
    LruList lru;
    // Maps bucket_name -> list of iterators into `lru` (most recent at back of vector).
    std::unordered_map<std::string, std::vector<LruIter>> buckets;

    void erase_iter(LruIter it) {
        auto bit = buckets.find(it->bucket);
        if (bit != buckets.end()) {
            auto& vec = bit->second;
            vec.erase(std::remove(vec.begin(), vec.end(), it), vec.end());
            if (vec.empty()) {
                buckets.erase(bit);
            }
        }
        lru.erase(it);
    }

    void evict_if_needed() {
        if (capacity == 0) {
            lru.clear();
            buckets.clear();
            return;
        }
        while (lru.size() >= capacity && !lru.empty()) {
            auto oldest = std::prev(lru.end());
            erase_iter(oldest);
        }
    }
};

SessionTicketStore::SessionTicketStore(size_t max_tickets)
    : impl_(std::make_unique<Impl>(max_tickets)) {}

SessionTicketStore::~SessionTicketStore() = default;
SessionTicketStore::SessionTicketStore(SessionTicketStore&&) noexcept = default;
SessionTicketStore& SessionTicketStore::operator=(SessionTicketStore&&) noexcept = default;

void SessionTicketStore::put(const base::EndpointId& endpoint_id, CachedSessionTicket ticket) {
    put_by_bucket(encode_sni_name(endpoint_id), std::move(ticket));
}

void SessionTicketStore::put_by_bucket(const std::string& bucket_name,
                                       CachedSessionTicket ticket) {
    if (impl_->capacity == 0) {
        return;
    }
    if (auto bit = impl_->buckets.find(bucket_name); bit != impl_->buckets.end()) {
        while (bit->second.size() >= kDefaultMaxTicketsPerPeer) {
            auto oldest_in_bucket = bit->second.front();
            bit->second.erase(bit->second.begin());
            impl_->lru.erase(oldest_in_bucket);
        }
        if (bit->second.empty()) {
            impl_->buckets.erase(bit);
        }
    }
    impl_->evict_if_needed();
    ticket.bucket_name = bucket_name;
    impl_->lru.push_front(Impl::Entry{bucket_name, std::move(ticket)});
    impl_->buckets[bucket_name].push_back(impl_->lru.begin());
}

std::optional<CachedSessionTicket> SessionTicketStore::take(
    const base::EndpointId& endpoint_id,
    const std::vector<std::vector<uint8_t>>& alpns) {
    return take_by_bucket(encode_sni_name(endpoint_id), alpns);
}

std::optional<CachedSessionTicket> SessionTicketStore::take_by_bucket(
    const std::string& bucket_name,
    const std::vector<std::vector<uint8_t>>& alpns) {
    auto bit = impl_->buckets.find(bucket_name);
    if (bit == impl_->buckets.end() || bit->second.empty()) {
        return std::nullopt;
    }
    auto& vec = bit->second;
    // Search from most recent (back) to oldest (front) for an ALPN match.
    for (auto rit = vec.rbegin(); rit != vec.rend(); ++rit) {
        auto lru_it = *rit;
        if (alpn_matches(lru_it->ticket.alpn, alpns)) {
            CachedSessionTicket result = std::move(lru_it->ticket);
            vec.erase(std::next(rit).base());
            if (vec.empty()) {
                impl_->buckets.erase(bit);
            }
            impl_->lru.erase(lru_it);
            return result;
        }
    }
    return std::nullopt;
}

bool SessionTicketStore::has_ticket(const base::EndpointId& endpoint_id,
                                    const std::vector<std::vector<uint8_t>>& alpns) const {
    auto bit = impl_->buckets.find(encode_sni_name(endpoint_id));
    if (bit == impl_->buckets.end()) {
        return false;
    }
    for (auto lru_it : bit->second) {
        if (alpn_matches(lru_it->ticket.alpn, alpns)) {
            return true;
        }
    }
    return false;
}

void SessionTicketStore::remove_bucket(const base::EndpointId& endpoint_id) {
    auto bit = impl_->buckets.find(encode_sni_name(endpoint_id));
    if (bit == impl_->buckets.end()) {
        return;
    }
    for (auto lru_it : bit->second) {
        impl_->lru.erase(lru_it);
    }
    impl_->buckets.erase(bit);
}

size_t SessionTicketStore::size() const noexcept {
    return impl_->lru.size();
}

size_t SessionTicketStore::capacity() const noexcept {
    return impl_->capacity;
}

void SessionTicketStore::clear() {
    impl_->lru.clear();
    impl_->buckets.clear();
}

// --- TlsContext ---

struct TlsContext::Impl {
    struct ConsumedTicketKey {
        uint64_t seq = 0;
        std::array<uint8_t, kTicketNonceLen> nonce{};
        auto operator<=>(const ConsumedTicketKey& other) const = default;
    };

    base::EndpointId local_id;
    KeyExchangeGroup key_exchange_groups = KeyExchangeGroup::PostQuantumHybrid;
    bool enable_0rtt = true;
    /// Member-owned ALPN wire buffer! Lifetime MUST outlive OpenSSL's ALPN select & ClientHello
    /// callbacks, because SSL_select_next_proto returns a pointer directly into this buffer.
    std::vector<uint8_t> server_alpn_wire;
    /// Single-use 0-RTT session ticket strike register (declared BEFORE server_ctx so
    /// SSL_CTX_free runs before replay state destruction).
    uint64_t next_ticket_seq = 1;
    uint64_t min_valid_ticket_seq = 1;
    std::set<ConsumedTicketKey> consumed_tickets;
    SessionTicketStore ticket_store;
    UniqueSslCtx client_ctx;
    UniqueSslCtx server_ctx;

    explicit Impl(size_t max_tickets) : ticket_store(max_tickets) {}

    void advance_replay_window() {
        if (next_ticket_seq > min_valid_ticket_seq &&
            (next_ticket_seq - min_valid_ticket_seq) > kMaxTicketReplayWindow) {
            min_valid_ticket_seq = next_ticket_seq - kMaxTicketReplayWindow;
        }
        while (!consumed_tickets.empty() &&
               consumed_tickets.begin()->seq < min_valid_ticket_seq) {
            consumed_tickets.erase(consumed_tickets.begin());
        }
    }

    static int server_gen_ticket_cb(SSL* ssl, void* arg) {
        auto* tls_impl = static_cast<Impl*>(arg);
        if (!tls_impl) {
            return 0;
        }
        auto* state = static_cast<PeerVerifyState*>(
            SSL_get_ex_data(ssl, TlsContext::peer_verify_ex_data_index()));
        if (!state) {
            return 0;
        }
        const bool reused = (SSL_session_reused(ssl) == 1);
        const std::optional<base::EndpointId>& peer_id =
            reused ? state->ticket_peer : state->verified_peer;
        if (!peer_id.has_value() || peer_id->is_small_order()) {
            return 0;
        }
        auto ver_val = static_cast<uint32_t>(
            reinterpret_cast<uintptr_t>(
                SSL_get_ex_data(ssl, TlsContext::quic_version_ex_data_index())));
        if (ver_val == 0) {
            return 0;
        }

        std::array<uint8_t, kTicketNonceLen> nonce{};
        if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1) {
            return 0;
        }
        const uint64_t issued_ms = now_steady_ms();
        const uint64_t seq = tls_impl->next_ticket_seq++;
        tls_impl->advance_replay_window();

        std::array<uint8_t, kTicketAppDataLen> appdata{};
        write_be32(appdata.data(), ver_val);
        const auto& peer_bytes = peer_id->as_bytes();
        std::memcpy(appdata.data() + 4, peer_bytes.data(), peer_bytes.size());
        write_be64(appdata.data() + 36, issued_ms);
        write_be64(appdata.data() + 44, seq);
        std::memcpy(appdata.data() + 52, nonce.data(), nonce.size());

        SSL_SESSION* sess = SSL_get0_session(ssl);
        int ok = 0;
        if (sess &&
            SSL_SESSION_set1_ticket_appdata(sess, appdata.data(), appdata.size()) == 1) {
            ok = 1;
        }
        OPENSSL_cleanse(appdata.data(), appdata.size());
        OPENSSL_cleanse(nonce.data(), nonce.size());
        return ok;
    }

    static SSL_TICKET_RETURN server_decrypt_ticket_cb(SSL* ssl,
                                                      SSL_SESSION* session,
                                                      const unsigned char* /*keyname*/,
                                                      size_t /*keynamelen*/,
                                                      SSL_TICKET_STATUS status,
                                                      void* arg) {
        switch (status) {
            case SSL_TICKET_EMPTY:
            case SSL_TICKET_NO_DECRYPT:
                return SSL_TICKET_RETURN_IGNORE_RENEW;
            case SSL_TICKET_SUCCESS:
            case SSL_TICKET_SUCCESS_RENEW:
                break;
            default:
                return SSL_TICKET_RETURN_IGNORE_RENEW;
        }

        auto* tls_impl = static_cast<Impl*>(arg);
        if (!tls_impl) {
            return SSL_TICKET_RETURN_IGNORE_RENEW;
        }

        void* ptr = nullptr;
        size_t len = 0;
        if (SSL_SESSION_get0_ticket_appdata(session, &ptr, &len) != 1 ||
            ptr == nullptr || len != kTicketAppDataLen) {
            return SSL_TICKET_RETURN_IGNORE_RENEW;
        }

        const auto* bytes = static_cast<const uint8_t*>(ptr);
        const uint32_t ticket_ver = read_be32(bytes);
        const auto current_ver = static_cast<uint32_t>(
            reinterpret_cast<uintptr_t>(
                SSL_get_ex_data(ssl, TlsContext::quic_version_ex_data_index())));
        if (current_ver == 0 || ticket_ver == 0 || ticket_ver != current_ver) {
            return SSL_TICKET_RETURN_IGNORE_RENEW;
        }

        std::array<uint8_t, base::PublicKey::kLength> raw_id{};
        std::memcpy(raw_id.data(), bytes + 4, raw_id.size());
        auto peer_id = base::EndpointId::from_bytes(raw_id);
        if (!peer_id || peer_id.value().is_small_order()) {
            return SSL_TICKET_RETURN_IGNORE_RENEW;
        }

        const uint64_t issued_ms = read_be64(bytes + 36);
        const uint64_t seq = read_be64(bytes + 44);
        const uint64_t cur_ms = now_steady_ms();
        if (cur_ms < issued_ms || (cur_ms - issued_ms) > kMaxTicketAgeMs) {
            return SSL_TICKET_RETURN_IGNORE_RENEW;
        }
        if (seq < tls_impl->min_valid_ticket_seq || seq >= tls_impl->next_ticket_seq) {
            return SSL_TICKET_RETURN_IGNORE_RENEW;
        }

        ConsumedTicketKey key;
        key.seq = seq;
        std::memcpy(key.nonce.data(), bytes + 52, key.nonce.size());
        if (!tls_impl->consumed_tickets.insert(key).second) {
            // Replay of an already-consumed single-use ticket: reject 0-RTT early data and
            // fall back cleanly to a full 1-RTT RPK handshake with ticket renewal.
            return SSL_TICKET_RETURN_IGNORE_RENEW;
        }
        tls_impl->advance_replay_window();

        auto* state = static_cast<PeerVerifyState*>(
            SSL_get_ex_data(ssl, TlsContext::peer_verify_ex_data_index()));
        if (!state) {
            return SSL_TICKET_RETURN_IGNORE_RENEW;
        }

        state->ticket_peer = peer_id.value();
        // Single-use ticket consumed: always renew so honest clients receive a fresh ticket.
        return SSL_TICKET_RETURN_USE_RENEW;
    }
};

namespace {

int server_client_hello_cb(SSL* ssl, int* al, void* arg) {
    const auto* alpn_wire = static_cast<const std::vector<uint8_t>*>(arg);
    if (!alpn_wire || alpn_wire->empty()) {
        if (al) {
            *al = SSL_AD_NO_APPLICATION_PROTOCOL;
        }
        return SSL_CLIENT_HELLO_ERROR;
    }
    const unsigned char* ext = nullptr;
    size_t ext_len = 0;
    if (SSL_client_hello_get0_ext(
            ssl, TLSEXT_TYPE_application_layer_protocol_negotiation, &ext, &ext_len) != 1 ||
        ext == nullptr || ext_len == 0) {
        if (al) {
            *al = SSL_AD_NO_APPLICATION_PROTOCOL;
        }
        return SSL_CLIENT_HELLO_ERROR;
    }
    return SSL_CLIENT_HELLO_SUCCESS;
}

int server_alpn_select_cb(SSL* /*ssl*/,
                          const unsigned char** out,
                          unsigned char* outlen,
                          const unsigned char* in,
                          unsigned int inlen,
                          void* arg) {
    auto* impl = static_cast<const std::vector<uint8_t>*>(arg);
    if (!impl || impl->empty()) {
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    }
    unsigned char* chosen = nullptr;
    unsigned char chosen_len = 0;
    if (SSL_select_next_proto(&chosen,
                              &chosen_len,
                              impl->data(),
                              static_cast<unsigned int>(impl->size()),
                              in,
                              inlen) != OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_ALERT_FATAL;
    }
    *out = chosen;
    *outlen = chosen_len;
    return SSL_TLSEXT_ERR_OK;
}

Result<void, Error> configure_common_ssl_ctx(SSL_CTX* ctx,
                                             EVP_PKEY* local_key,
                                             KeyExchangeGroup kex_groups) {
    // 1. Pin TLS 1.3 ONLY (disable TLS 1.2 and below).
    if (SSL_CTX_set_min_proto_version(ctx, TLS1_3_VERSION) != 1 ||
        SSL_CTX_set_max_proto_version(ctx, TLS1_3_VERSION) != 1) {
        return make_err(Error("Failed to pin TLS 1.3: " + last_openssl_error()));
    }

    // 2. Enable RFC 7250 Raw Public Keys ONLY on both client and server cert_type extensions.
    const unsigned char rpk_only[] = {TLSEXT_cert_type_rpk};
    if (SSL_CTX_set1_client_cert_type(ctx, rpk_only, sizeof(rpk_only)) != 1 ||
        SSL_CTX_set1_server_cert_type(ctx, rpk_only, sizeof(rpk_only)) != 1) {
        return make_err(Error("Failed to enable RFC 7250 RPK cert types: " + last_openssl_error()));
    }

    // 3. Restrict signature algorithms strictly to Ed25519.
    if (SSL_CTX_set1_sigalgs_list(ctx, "ed25519") != 1) {
        return make_err(Error("SSL_CTX_set1_sigalgs_list(ed25519) failed: " +
                              last_openssl_error()));
    }

    // 4. Configure TLS 1.3 cipher suites ensuring TLS_AES_128_GCM_SHA256 is always available.
    if (SSL_CTX_set_ciphersuites(
            ctx, "TLS_AES_256_GCM_SHA384:TLS_CHACHA20_POLY1305_SHA256:TLS_AES_128_GCM_SHA256") !=
        1) {
        ERR_clear_error();
        if (SSL_CTX_set_ciphersuites(ctx, "TLS_AES_256_GCM_SHA384:TLS_AES_128_GCM_SHA256") != 1) {
            return make_err(Error("SSL_CTX_set_ciphersuites failed: " + last_openssl_error()));
        }
    }

    // 5. Configure key exchange groups (PQ hybrid default vs classical).
    std::string groups(key_exchange_groups_list(kex_groups));
    if (SSL_CTX_set1_groups_list(ctx, groups.c_str()) != 1) {
        return make_err(Error("SSL_CTX_set1_groups_list(" + groups + ") failed: " +
                              last_openssl_error()));
    }

    // 6. Load raw Ed25519 private key ONLY (no X.509 certificate).
    if (SSL_CTX_use_PrivateKey(ctx, local_key) != 1) {
        return make_err(Error("SSL_CTX_use_PrivateKey failed: " + last_openssl_error()));
    }

    // 7. Mutual authentication via strict Ed25519 RPK verification callback.
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
    SSL_CTX_set_cert_verify_callback(ctx, verify_peer_rpk_cb, nullptr);

    return Result<void, Error>::ok();
}

}  // namespace

TlsContext::TlsContext(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
TlsContext::~TlsContext() = default;
TlsContext::TlsContext(TlsContext&&) noexcept = default;
TlsContext& TlsContext::operator=(TlsContext&&) noexcept = default;

int TlsContext::peer_verify_ex_data_index() {
    static int idx = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    return idx;
}

int TlsContext::ticket_handler_ex_data_index() {
    static int idx = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    return idx;
}

int TlsContext::quic_version_ex_data_index() {
    static int idx = SSL_get_ex_new_index(0, nullptr, nullptr, nullptr, nullptr);
    return idx;
}

Result<std::vector<uint8_t>, Error> TlsContext::encode_alpn_wire(
    const std::vector<std::vector<uint8_t>>& alpns) {
    if (alpns.empty()) {
        return make_err(Error("ALPN list must not be empty"));
    }
    constexpr size_t kMaxAlpnWireBytes = 65535;
    std::vector<uint8_t> wire;
    for (const auto& alpn : alpns) {
        if (alpn.empty()) {
            return make_err(Error("ALPN entry must not be empty"));
        }
        if (alpn.size() > 255) {
            return make_err(Error("ALPN entry exceeds 255 bytes"));
        }
        if (kMaxAlpnWireBytes - wire.size() < 1 + alpn.size()) {
            return make_err(Error("Encoded ALPN list exceeds RFC 7301 65535-byte limit"));
        }
        wire.push_back(static_cast<uint8_t>(alpn.size()));
        wire.insert(wire.end(), alpn.begin(), alpn.end());
    }
    return wire;
}

Result<std::unique_ptr<TlsContext>, Error> TlsContext::create(TlsContextConfig config) {
    if (!ensure_ossl_initialized()) {
        return make_err(Error("ngtcp2_crypto_ossl_init failed"));
    }

    // Ensure OpenSSL ex_data indices are allocated up front.
    if (peer_verify_ex_data_index() < 0 || ticket_handler_ex_data_index() < 0 ||
        quic_version_ex_data_index() < 0) {
        return make_err(Error("Failed to allocate OpenSSL SSL ex_data index: " +
                              last_openssl_error()));
    }

    auto impl = std::make_unique<Impl>(config.max_tls_tickets);
    impl->local_id = config.secret_key.public_key();
    impl->key_exchange_groups = config.key_exchange_groups;
    impl->enable_0rtt = config.enable_0rtt;

    if (!config.server_alpns.empty()) {
        auto encoded = encode_alpn_wire(config.server_alpns);
        if (!encoded) {
            return make_err(encoded.error());
        }
        impl->server_alpn_wire = std::move(encoded.value());
    }

    const auto& seed = config.secret_key.to_bytes();
    UniquePkey pkey(
        EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, seed.data(), seed.size()));
    if (!pkey) {
        return make_err(Error("EVP_PKEY_new_raw_private_key(ED25519) failed: " +
                              last_openssl_error()));
    }

    // Create & configure Client SSL_CTX.
    impl->client_ctx.reset(SSL_CTX_new(TLS_client_method()));
    if (!impl->client_ctx) {
        return make_err(Error("Client SSL_CTX_new failed: " + last_openssl_error()));
    }
    if (auto r = configure_common_ssl_ctx(
            impl->client_ctx.get(), pkey.get(), config.key_exchange_groups);
        !r) {
        return make_err(r.error());
    }
    if (config.enable_0rtt) {
        SSL_CTX_set_session_cache_mode(impl->client_ctx.get(),
                                       SSL_SESS_CACHE_CLIENT | SSL_SESS_CACHE_NO_INTERNAL);
        SSL_CTX_sess_set_new_cb(impl->client_ctx.get(), client_new_session_cb);
    }

    // Create & configure Server SSL_CTX.
    impl->server_ctx.reset(SSL_CTX_new(TLS_server_method()));
    if (!impl->server_ctx) {
        return make_err(Error("Server SSL_CTX_new failed: " + last_openssl_error()));
    }
    if (auto r = configure_common_ssl_ctx(
            impl->server_ctx.get(), pkey.get(), config.key_exchange_groups);
        !r) {
        return make_err(r.error());
    }

    // Enforce mandatory RFC 9001 §8.1 ALPN extension presence on incoming ClientHello before
    // performing server key-signing or entering 0.5-RTT, and select ALPN from member-owned wire.
    SSL_CTX_set_client_hello_cb(
        impl->server_ctx.get(), server_client_hello_cb, &impl->server_alpn_wire);
    SSL_CTX_set_alpn_select_cb(
        impl->server_ctx.get(), server_alpn_select_cb, &impl->server_alpn_wire);

    // Session ID context is REQUIRED for TLS session resumption with client authentication.
    // OpenSSL allows up to SSL_MAX_SID_CTX_LENGTH (32) bytes.
    const auto& id_bytes = impl->local_id.as_bytes();
    static_assert(base::PublicKey::kLength <= SSL_MAX_SID_CTX_LENGTH);
    if (SSL_CTX_set_session_id_context(impl->server_ctx.get(),
                                       id_bytes.data(),
                                       static_cast<unsigned int>(id_bytes.size())) != 1) {
        return make_err(Error("SSL_CTX_set_session_id_context failed: " + last_openssl_error()));
    }

    // Disable OpenSSL's internal stateful session cache; resumption is strictly stateless via
    // our single-use ticket strike register (`Impl::consumed_tickets`).
    SSL_CTX_set_session_cache_mode(impl->server_ctx.get(), SSL_SESS_CACHE_OFF);

    if (config.enable_0rtt) {
        if (SSL_CTX_set_max_early_data(impl->server_ctx.get(), UINT32_MAX) != 1) {
            return make_err(Error("SSL_CTX_set_max_early_data failed: " + last_openssl_error()));
        }
        // OpenSSL's internal anti-replay only covers stateful session cache entries; single-use
        // 0-RTT anti-replay is enforced authoritatively by `Impl::consumed_tickets`.
        SSL_CTX_set_options(impl->server_ctx.get(), SSL_OP_NO_ANTI_REPLAY);
        if (SSL_CTX_set_session_ticket_cb(impl->server_ctx.get(),
                                          &Impl::server_gen_ticket_cb,
                                          &Impl::server_decrypt_ticket_cb,
                                          impl.get()) != 1) {
            return make_err(Error("SSL_CTX_set_session_ticket_cb failed: " + last_openssl_error()));
        }
    } else {
        if (SSL_CTX_set_max_early_data(impl->server_ctx.get(), 0) != 1) {
            return make_err(Error("SSL_CTX_set_max_early_data(0) failed: " + last_openssl_error()));
        }
        if (SSL_CTX_set_num_tickets(impl->server_ctx.get(), 0) != 1) {
            return make_err(Error("SSL_CTX_set_num_tickets(0) failed: " + last_openssl_error()));
        }
    }

    return std::unique_ptr<TlsContext>(new TlsContext(std::move(impl)));
}

Result<void, Error> TlsContext::set_server_alpns(const std::vector<std::vector<uint8_t>>& alpns) {
    if (alpns.empty()) {
        impl_->server_alpn_wire.clear();
        return Result<void, Error>::ok();
    }
    auto encoded = encode_alpn_wire(alpns);
    if (!encoded) {
        return make_err(encoded.error());
    }
    impl_->server_alpn_wire = std::move(encoded.value());
    return Result<void, Error>::ok();
}

const base::EndpointId& TlsContext::local_id() const noexcept {
    return impl_->local_id;
}

KeyExchangeGroup TlsContext::key_exchange_groups() const noexcept {
    return impl_->key_exchange_groups;
}

bool TlsContext::is_0rtt_enabled() const noexcept {
    return impl_->enable_0rtt;
}

SessionTicketStore& TlsContext::session_ticket_store() noexcept {
    return impl_->ticket_store;
}

const SessionTicketStore& TlsContext::session_ticket_store() const noexcept {
    return impl_->ticket_store;
}

ssl_ctx_st* TlsContext::raw_client_ctx() const noexcept {
    return impl_->client_ctx.get();
}

ssl_ctx_st* TlsContext::raw_server_ctx() const noexcept {
    return impl_->server_ctx.get();
}

Result<std::vector<uint8_t>, Error> TlsContext::export_keying_material(
    ssl_st* ssl,
    std::string_view label,
    std::span<const uint8_t> context,
    size_t out_len) {
    if (!ssl) {
        return make_err(Error("Cannot export keying material: SSL session is null"));
    }
    std::vector<uint8_t> out(out_len);
    if (out_len == 0) {
        return out;
    }
    static constexpr uint8_t kEmptyCtx = 0;
    const unsigned char* ctx_ptr = context.empty() ? &kEmptyCtx : context.data();
    if (SSL_export_keying_material(ssl,
                                   out.data(),
                                   out.size(),
                                   label.data(),
                                   label.size(),
                                   ctx_ptr,
                                   context.size(),
                                   /*use_context=*/1) != 1) {
        return make_err(Error("SSL_export_keying_material failed: " + last_openssl_error()));
    }
    return out;
}

}  // namespace iroh::quic
