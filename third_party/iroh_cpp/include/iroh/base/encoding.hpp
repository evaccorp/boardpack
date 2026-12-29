#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/result.hpp"

namespace iroh::base {

enum class EncodingErrorKind {
    InvalidLength,
    InvalidCharacter,
    NonZeroTrailingBits,
};

struct EncodingError {
    EncodingErrorKind kind;
    std::string message;

    bool operator==(const EncodingError& other) const = default;
};

// Lowercase hex (matches Rust data_encoding::HEXLOWER).
[[nodiscard]] std::string hex_encode_lower(std::span<const uint8_t> data);
[[nodiscard]] Result<std::vector<uint8_t>, EncodingError> hex_decode_lower(std::string_view input);

// RFC 4648 base32 without padding (uppercase: A-Z, 2-7; matches data_encoding::BASE32_NOPAD).
[[nodiscard]] std::string base32_encode_nopad(std::span<const uint8_t> data);
[[nodiscard]] Result<std::vector<uint8_t>, EncodingError> base32_decode_nopad(
    std::string_view input);
[[nodiscard]] Result<std::vector<uint8_t>, EncodingError> base32_decode_nopad_ci(
    std::string_view input);

// RFC 5155 BASE32HEX lowercase without padding (0-9, a-v; matches data_encoding::BASE32_DNSSEC).
// Used by iroh TLS local server names (<base32_dnssec(endpoint_id)>.iroh.invalid).
[[nodiscard]] std::string base32_dnssec_encode(std::span<const uint8_t> data);
[[nodiscard]] Result<std::vector<uint8_t>, EncodingError> base32_dnssec_decode(
    std::string_view input);

// z-base-32 without padding (alphabet: ybndrfg8ejkmcpqxot1uwisza345h769).
// Used by Pkarr and _iroh DNS names.
[[nodiscard]] std::string z32_encode(std::span<const uint8_t> data);
[[nodiscard]] Result<std::vector<uint8_t>, EncodingError> z32_decode(std::string_view input);

// RFC 4648 §5 base64url without padding (matches data_encoding::BASE64URL_NOPAD).
[[nodiscard]] std::string base64url_encode_nopad(std::span<const uint8_t> data);
[[nodiscard]] Result<std::vector<uint8_t>, EncodingError> base64url_decode_nopad(
    std::string_view input);

// RFC 4648 §4 standard base64 with '=' padding.
[[nodiscard]] std::string base64_encode(std::span<const uint8_t> data);
[[nodiscard]] Result<std::vector<uint8_t>, EncodingError> base64_decode(std::string_view input);

}  // namespace iroh::base
