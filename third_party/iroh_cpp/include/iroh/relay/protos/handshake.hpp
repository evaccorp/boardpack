#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/base/result.hpp"
#include "iroh/relay/protos/common.hpp"

namespace iroh::relay {

/// Domain separation string for v1/v2 `ServerChallenge` signature derivation.
inline constexpr std::string_view kDomainSepChallengeV1 =
    "iroh-relay handshake v1 challenge signature";

/// Domain separation string for v3 URL-bound `ServerChallenge` signature derivation.
inline constexpr std::string_view kDomainSepChallengeV3 =
    "iroh-relay handshake v3 challenge signature";

/// Domain separation label for RFC 5705 TLS keying material export (`KeyMaterialClientAuth`).
inline constexpr std::string_view kDomainSepTlsExportLabel = "iroh-relay handshake v1";

inline constexpr size_t kChallengeLength = 16;
inline constexpr size_t kClientAuthPostcardLength = 97;           // 32B pk + 1B 0x40 + 64B sig
inline constexpr size_t kClientAuthFrameLength = 98;              // 1B tag 0x01 + 97B postcard
inline constexpr size_t kKeyMaterialClientAuthPostcardLength = 113;  // 32B + 1B + 64B + 16B

/// Abstract interface for RFC 5705 TLS keying material export (matches Rust `ExportKeyingMaterial`).
class KeyingMaterialExporter {
public:
    virtual ~KeyingMaterialExporter() = default;

    /// Exports `out_len` bytes of TLS keying material for `label` and optional `context`.
    /// Returns `std::nullopt` if unavailable (e.g. plain TCP or browser WebSocket).
    [[nodiscard]] virtual std::optional<std::vector<uint8_t>> export_keying_material(
        size_t out_len,
        std::span<const uint8_t> label,
        std::optional<std::span<const uint8_t>> context) const = 0;
};

enum class HandshakeErrorKind {
    UnexpectedEnd,
    FrameType,
    ServerDeniedAuth,
    UnexpectedFrameType,
    Deserialization,
    ClientAuthHeaderInvalid,
    InvalidState,
};

struct HandshakeError {
    HandshakeErrorKind kind;
    std::string message;
    std::string denial_reason;
    std::optional<FrameType> got_frame_type;
    std::vector<FrameType> expected_frame_types;

    bool operator==(const HandshakeError& other) const = default;
};

enum class VerificationErrorKind {
    NoKeyingMaterial,
    MismatchedSuffix,
    SignatureInvalid,
};

struct VerificationError {
    VerificationErrorKind kind;
    std::string message;
    std::array<uint8_t, 16> expected_suffix{};
    std::array<uint8_t, 16> actual_suffix{};

    bool operator==(const VerificationError& other) const = default;
};

enum class AuthMechanism {
    SignedChallenge,
    SignedKeyMaterial,
};

struct AccessDecision {
    bool allow = true;
    std::optional<std::string> deny_reason;

    [[nodiscard]] static AccessDecision allow_access() { return AccessDecision{true, std::nullopt}; }
    [[nodiscard]] static AccessDecision deny_access(
        std::optional<std::string> reason = std::nullopt) {
        return AccessDecision{false, std::move(reason)};
    }
};

/// Server challenge frame: wire `[0x00][16B challenge]` (17 bytes).
struct ServerChallenge {
    std::array<uint8_t, kChallengeLength> challenge{};

    /// Generates a cryptographically random 16-byte challenge via OpenSSL `RAND_bytes`.
    /// Fails closed (aborts) if the CSPRNG fails.
    [[nodiscard]] static ServerChallenge generate();

    /// Fallible variant returning `Err(HandshakeErrorKind::InvalidState)` on CSPRNG failure.
    [[nodiscard]] static Result<ServerChallenge, HandshakeError> try_generate();

    [[nodiscard]] static ServerChallenge from_bytes(
        std::array<uint8_t, kChallengeLength> bytes) noexcept {
        return ServerChallenge{bytes};
    }

    /// Computes the 32-byte BLAKE3 derived key to sign/verify.
    /// - `canonical_relay_url == nullopt`: v1/v2 `derive_key(kDomainSepChallengeV1, challenge)`
    /// - `canonical_relay_url == Some(url)`: v3 `derive_key(kDomainSepChallengeV3)` over `challenge || url`
    [[nodiscard]] std::array<uint8_t, 32> message_to_sign(
        std::optional<std::string_view> canonical_relay_url = std::nullopt) const;

    [[nodiscard]] std::vector<uint8_t> encode_postcard() const;
    [[nodiscard]] std::vector<uint8_t> encode_frame() const;

    [[nodiscard]] static Result<ServerChallenge, HandshakeError> decode_payload(
        std::span<const uint8_t> payload);
    [[nodiscard]] static Result<ServerChallenge, HandshakeError> decode_frame(
        std::span<const uint8_t> frame);

    bool operator==(const ServerChallenge& other) const = default;
};

/// Client authentication frame: wire `[0x01][32B pk][0x40][64B sig]` (98 bytes exact).
struct ClientAuth {
    base::PublicKey public_key;
    base::Signature signature;

