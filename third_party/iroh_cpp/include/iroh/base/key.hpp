#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "iroh/base/postcard.hpp"
#include "iroh/base/result.hpp"

namespace iroh::base {

enum class KeyParsingErrorKind {
    FailedToDecodeHex,
    FailedToDecodeBase32,
    InvalidLength,
    InvalidKeyData,
};

struct KeyParsingError {
    KeyParsingErrorKind kind;
    std::string message;

    bool operator==(const KeyParsingError& other) const = default;
};

struct SignatureParsingError {
    std::string message;

    bool operator==(const SignatureParsingError& other) const = default;
};

struct SignatureError {
    std::string message;

    bool operator==(const SignatureError& other) const = default;
};

/// Ed25519 64-byte signature.
class Signature {
public:
    static constexpr size_t kLength = 64;

    Signature() = default;

    [[nodiscard]] static Signature from_bytes(std::span<const uint8_t, kLength> bytes);
    [[nodiscard]] static Result<Signature, SignatureParsingError> try_from(
        std::span<const uint8_t> bytes);

    [[nodiscard]] const std::array<uint8_t, kLength>& to_bytes() const noexcept { return bytes_; }
    [[nodiscard]] std::span<const uint8_t, kLength> as_span() const noexcept { return bytes_; }
    [[nodiscard]] std::string to_string() const;

    // Postcard serialization: 64 raw bytes (no length prefix, matching iroh-base).
    void encode_postcard(PostcardEncoder& enc) const;
    [[nodiscard]] static Result<Signature, PostcardError> decode_postcard(PostcardDecoder& dec);

    auto operator<=>(const Signature& other) const = default;

private:
    explicit Signature(std::array<uint8_t, kLength> bytes) : bytes_(bytes) {}
    std::array<uint8_t, kLength> bytes_{};
};

/// Ed25519 public key (compressed Edwards Y coordinate, validated on construction).
class PublicKey {
public:
    static constexpr size_t kLength = 32;
    static constexpr size_t kSpkiDerLength = 44;

    /// Constant 12-byte ASN.1 DER SubjectPublicKeyInfo header for id-Ed25519 (RFC 8410).
    static constexpr std::array<uint8_t, 12> kEd25519SpkiPrefix = {
        0x30, 0x2a, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70, 0x03, 0x21, 0x00};

    PublicKey() = default;

    /// Validates that `bytes` decompresses to a valid Edwards25519 curve point.
    [[nodiscard]] static Result<PublicKey, KeyParsingError> from_bytes(
        std::span<const uint8_t, kLength> bytes);

    /// Validates length (32) and Edwards25519 curve decompression.
    [[nodiscard]] static Result<PublicKey, KeyParsingError> try_from(
        std::span<const uint8_t> bytes);

    /// Parses from 64-char lowercase hex or unpadded base32 (case-insensitive).
    [[nodiscard]] static Result<PublicKey, KeyParsingError> from_str(std::string_view s);

    /// Parses from 52-char z-base-32 encoding (used by Pkarr and DNS).
    [[nodiscard]] static Result<PublicKey, KeyParsingError> from_z32(std::string_view s);

    /// Parses from exact 44-byte Ed25519 SubjectPublicKeyInfo DER (RFC 7250 RPK).
    [[nodiscard]] static Result<PublicKey, KeyParsingError> from_spki_der(
        std::span<const uint8_t> der);

    [[nodiscard]] const std::array<uint8_t, kLength>& as_bytes() const noexcept { return bytes_; }
    [[nodiscard]] std::span<const uint8_t, kLength> as_span() const noexcept { return bytes_; }

    /// 64-char lowercase hex string.
    [[nodiscard]] std::string to_string() const;

    /// First 5 bytes as 10-char lowercase hex string.
    [[nodiscard]] std::string fmt_short() const;

    /// 52-char z-base-32 encoding.
    [[nodiscard]] std::string to_z32() const;

