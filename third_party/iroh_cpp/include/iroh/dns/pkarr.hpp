#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "iroh/base/key.hpp"
#include "iroh/base/result.hpp"
#include "iroh/dns/dns_wire.hpp"

namespace iroh::dns {

/// Total header size of a Pkarr SignedPacket: 32B pubkey + 64B signature + 8B timestamp.
inline constexpr size_t kPkarrHeaderSize = 104;

/// Maximum total size of a serialized Pkarr SignedPacket (104B header + 1000B DNS packet).
inline constexpr size_t kMaxSignedPacketSize = kPkarrHeaderSize + kMaxDnsPacketSize;

/// Strictly monotonic UNIX timestamp in microseconds (used as BEP-44 `seq`).
class Timestamp {
public:
    constexpr Timestamp() noexcept = default;
    constexpr explicit Timestamp(uint64_t micros) noexcept : micros_(micros) {}

    /// Returns a strictly monotonic timestamp (never decreases or repeats across calls).
    [[nodiscard]] static Timestamp now() noexcept;

    [[nodiscard]] static constexpr Timestamp from_micros(uint64_t micros) noexcept {
        return Timestamp(micros);
    }
    [[nodiscard]] constexpr uint64_t as_micros() const noexcept { return micros_; }

    [[nodiscard]] std::array<uint8_t, 8> to_be_bytes() const noexcept;
    [[nodiscard]] static Timestamp from_be_bytes(std::span<const uint8_t, 8> bytes) noexcept;

    auto operator<=>(const Timestamp& other) const = default;

private:
    uint64_t micros_ = 0;
};

enum class SignedPacketBuildErrorKind {
    PacketTooLarge,
    DnsError,
};

struct SignedPacketBuildError {
    SignedPacketBuildErrorKind kind;
    std::string message;

    bool operator==(const SignedPacketBuildError& other) const = default;
};

enum class SignedPacketVerifyErrorKind {
    TooShort,
    TooLarge,
    SignatureError,
    DnsError,
    InvalidKey,
    InvalidTimestamp,
};

struct SignedPacketVerifyError {
    SignedPacketVerifyErrorKind kind;
    std::string message;

    bool operator==(const SignedPacketVerifyError& other) const = default;
};

/// Constructs the BEP-44 signable byte sequence:
/// `"3:seqi" + decimal(timestamp) + "e1:v" + decimal(v.size()) + ":" + v`.
[[nodiscard]] std::vector<uint8_t> bep44_signable(uint64_t timestamp,
                                                  std::span<const uint8_t> encoded_dns);

/// Normalizes a DNS name relative to the pkarr origin (z-base-32 public key).
[[nodiscard]] std::string normalize_pkarr_name(std::string_view origin, std::string_view name);

/// A signed DNS packet in the Pkarr wire format:
/// `<32B pubkey><64B Ed25519 signature><8B BE timestamp><DNS wire packet (<=1000B)>`.
class SignedPacket {
public:
    static constexpr size_t kMaxBytes = kMaxSignedPacketSize;

    SignedPacket() = default;

    /// Creates a signed packet containing TXT records under `name` (e.g. `"_iroh"`).
    /// Pass `timestamp_override` only for deterministic tests; defaults to `Timestamp::now()`.
    [[nodiscard]] static Result<SignedPacket, SignedPacketBuildError> from_txt_strings(
        const base::SecretKey& secret_key,
        std::string_view name,
        const std::vector<std::string>& values,
        uint32_t ttl,
        std::optional<Timestamp> timestamp_override = std::nullopt);

    /// Parses and strictly verifies a signed packet from its full wire representation.
    [[nodiscard]] static Result<SignedPacket, SignedPacketVerifyError> from_bytes(
        std::span<const uint8_t> bytes);

    /// Creates and verifies from a public key + HTTP relay payload (`<64B sig><8B ts><DNS>`).
    [[nodiscard]] static Result<SignedPacket, SignedPacketVerifyError> from_relay_payload(
        const base::PublicKey& public_key,
        std::span<const uint8_t> payload);

    /// Parses length & DNS wire validity without checking the Ed25519 signature.
    [[nodiscard]] static Result<SignedPacket, SignedPacketVerifyError> from_bytes_unchecked(
        std::span<const uint8_t> bytes);

    /// Reconstructs from raw parts without signature verification.
    [[nodiscard]] static Result<SignedPacket, SignedPacketVerifyError> from_parts_unchecked(
        std::span<const uint8_t> public_key,
        std::span<const uint8_t> signature,
        Timestamp timestamp,
        std::span<const uint8_t> encoded_packet);

    [[nodiscard]] std::span<const uint8_t> as_bytes() const noexcept { return bytes_; }
    /// Returns bytes `[32..]` (everything after the public key, for HTTP PUT to Pkarr relays).
    [[nodiscard]] std::vector<uint8_t> to_relay_payload() const;

    [[nodiscard]] base::PublicKey public_key() const;
    [[nodiscard]] base::Signature signature() const;
    [[nodiscard]] Timestamp timestamp() const noexcept;
    [[nodiscard]] std::span<const uint8_t> encoded_packet() const noexcept;

    /// Returns all TXT record string values matching `name` (normalized relative to origin).
    [[nodiscard]] std::vector<std::string> txt_records(std::string_view name) const;

    /// Returns all `(relative_name, value)` TXT record pairs in the packet.
    [[nodiscard]] std::vector<std::pair<std::string, std::string>> all_txt_records() const;

    /// Returns true if this packet is more recent than `other` (timestamp, then DNS bytes).
    [[nodiscard]] bool more_recent_than(const SignedPacket& other) const noexcept;

    [[nodiscard]] std::string to_string() const;

    bool operator==(const SignedPacket& other) const = default;

private:
    explicit SignedPacket(std::vector<uint8_t> bytes) : bytes_(std::move(bytes)) {}
    std::vector<uint8_t> bytes_;
};

}  // namespace iroh::dns