    [[nodiscard]] static ClientAuth create(
        const base::SecretKey& secret_key,
        const ServerChallenge& challenge,
        std::optional<std::string_view> canonical_relay_url = std::nullopt);

    [[nodiscard]] Result<void, VerificationError> verify(
        const ServerChallenge& challenge,
        std::optional<std::string_view> canonical_relay_url = std::nullopt) const;

    /// Postcard encoding: `[32B pk][0x40][64B sig]` (97 bytes exact).
    [[nodiscard]] std::vector<uint8_t> encode_postcard() const;

    /// Full frame encoding: `[0x01][32B pk][0x40][64B sig]` (98 bytes exact).
    [[nodiscard]] std::vector<uint8_t> encode_frame() const;

    [[nodiscard]] static Result<ClientAuth, HandshakeError> decode_postcard(
        std::span<const uint8_t> payload);
    [[nodiscard]] static Result<ClientAuth, HandshakeError> decode_frame(
        std::span<const uint8_t> frame);

    bool operator==(const ClientAuth& other) const = default;
};

/// 0-RTT TLS key-material client authentication sent in `x-iroh-relay-client-auth-v1` header.
/// Postcard encoding: `[32B pk][0x40][64B sig][16B suffix]` (113 bytes exact), `BASE64URL_NOPAD`.
struct KeyMaterialClientAuth {
    base::PublicKey public_key;
    base::Signature signature;
    std::array<uint8_t, 16> key_material_suffix{};

    [[nodiscard]] static std::optional<KeyMaterialClientAuth> create(
        const base::SecretKey& secret_key, const KeyingMaterialExporter& exporter);

    [[nodiscard]] Result<void, VerificationError> verify(
        const KeyingMaterialExporter& exporter) const;

    [[nodiscard]] std::vector<uint8_t> encode_postcard() const;
    [[nodiscard]] static Result<KeyMaterialClientAuth, HandshakeError> decode_postcard(
        std::span<const uint8_t> bytes);

    /// Encodes postcard bytes as `BASE64URL_NOPAD` for `x-iroh-relay-client-auth-v1`.
    [[nodiscard]] std::string to_header_value() const;

    /// Decodes a `BASE64URL_NOPAD` `x-iroh-relay-client-auth-v1` header value.
    [[nodiscard]] static Result<KeyMaterialClientAuth, HandshakeError> from_header_value(
        std::string_view header_value);

    bool operator==(const KeyMaterialClientAuth& other) const = default;
};

/// Server confirmation frame: wire `[0x02]` (1 byte exact).
struct ServerConfirmsAuth {
    [[nodiscard]] std::vector<uint8_t> encode_frame() const;
    [[nodiscard]] static Result<ServerConfirmsAuth, HandshakeError> decode_payload(
        std::span<const uint8_t> payload);
    [[nodiscard]] static Result<ServerConfirmsAuth, HandshakeError> decode_frame(
        std::span<const uint8_t> frame);

    bool operator==(const ServerConfirmsAuth& other) const = default;
};

/// Server denial frame: wire `[0x03][uleb128 len][utf8 reason]`.
struct ServerDeniesAuth {
    std::string reason;

    [[nodiscard]] std::vector<uint8_t> encode_frame() const;
    [[nodiscard]] static Result<ServerDeniesAuth, HandshakeError> decode_payload(
        std::span<const uint8_t> payload);
    [[nodiscard]] static Result<ServerDeniesAuth, HandshakeError> decode_frame(
        std::span<const uint8_t> frame);

    bool operator==(const ServerDeniesAuth& other) const = default;
};

enum class InvalidRelayUrlsKind {
    Empty,
    Unsupported,
};

struct InvalidRelayUrls {
    InvalidRelayUrlsKind kind;
    std::string message;
    std::optional<base::RelayUrl> unsupported_url;

    bool operator==(const InvalidRelayUrls& other) const = default;
};

/// Non-empty deduplicated set of canonical URLs accepted by a v3 relay server.
class RelayUrls {
public:
    [[nodiscard]] static Result<RelayUrls, InvalidRelayUrls> create(
        std::span<const base::RelayUrl> urls);
    [[nodiscard]] static Result<RelayUrls, InvalidRelayUrls> parse(
        std::span<const std::string_view> urls);

    [[nodiscard]] const std::vector<std::string>& canonical_urls() const noexcept { return urls_; }

    /// Verifies that `client_auth` signed `challenge` for at least one URL in this set.
    [[nodiscard]] Result<void, VerificationError> verify(const ClientAuth& client_auth,
                                                         const ServerChallenge& challenge) const;

    bool operator==(const RelayUrls& other) const = default;

private:
    explicit RelayUrls(std::vector<std::string> urls) : urls_(std::move(urls)) {}
    std::vector<std::string> urls_;
};

/// Result of authenticating a client on the server side (must still call `authorize`).
struct SuccessfulAuthentication {
    base::PublicKey client_key;
    AuthMechanism mechanism = AuthMechanism::SignedChallenge;