    /// 44-byte Ed25519 SubjectPublicKeyInfo DER (`kEd25519SpkiPrefix` + 32B key).
    [[nodiscard]] std::array<uint8_t, kSpkiDerLength> to_spki_der() const noexcept;

    /// Strict Ed25519 signature verification (matches `ed25519-dalek::VerifyingKey::verify_strict`):
    /// rejects non-canonical S >= L, small-order public keys A, and small-order R points.
    [[nodiscard]] Result<void, SignatureError> verify(std::span<const uint8_t> message,
                                                      const Signature& signature) const;

    /// Returns true iff this public key is a small-order (torsion) point ([8]P == identity)
    /// or fails canonical Edwards25519 point decompression.
    [[nodiscard]] bool is_small_order() const noexcept;

    // Postcard serialization: 32 raw bytes (no length prefix).
    void encode_postcard(PostcardEncoder& enc) const;
    [[nodiscard]] static Result<PublicKey, PostcardError> decode_postcard(PostcardDecoder& dec);

    auto operator<=>(const PublicKey& other) const = default;

private:
    friend class SecretKey;
    explicit PublicKey(std::array<uint8_t, kLength> bytes) : bytes_(bytes) {}
    std::array<uint8_t, kLength> bytes_{};
};

/// An endpoint's cryptographic identity (alias for PublicKey, matching iroh-base).
using EndpointId = PublicKey;

/// Ed25519 secret key (32-byte seed, securely zeroized via OPENSSL_cleanse on destruction).
class SecretKey {
public:
    static constexpr size_t kLength = 32;

    SecretKey();
    ~SecretKey();

    SecretKey(const SecretKey& other);
    SecretKey& operator=(const SecretKey& other);
    SecretKey(SecretKey&& other) noexcept;
    SecretKey& operator=(SecretKey&& other) noexcept;

    /// Generates a new random secret key using OpenSSL CSPRNG (RAND_bytes).
    [[nodiscard]] static SecretKey generate();

    /// Constructs from a 32-byte seed.
    [[nodiscard]] static SecretKey from_bytes(std::span<const uint8_t, kLength> bytes);

    /// Constructs from a byte slice (must be exactly 32 bytes).
    [[nodiscard]] static Result<SecretKey, KeyParsingError> try_from(
        std::span<const uint8_t> bytes);

    /// Parses from 64-char lowercase hex or unpadded base32 (case-insensitive).
    [[nodiscard]] static Result<SecretKey, KeyParsingError> from_str(std::string_view s);

    [[nodiscard]] const std::array<uint8_t, kLength>& to_bytes() const noexcept { return seed_; }
    [[nodiscard]] PublicKey public_key() const;
    [[nodiscard]] Signature sign(std::span<const uint8_t> message) const;

    bool operator==(const SecretKey& other) const noexcept;

private:
    explicit SecretKey(const std::array<uint8_t, kLength>& seed) noexcept : seed_(seed) {}
    void zeroize() noexcept;

    std::array<uint8_t, kLength> seed_{};
};

std::ostream& operator<<(std::ostream& os, const PublicKey& key);
std::ostream& operator<<(std::ostream& os, const Signature& sig);

// nlohmann::json ADL serialization (PublicKey <-> 64-char hex string).
void to_json(nlohmann::json& j, const PublicKey& key);
[[nodiscard]] Result<PublicKey, KeyParsingError> public_key_from_json(const nlohmann::json& j);

}  // namespace iroh::base

namespace std {
template <>
struct hash<iroh::base::PublicKey> {
    size_t operator()(const iroh::base::PublicKey& key) const noexcept {
        // FNV-1a over 32 bytes (already uniform Ed25519 key bytes).
        uint64_t h = 14695981039346656037ULL;
        for (uint8_t b : key.as_bytes()) {
            h ^= static_cast<uint64_t>(b);
            h *= 1099511628211ULL;
        }
        return static_cast<size_t>(h);
    }
};
}  // namespace std
