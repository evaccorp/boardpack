#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/result.hpp"

namespace iroh::base {

enum class PostcardErrorKind {
    UnexpectedEnd,
    VarIntOverflow,
    InvalidBool,
    InvalidUtf8,
    InvalidVariant,
    TrailingBytes,
    InvalidValue,
};

struct PostcardError {
    PostcardErrorKind kind;
    std::string message;

    bool operator==(const PostcardError& other) const = default;
};

/// Postcard v1.x binary encoder (ULEB128 varints, raw u8, unprefixed fixed arrays).
class PostcardEncoder {
public:
    PostcardEncoder() = default;
    explicit PostcardEncoder(size_t reserve_bytes) { buf_.reserve(reserve_bytes); }

    void write_bool(bool v);
    void write_u8(uint8_t v);
    void write_u16(uint16_t v);
    void write_u32(uint32_t v);
    void write_u64(uint64_t v);
    void write_usize(size_t v);
    void write_variant(uint32_t discriminant);
    void write_option_none();
    void write_option_some();

    /// Writes raw bytes with NO length prefix (Rust fixed-size `[u8; N]` / tuples).
    void write_fixed_bytes(std::span<const uint8_t> bytes);

    /// Writes ULEB128 length followed by raw bytes (Rust `serde_bytes` / `Vec<u8>`).
    void write_bytes(std::span<const uint8_t> bytes);

    /// Writes ULEB128 byte length followed by UTF-8 string bytes.
    void write_string(std::string_view s);

    [[nodiscard]] const std::vector<uint8_t>& bytes() const noexcept { return buf_; }
    [[nodiscard]] std::vector<uint8_t> finish() && noexcept { return std::move(buf_); }

private:
    void write_uleb128(uint64_t v);

    std::vector<uint8_t> buf_;
};

/// Strict, bounds-checked Postcard v1.x binary decoder.
/// Guarantees no panics, amplification OOMs, or UB on arbitrary/malformed byte inputs.
class PostcardDecoder {
public:
    explicit PostcardDecoder(std::span<const uint8_t> input) : buf_(input) {}

    [[nodiscard]] size_t remaining() const noexcept { return buf_.size(); }
    [[nodiscard]] bool is_empty() const noexcept { return buf_.empty(); }

    [[nodiscard]] Result<bool, PostcardError> read_bool();
    [[nodiscard]] Result<uint8_t, PostcardError> read_u8();
    [[nodiscard]] Result<uint16_t, PostcardError> read_u16();
    [[nodiscard]] Result<uint32_t, PostcardError> read_u32();
    [[nodiscard]] Result<uint64_t, PostcardError> read_u64();
    [[nodiscard]] Result<size_t, PostcardError> read_usize();
    [[nodiscard]] Result<uint32_t, PostcardError> read_variant();
    [[nodiscard]] Result<bool, PostcardError> read_option_tag();

    /// Reads exact `out.size()` raw bytes with NO length prefix.
    [[nodiscard]] Result<void, PostcardError> read_fixed_bytes(std::span<uint8_t> out);

    template <size_t N>
    [[nodiscard]] Result<std::array<uint8_t, N>, PostcardError> read_fixed_array() {
        std::array<uint8_t, N> out{};
        auto r = read_fixed_bytes(out);
        if (r.is_err()) {
            return Result<std::array<uint8_t, N>, PostcardError>::err(std::move(r).error());
        }
        return Result<std::array<uint8_t, N>, PostcardError>::ok(out);
    }

    /// Reads ULEB128 length + raw bytes (checks `len <= remaining()` before allocation).
    [[nodiscard]] Result<std::vector<uint8_t>, PostcardError> read_bytes();

    /// Reads ULEB128 byte length + validated UTF-8 string.
    [[nodiscard]] Result<std::string, PostcardError> read_string();

    /// Returns Ok iff no unread bytes remain.
    [[nodiscard]] Result<void, PostcardError> finish() const;

private:
    [[nodiscard]] Result<uint64_t, PostcardError> read_uleb128(unsigned max_bits);

    std::span<const uint8_t> buf_;
};

/// Validates strict UTF-8 according to RFC 3629.
[[nodiscard]] bool is_valid_utf8(std::span<const uint8_t> bytes) noexcept;

}  // namespace iroh::base
