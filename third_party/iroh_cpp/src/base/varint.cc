#include "iroh/base/varint.hpp"

namespace iroh::base {

Result<void, VarIntError> quic_varint_encode(uint64_t value, std::vector<uint8_t>& out) {
    const size_t len = quic_varint_encoded_len(value);
    if (len == 0) {
        return Err(VarIntError{VarIntErrorKind::BoundsExceeded, "QUIC VarInt exceeds 2^62 - 1"});
    }
    if (len == 1) {
        out.push_back(static_cast<uint8_t>(value));
    } else if (len == 2) {
        uint16_t v = static_cast<uint16_t>(value) | 0x4000U;
        out.push_back(static_cast<uint8_t>(v >> 8));
        out.push_back(static_cast<uint8_t>(v & 0xFFU));
    } else if (len == 4) {
        uint32_t v = static_cast<uint32_t>(value) | 0x80000000U;
        out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFU));
        out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFU));
        out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
        out.push_back(static_cast<uint8_t>(v & 0xFFU));
    } else {
        uint64_t v = value | 0xC000000000000000ULL;
        for (int shift = 56; shift >= 0; shift -= 8) {
            out.push_back(static_cast<uint8_t>((v >> shift) & 0xFFU));
        }
    }
    return Result<void, VarIntError>::ok();
}

Result<uint64_t, VarIntError> quic_varint_decode(std::span<const uint8_t>& buf) {
    if (buf.empty()) {
        return Err(VarIntError{VarIntErrorKind::UnexpectedEnd, "empty buffer for QUIC VarInt"});
    }
    const uint8_t first = buf[0];
    const uint8_t tag = first >> 6;
    const size_t len = size_t{1} << tag;
    if (buf.size() < len) {
        return Err(VarIntError{VarIntErrorKind::UnexpectedEnd, "truncated QUIC VarInt"});
    }
    uint64_t val = static_cast<uint64_t>(first & 0x3FU);
    for (size_t i = 1; i < len; ++i) {
        val = (val << 8) | static_cast<uint64_t>(buf[i]);
    }
    buf = buf.subspan(len);
    return val;
}

}  // namespace iroh::base
