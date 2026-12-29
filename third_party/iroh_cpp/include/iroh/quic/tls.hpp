#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/key.hpp"
#include "iroh/base/result.hpp"

// Forward-declare OpenSSL opaque structs to keep public headers free of OpenSSL macros.
struct ssl_ctx_st;
struct ssl_st;
struct ssl_session_st;

namespace iroh::quic {

/// Suffix for local-only synthetic SNI/session-bucket names (`<base32_dnssec(id)>.iroh.invalid`).
/// Never sent on the wire as a TLS SNI extension.
inline constexpr std::string_view kIrohInvalidSuffix = ".iroh.invalid";

/// Default maximum number of TLS 1.3 session tickets cached for 0-RTT resumption (8 * 32 = 256).
inline constexpr size_t kDefaultMaxTlsTickets = 8 * 32;

/// Maximum number of cached TLS 1.3 session tickets retained per remote EndpointId bucket.
inline constexpr size_t kDefaultMaxTicketsPerPeer = 8;

/// RFC 7250 Raw Public Key certificate type identifier (`TLSEXT_cert_type_rpk`).
inline constexpr int kTlsCertTypeRawPublicKey = 2;

/// Encodes an EndpointId as its local-only synthetic domain name:
/// `<BASE32_DNSSEC(endpoint_id)>.iroh.invalid`.
///
/// Used solely as a local bucket key for 0-RTT session tickets; NEVER transmitted on the wire.
[[nodiscard]] std::string encode_sni_name(const base::EndpointId& endpoint_id);

/// Decodes a `<BASE32_DNSSEC(endpoint_id)>.iroh.invalid` local bucket name back to an EndpointId.
/// Returns `std::nullopt` on malformed names, wrong suffix, bad encoding, or invalid Ed25519 key.
[[nodiscard]] std::optional<base::EndpointId> decode_sni_name(std::string_view name);

/// Key exchange group preferences matching `iroh` v1.7.0.
enum class KeyExchangeGroup {
    /// Post-quantum hybrid preference: `X25519MLKEM768:X25519:P-256:P-384` (DEFAULT).
    PostQuantumHybrid,
    /// Classical ECDHE preference: `X25519:P-256:P-384`.
    Classical,
};

/// Returns the OpenSSL `SSL_CTX_set1_groups_list` string for `group`.
[[nodiscard]] std::string_view key_exchange_groups_list(KeyExchangeGroup group) noexcept;

/// Cached TLS 1.3 0-RTT session ticket entry (opaque OpenSSL SSL_SESSION + QUIC 0-RTT params).
struct CachedSessionTicket {
    std::string bucket_name;
    std::vector<uint8_t> alpn;
    std::vector<uint8_t> quic_0rtt_transport_params;
    /// Reference-counted OpenSSL `SSL_SESSION*` managed by an internal deleter.
    std::shared_ptr<ssl_session_st> session;
};

/// LRU cache of TLS 1.3 session tickets for 0-RTT connection establishment, keyed by
/// EndpointId / local synthetic SNI bucket name (`<BASE32_DNSSEC(id)>.iroh.invalid`).
class SessionTicketStore {
public:
    explicit SessionTicketStore(size_t max_tickets = kDefaultMaxTlsTickets);
    ~SessionTicketStore();

    SessionTicketStore(const SessionTicketStore&) = delete;
    SessionTicketStore& operator=(const SessionTicketStore&) = delete;
    SessionTicketStore(SessionTicketStore&&) noexcept;
    SessionTicketStore& operator=(SessionTicketStore&&) noexcept;

    /// Inserts a ticket into the bucket for `endpoint_id`, evicting the LRU ticket globally
    /// if `size() >= capacity()`.
    void put(const base::EndpointId& endpoint_id, CachedSessionTicket ticket);

    /// Inserts a ticket into the bucket identified by `bucket_name` (`encode_sni_name(...)`).
    void put_by_bucket(const std::string& bucket_name, CachedSessionTicket ticket);

    /// Pops and returns the most recent ticket for `endpoint_id` matching one of `alpns`
    /// (or any ticket for `endpoint_id` if `alpns` is empty).
    [[nodiscard]] std::optional<CachedSessionTicket> take(
        const base::EndpointId& endpoint_id,
        const std::vector<std::vector<uint8_t>>& alpns = {});

    /// Pops and returns a ticket by bucket name (`encode_sni_name(endpoint_id)`).
    [[nodiscard]] std::optional<CachedSessionTicket> take_by_bucket(
        const std::string& bucket_name,
        const std::vector<std::vector<uint8_t>>& alpns = {});

    /// Returns true if at least one ticket is currently cached for `endpoint_id`
    /// (optionally filtered by matching ALPNs).
    [[nodiscard]] bool has_ticket(
        const base::EndpointId& endpoint_id,
        const std::vector<std::vector<uint8_t>>& alpns = {}) const;

    /// Removes all cached tickets for `endpoint_id`.
    void remove_bucket(const base::EndpointId& endpoint_id);

    /// Total number of cached tickets across all buckets.
    [[nodiscard]] size_t size() const noexcept;

    /// Maximum global ticket capacity.
    [[nodiscard]] size_t capacity() const noexcept;