    bool operator==(const SuccessfulAuthentication& other) const = default;
};

/// Sans-I/O client-side relay authentication handshake state machine.
class ClientHandshake {
public:
    enum class State {
        AwaitingChallengeOrResponse,
        AwaitingConfirmation,
        Completed,
        Failed,
    };

    /// `canonical_relay_url` must be set for `ProtocolVersion::V3` and `std::nullopt` for V1/V2.
    ClientHandshake(base::SecretKey secret_key,
                    std::optional<std::string> canonical_relay_url = std::nullopt);

    /// Feeds the next incoming binary WebSocket frame from the server.
    /// Returns an optional `ClientAuth` frame to send back to the server.
    /// When `is_complete()` becomes true, the handshake succeeded.
    [[nodiscard]] Result<std::optional<std::vector<uint8_t>>, HandshakeError> on_frame(
        std::span<const uint8_t> frame);

    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] bool is_complete() const noexcept { return state_ == State::Completed; }
    [[nodiscard]] bool is_failed() const noexcept { return state_ == State::Failed; }
    [[nodiscard]] bool did_sign_challenge() const noexcept { return signed_challenge_; }

private:
    base::SecretKey secret_key_;
    std::optional<std::string> canonical_relay_url_;
    State state_ = State::AwaitingChallengeOrResponse;
    bool signed_challenge_ = false;
};

/// Sans-I/O server-side relay authentication & authorization handshake state machine.
class ServerHandshake {
public:
    enum class State {
        Initial,
        AwaitingClientAuth,
        Authenticated,
        Completed,
        Failed,
    };

    struct StartResult {
        std::optional<std::vector<uint8_t>> outgoing_frame;
        std::optional<SuccessfulAuthentication> authenticated;
    };

    struct AuthorizeResult {
        bool allowed = false;
        std::vector<uint8_t> outgoing_frame;
        base::PublicKey client_key;
        AuthMechanism mechanism = AuthMechanism::SignedChallenge;
        std::string deny_reason;
    };

    /// Pass `relay_urls` for `ProtocolVersion::V3`, or `std::nullopt` for V1/V2.
    explicit ServerHandshake(std::optional<RelayUrls> relay_urls = std::nullopt);

    /// Starts the server handshake, checking an optional `x-iroh-relay-client-auth-v1` header
    /// first and falling back to emitting a `ServerChallenge` frame if absent or verification fails.
    [[nodiscard]] Result<StartResult, HandshakeError> start(
        std::optional<std::string_view> client_auth_header = std::nullopt,
        const KeyingMaterialExporter* exporter = nullptr,
        std::optional<std::array<uint8_t, kChallengeLength>> deterministic_challenge = std::nullopt);

    /// Feeds the client's `ClientAuth` frame. If verification fails, populates `out_denial_frame`
    /// with a `ServerDeniesAuth` wire frame to transmit and returns `ServerDeniedAuth`.
    [[nodiscard]] Result<SuccessfulAuthentication, HandshakeError> on_client_frame(
        std::span<const uint8_t> frame,
        std::optional<std::vector<uint8_t>>& out_denial_frame);

    /// Completes authorization after authentication succeeded, returning the `ServerConfirmsAuth`
    /// or `ServerDeniesAuth` wire frame to transmit.
    [[nodiscard]] Result<AuthorizeResult, HandshakeError> authorize(const AccessDecision& decision);

    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] bool is_complete() const noexcept { return state_ == State::Completed; }
    [[nodiscard]] bool is_failed() const noexcept { return state_ == State::Failed; }

private:
    std::optional<RelayUrls> relay_urls_;
    State state_ = State::Initial;
    std::optional<ServerChallenge> challenge_;
    std::optional<SuccessfulAuthentication> authenticated_;
};

namespace protos::handshake {
using ::iroh::relay::AccessDecision;
using ::iroh::relay::AuthMechanism;
using ::iroh::relay::ClientAuth;
using ::iroh::relay::ClientHandshake;
using ::iroh::relay::HandshakeError;
using ::iroh::relay::HandshakeErrorKind;
using ::iroh::relay::InvalidRelayUrls;
using ::iroh::relay::InvalidRelayUrlsKind;
using ::iroh::relay::KeyMaterialClientAuth;
using ::iroh::relay::KeyingMaterialExporter;
using ::iroh::relay::RelayUrls;
using ::iroh::relay::ServerChallenge;
using ::iroh::relay::ServerConfirmsAuth;
using ::iroh::relay::ServerDeniesAuth;
using ::iroh::relay::ServerHandshake;
using ::iroh::relay::SuccessfulAuthentication;
using ::iroh::relay::VerificationError;
using ::iroh::relay::VerificationErrorKind;
using ::iroh::relay::kChallengeLength;
using ::iroh::relay::kClientAuthFrameLength;
using ::iroh::relay::kClientAuthPostcardLength;
using ::iroh::relay::kDomainSepChallengeV1;
using ::iroh::relay::kDomainSepChallengeV3;
using ::iroh::relay::kDomainSepTlsExportLabel;
using ::iroh::relay::kKeyMaterialClientAuthPostcardLength;
}  // namespace protos::handshake

}  // namespace iroh::relay
