#include "iroh/base/postcard.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

namespace iroh::base {

void PostcardEncoder::write_uleb128(uint64_t v) {
    while (v >= 0x80U) {
        buf_.push_back(static_cast<uint8_t>((v & 0x7FU) | 0x80U));
        v >>= 7;
    }
    buf_.push_back(static_cast<uint8_t>(v));
}

void PostcardEncoder::write_bool(bool v) {
    buf_.push_back(v ? 1 : 0);
}

void PostcardEncoder::write_u8(uint8_t v) {
    buf_.push_back(v);
}

void PostcardEncoder::write_u16(uint16_t v) {
    write_uleb128(v);
}

void PostcardEncoder::write_u32(uint32_t v) {
    write_uleb128(v);
}

void PostcardEncoder::write_u64(uint64_t v) {
    write_uleb128(v);
}

void PostcardEncoder::write_usize(size_t v) {
    write_uleb128(static_cast<uint64_t>(v));
}

void PostcardEncoder::write_variant(uint32_t discriminant) {
    write_uleb128(discriminant);
}

void PostcardEncoder::write_option_none() {
    buf_.push_back(0);
}

void PostcardEncoder::write_option_some() {
    buf_.push_back(1);
}

void PostcardEncoder::write_fixed_bytes(std::span<const uint8_t> bytes) {
    buf_.insert(buf_.end(), bytes.begin(), bytes.end());
}

void PostcardEncoder::write_bytes(std::span<const uint8_t> bytes) {
    write_usize(bytes.size());
    buf_.insert(buf_.end(), bytes.begin(), bytes.end());
}

void PostcardEncoder::write_string(std::string_view s) {
    write_usize(s.size());
    buf_.insert(buf_.end(), reinterpret_cast<const uint8_t*>(s.data()),
                reinterpret_cast<const uint8_t*>(s.data()) + s.size());
}

Result<uint64_t, PostcardError> PostcardDecoder::read_uleb128(unsigned max_bits) {
    const unsigned max_bytes = (max_bits + 6) / 7;
    uint64_t out = 0;
    unsigned shift = 0;
    for (unsigned i = 0; i < max_bytes; ++i) {
        if (buf_.empty()) {
            return Err(
                PostcardError{PostcardErrorKind::UnexpectedEnd, "truncated postcard varint"});
        }
        uint8_t byte = buf_[0];
        buf_ = buf_.subspan(1);

        const uint64_t payload = byte & 0x7FU;
        // Check overflow on the final permitted byte.
        if (i == max_bytes - 1) {
            const unsigned remaining_bits = max_bits - shift;
            const uint64_t max_payload =
                (remaining_bits >= 7) ? 0x7FU : ((uint64_t{1} << remaining_bits) - 1);
            if ((byte & 0x80U) != 0 || payload > max_payload) {
                return Err(PostcardError{PostcardErrorKind::VarIntOverflow,
                                         "postcard varint overflows target integer width"});
            }
        }
        out |= (payload << shift);
        if ((byte & 0x80U) == 0) {
            return out;
        }
        shift += 7;
    }
    return Err(PostcardError{PostcardErrorKind::VarIntOverflow, "postcard varint too long"});
}

Result<bool, PostcardError> PostcardDecoder::read_bool() {
    auto b = read_u8();
    if (b.is_err()) return Err(std::move(b).error());
    if (b.value() == 0) return false;
    if (b.value() == 1) return true;
    return Err(PostcardError{PostcardErrorKind::InvalidBool, "invalid bool byte in postcard"});
}

Result<uint8_t, PostcardError> PostcardDecoder::read_u8() {
    if (buf_.empty()) {
        return Err(PostcardError{PostcardErrorKind::UnexpectedEnd, "unexpected EOF reading u8"});
    }
    uint8_t v = buf_[0];
    buf_ = buf_.subspan(1);
    return v;
}

Result<uint16_t, PostcardError> PostcardDecoder::read_u16() {
    auto v = read_uleb128(16);
    if (v.is_err()) return Err(std::move(v).error());
    return static_cast<uint16_t>(v.value());
}

Result<uint32_t, PostcardError> PostcardDecoder::read_u32() {
    auto v = read_uleb128(32);
    if (v.is_err()) return Err(std::move(v).error());
    return static_cast<uint32_t>(v.value());
}

Result<uint64_t, PostcardError> PostcardDecoder::read_u64() {
    return read_uleb128(64);
}

Result<size_t, PostcardError> PostcardDecoder::read_usize() {
    // Postcard encodes usize as up to 64-bit ULEB128; on 32-bit WASM check bounds safely.
    auto v = read_uleb128(sizeof(size_t) * 8);
    if (v.is_err()) return Err(std::move(v).error());
    return static_cast<size_t>(v.value());
}

Result<uint32_t, PostcardError> PostcardDecoder::read_variant() {
    return read_u32();
}

Result<bool, PostcardError> PostcardDecoder::read_option_tag() {
    return read_bool();
}

Result<void, PostcardError> PostcardDecoder::read_fixed_bytes(std::span<uint8_t> out) {
    if (buf_.size() < out.size()) {
        return Err(
            PostcardError{PostcardErrorKind::UnexpectedEnd, "unexpected EOF reading fixed bytes"});
    }
    if (!out.empty()) {
        std::memcpy(out.data(), buf_.data(), out.size());
        buf_ = buf_.subspan(out.size());
    }
    return Result<void, PostcardError>::ok();
}

Result<std::vector<uint8_t>, PostcardError> PostcardDecoder::read_bytes() {
    auto len_res = read_usize();
    if (len_res.is_err()) return Err(std::move(len_res).error());
    size_t len = len_res.value();
    if (len > buf_.size()) {
        return Err(PostcardError{PostcardErrorKind::UnexpectedEnd,
                                 "postcard byte slice length exceeds remaining buffer"});
    }
    std::vector<uint8_t> out(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(len));
    buf_ = buf_.subspan(len);
    return out;
}

Result<std::string, PostcardError> PostcardDecoder::read_string() {
    auto len_res = read_usize();
    if (len_res.is_err()) return Err(std::move(len_res).error());
    size_t len = len_res.value();
    if (len > buf_.size()) {
        return Err(PostcardError{PostcardErrorKind::UnexpectedEnd,
                                 "postcard string length exceeds remaining buffer"});
    }
    auto slice = buf_.subspan(0, len);
    if (!is_valid_utf8(slice)) {
        return Err(
            PostcardError{PostcardErrorKind::InvalidUtf8, "invalid UTF-8 in postcard string"});
    }
    std::string out(reinterpret_cast<const char*>(slice.data()), slice.size());
    buf_ = buf_.subspan(len);
    return out;
}

Result<void, PostcardError> PostcardDecoder::finish() const {
    if (!buf_.empty()) {
        return Err(PostcardError{PostcardErrorKind::TrailingBytes, "trailing bytes in postcard"});
    }
    return Result<void, PostcardError>::ok();
}

bool is_valid_utf8(std::span<const uint8_t> bytes) noexcept {
    size_t i = 0;
    const size_t n = bytes.size();
    while (i < n) {
        uint8_t b0 = bytes[i];
        if (b0 <= 0x7F) {
            i += 1;
        } else if (b0 >= 0xC2 && b0 <= 0xDF) {
            if (i + 1 >= n) return false;
            if ((bytes[i + 1] & 0xC0) != 0x80) return false;
            i += 2;
        } else if (b0 == 0xE0) {
            if (i + 2 >= n) return false;
            if (bytes[i + 1] < 0xA0 || bytes[i + 1] > 0xBF) return false;
            if ((bytes[i + 2] & 0xC0) != 0x80) return false;
            i += 3;
        } else if ((b0 >= 0xE1 && b0 <= 0xEC) || (b0 >= 0xEE && b0 <= 0xEF)) {
            if (i + 2 >= n) return false;
            if ((bytes[i + 1] & 0xC0) != 0x80 || (bytes[i + 2] & 0xC0) != 0x80) return false;
            i += 3;
        } else if (b0 == 0xED) {
            // Reject UTF-16 surrogates (U+D800..U+DFFF).
            if (i + 2 >= n) return false;
            if (bytes[i + 1] < 0x80 || bytes[i + 1] > 0x9F) return false;
            if ((bytes[i + 2] & 0xC0) != 0x80) return false;
            i += 3;
        } else if (b0 == 0xF0) {
            if (i + 3 >= n) return false;
            if (bytes[i + 1] < 0x90 || bytes[i + 1] > 0xBF) return false;
            if ((bytes[i + 2] & 0xC0) != 0x80 || (bytes[i + 3] & 0xC0) != 0x80) return false;
            i += 4;
        } else if (b0 >= 0xF1 && b0 <= 0xF3) {
            if (i + 3 >= n) return false;
            if ((bytes[i + 1] & 0xC0) != 0x80 || (bytes[i + 2] & 0xC0) != 0x80 ||
                (bytes[i + 3] & 0xC0) != 0x80) {
                return false;
            }
            i += 4;
        } else if (b0 == 0xF4) {
            if (i + 3 >= n) return false;
            if (bytes[i + 1] < 0x80 || bytes[i + 1] > 0x8F) return false;
            if ((bytes[i + 2] & 0xC0) != 0x80 || (bytes[i + 3] & 0xC0) != 0x80) return false;
            i += 4;
        } else {
            return false;
        }
    }
    return true;
}

}  // namespace iroh::base
