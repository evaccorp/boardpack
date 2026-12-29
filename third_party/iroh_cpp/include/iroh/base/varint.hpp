#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "iroh/base/result.hpp"

namespace iroh::base {

/// Maximum value representable by an RFC 9000 §16 QUIC variable-length integer (2^62 - 1).
inline constexpr uint64_t kQuicVarIntMax = (uint64_t{1} << 62) - 1;

enum class VarIntErrorKind {
    BoundsExceeded,
    UnexpectedEnd,
};

struct VarIntError {
    VarIntErrorKind kind;
    std::string message;

    bool operator==(const VarIntError& other) const = default;
};

/// Returns the encoded byte length (1, 2, 4, or 8) for a QUIC VarInt, or 0 if out of bounds.
[[nodiscard]] constexpr size_t quic_varint_encoded_len(uint64_t value) noexcept {
    if (value < (uint64_t{1} << 6)) {
        return 1;
    }
    if (value < (uint64_t{1} << 14)) {
        return 2;
    }
    if (value < (uint64_t{1} << 30)) {
        return 4;
    }
    if (value <= kQuicVarIntMax) {
        return 8;
    }
    return 0;
}

/// Appends an RFC 9000 §16 big-endian QUIC VarInt to `out`.
[[nodiscard]] Result<void, VarIntError> quic_varint_encode(uint64_t value,
                                                           std::vector<uint8_t>& out);

/// Decodes an RFC 9000 §16 big-endian QUIC VarInt from the front of `buf`, advancing `buf`.
[[nodiscard]] Result<uint64_t, VarIntError> quic_varint_decode(std::span<const uint8_t>& buf);

}  // namespace iroh::base