    /// Removes all cached tickets.
    void clear();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// Per-connection peer RPK verification and resumption state attached to an OpenSSL `SSL*`.
struct PeerVerifyState {
    /// On clients: the exact EndpointId we expect the server's Ed25519 RPK to match.
    /// On servers: `std::nullopt` (accept any valid Ed25519 RPK and record it in `verified_peer`).
    std::optional<base::EndpointId> expected_peer;
    /// Populated once the peer's Ed25519 RPK (or accepted resumed session) has been verified.
    std::optional<base::EndpointId> verified_peer;
    /// True ONLY when `verify_peer_rpk_cb` executed and succeeded on a full handshake.
    bool full_rpk_verified = false;
    /// Server-side client EndpointId recovered from a decrypted session ticket (used ONLY if
    /// OpenSSL actually accepts PSK resumption, i.e., `SSL_session_reused(ssl) == 1`).
    std::optional<base::EndpointId> ticket_peer;
    /// True if peer RPK verification explicitly failed.
    bool rejected = false;
    /// Human-readable reason if rejected.
    std::string reject_reason;
};

/// Configuration options for constructing a `TlsContext`.
struct TlsContextConfig {
    /// Local Ed25519 identity keypair.
    base::SecretKey secret_key;
    /// Supported server ALPN protocols (in server preference order). May be empty for client-only.
    std::vector<std::vector<uint8_t>> server_alpns;
    /// Key exchange group preference (default: PostQuantumHybrid `X25519MLKEM768:X25519:P-256:P-384`).
    KeyExchangeGroup key_exchange_groups = KeyExchangeGroup::PostQuantumHybrid;
    /// Enable TLS 1.3 0-RTT early data on client and server.
    bool enable_0rtt = true;
    /// Maximum cached client session tickets in the built-in `SessionTicketStore`.
    size_t max_tls_tickets = kDefaultMaxTlsTickets;
};

/// Encapsulates OpenSSL 4.1.1 client & server `SSL_CTX` configured strictly for iroh:
/// - TLS 1.3 ONLY (TLS 1.2 disabled)
/// - RFC 7250 Raw Public Keys ONLY (no X.509 certificates; client_cert_type=2 & server_cert_type=2)
/// - Ed25519 signature algorithm ONLY
/// - Mutual authentication (`SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT`)
/// - SNI disabled on the wire
/// - Member-owned ALPN wire buffer (safe lifetime past ALPN callback)
/// - 0-RTT early data & per-EndpointId `SessionTicketStore`
class TlsContext {
public:
    ~TlsContext();

    TlsContext(const TlsContext&) = delete;
    TlsContext& operator=(const TlsContext&) = delete;
    TlsContext(TlsContext&&) noexcept;
    TlsContext& operator=(TlsContext&&) noexcept;

    /// Creates and configures a new `TlsContext`.
    [[nodiscard]] static Result<std::unique_ptr<TlsContext>, Error> create(TlsContextConfig config);

    /// Encodes a list of ALPN protocol byte strings into RFC 7301 length-prefixed wire format.
    /// Rejects empty lists, empty individual ALPNs, or ALPNs > 255 bytes.
    [[nodiscard]] static Result<std::vector<uint8_t>, Error> encode_alpn_wire(
        const std::vector<std::vector<uint8_t>>& alpns);

    /// Updates the server's supported ALPN list (rebuilds the member-owned ALPN wire buffer).
    [[nodiscard]] Result<void, Error> set_server_alpns(
        const std::vector<std::vector<uint8_t>>& alpns);

    [[nodiscard]] const base::EndpointId& local_id() const noexcept;
    [[nodiscard]] KeyExchangeGroup key_exchange_groups() const noexcept;
    [[nodiscard]] bool is_0rtt_enabled() const noexcept;

    [[nodiscard]] SessionTicketStore& session_ticket_store() noexcept;
    [[nodiscard]] const SessionTicketStore& session_ticket_store() const noexcept;

    /// Returns raw OpenSSL `SSL_CTX*` handles (for internal QUIC wiring and low-level TLS tests).
    [[nodiscard]] ssl_ctx_st* raw_client_ctx() const noexcept;
    [[nodiscard]] ssl_ctx_st* raw_server_ctx() const noexcept;

    /// Returns the OpenSSL `SSL_set_ex_data` index storing `PeerVerifyState*`.
    [[nodiscard]] static int peer_verify_ex_data_index();

    /// Returns the OpenSSL `SSL_set_ex_data` index storing the client's `NewTicketCallback*`.
    [[nodiscard]] static int ticket_handler_ex_data_index();

    /// Returns the OpenSSL `SSL_set_ex_data` index storing server QUIC version (`uint32_t`).
    [[nodiscard]] static int quic_version_ex_data_index();

    /// Exports TLS 1.3 keying material (RFC 5705 / RFC 8446 §7.5) from an established `SSL*`.
    [[nodiscard]] static Result<std::vector<uint8_t>, Error> export_keying_material(
        ssl_st* ssl,
        std::string_view label,
        std::span<const uint8_t> context,
        size_t out_len);

private:
    struct Impl;
    explicit TlsContext(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

}  // namespace iroh::quic
