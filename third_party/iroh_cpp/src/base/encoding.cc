#include "iroh/base/encoding.hpp"

#include <openssl/crypto.h>

#include <array>
#include <cctype>

namespace iroh::base {
namespace {

constexpr char kHexLowerChars[] = "0123456789abcdef";
constexpr char kBase32StdChars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ234567";
constexpr char kBase32DnssecChars[] = "0123456789abcdefghijklmnopqrstuv";
constexpr char kZ32Chars[] = "ybndrfg8ejkmcpqxot1uwisza345h769";
constexpr char kBase64UrlChars[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
constexpr char kBase64StdChars[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string encode_5bit(std::span<const uint8_t> data, const char* alphabet) {
    if (data.empty()) {
        return {};
    }
    std::string out;
    out.reserve((data.size() * 8 + 4) / 5);
    uint32_t buffer = 0;
    int bits = 0;
    for (uint8_t byte : data) {
        buffer = (buffer << 8) | byte;
        bits += 8;
        while (bits >= 5) {
            bits -= 5;
            out.push_back(alphabet[(buffer >> bits) & 0x1F]);
        }
    }
    if (bits > 0) {
        out.push_back(alphabet[(buffer << (5 - bits)) & 0x1F]);
    }
    return out;
}

Result<std::vector<uint8_t>, EncodingError> decode_5bit(std::string_view input,
                                                        const std::array<int8_t, 256>& table,
                                                        bool case_insensitive) {
    // Reject impossible unpadded base32 lengths mod 8: only 0, 2, 4, 5, 7 are valid.
    switch (input.size() % 8) {
        case 1:
        case 3:
        case 6:
            return Err(EncodingError{EncodingErrorKind::InvalidLength, "invalid base32 length"});
        default:
            break;
    }
    std::vector<uint8_t> out;
    out.reserve((input.size() * 5) / 8);
    uint32_t buffer = 0;
    int bits = 0;
    for (char c : input) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (case_insensitive && uc >= 'a' && uc <= 'z') {
            uc = static_cast<unsigned char>(uc - 'a' + 'A');
        }
        int8_t val = table[uc];
        if (val < 0) {
            if (!out.empty()) {
                OPENSSL_cleanse(out.data(), out.size());
            }
            return Err(
                EncodingError{EncodingErrorKind::InvalidCharacter, "invalid base32 character"});
        }
        buffer = (buffer << 5) | static_cast<uint32_t>(val);
        bits += 5;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((buffer >> bits) & 0xFF));
        }
    }
    if (bits > 0) {
        uint32_t mask = (uint32_t{1} << bits) - 1;
        if ((buffer & mask) != 0) {
            if (!out.empty()) {
                OPENSSL_cleanse(out.data(), out.size());
            }
            return Err(EncodingError{EncodingErrorKind::NonZeroTrailingBits,
                                     "non-zero trailing bits in base32"});
        }
    }
    return out;
}

std::array<int8_t, 256> make_lookup_table(const char* alphabet, size_t len) {
    std::array<int8_t, 256> table{};
    table.fill(-1);
    for (size_t i = 0; i < len; ++i) {
        table[static_cast<unsigned char>(alphabet[i])] = static_cast<int8_t>(i);
    }
    return table;
}

const std::array<int8_t, 256>& base32_std_table() {
    static const auto kTable = make_lookup_table(kBase32StdChars, 32);
    return kTable;
}

const std::array<int8_t, 256>& base32_dnssec_table() {
    static const auto kTable = make_lookup_table(kBase32DnssecChars, 32);
    return kTable;
}

const std::array<int8_t, 256>& z32_table() {
    static const auto kTable = make_lookup_table(kZ32Chars, 32);
    return kTable;
}

const std::array<int8_t, 256>& base64url_table() {
    static const auto kTable = make_lookup_table(kBase64UrlChars, 64);
    return kTable;
}

const std::array<int8_t, 256>& base64_std_table() {
    static const auto kTable = make_lookup_table(kBase64StdChars, 64);
    return kTable;
}

std::string encode_6bit(std::span<const uint8_t> data, const char* alphabet, bool pad) {
    if (data.empty()) {
        return {};
    }
    std::string out;
    out.reserve(((data.size() + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= data.size()) {
        uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                     (static_cast<uint32_t>(data[i + 1]) << 8) |
                     static_cast<uint32_t>(data[i + 2]);
        out.push_back(alphabet[(v >> 18) & 0x3F]);
        out.push_back(alphabet[(v >> 12) & 0x3F]);
        out.push_back(alphabet[(v >> 6) & 0x3F]);
        out.push_back(alphabet[v & 0x3F]);
        i += 3;
    }
    size_t rem = data.size() - i;
    if (rem == 1) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        out.push_back(alphabet[(v >> 18) & 0x3F]);
        out.push_back(alphabet[(v >> 12) & 0x3F]);
        if (pad) {
            out.push_back('=');
            out.push_back('=');
        }
    } else if (rem == 2) {
        uint32_t v =
            (static_cast<uint32_t>(data[i]) << 16) | (static_cast<uint32_t>(data[i + 1]) << 8);
        out.push_back(alphabet[(v >> 18) & 0x3F]);
        out.push_back(alphabet[(v >> 12) & 0x3F]);
        out.push_back(alphabet[(v >> 6) & 0x3F]);
        if (pad) {
            out.push_back('=');
        }
    }
    return out;
}

Result<std::vector<uint8_t>, EncodingError> decode_6bit(std::string_view input,
                                                        const std::array<int8_t, 256>& table,
                                                        bool require_padding) {
    if (input.empty()) {
        return std::vector<uint8_t>{};
    }
    if (require_padding) {
        if (input.size() % 4 != 0) {
            return Err(EncodingError{EncodingErrorKind::InvalidLength, "invalid base64 length"});
        }
        size_t pad = 0;
        if (!input.empty() && input.back() == '=') {
            pad++;
            if (input.size() >= 2 && input[input.size() - 2] == '=') {
                pad++;
            }
        }
        input.remove_suffix(pad);
    }
    if (input.size() % 4 == 1) {
        return Err(EncodingError{EncodingErrorKind::InvalidLength, "invalid base64 length"});
    }
    std::vector<uint8_t> out;
    out.reserve((input.size() * 3) / 4);
    uint32_t buffer = 0;
    int bits = 0;
    for (char c : input) {
        int8_t val = table[static_cast<unsigned char>(c)];
        if (val < 0) {
            return Err(
                EncodingError{EncodingErrorKind::InvalidCharacter, "invalid base64 character"});
        }
        buffer = (buffer << 6) | static_cast<uint32_t>(val);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((buffer >> bits) & 0xFF));
        }
    }
    if (bits > 0) {
        uint32_t mask = (uint32_t{1} << bits) - 1;
        if ((buffer & mask) != 0) {
            return Err(EncodingError{EncodingErrorKind::NonZeroTrailingBits,
                                     "non-zero trailing bits in base64"});
        }
    }
    return out;
}

}  // namespace

std::string hex_encode_lower(std::span<const uint8_t> data) {
    std::string out;
    out.reserve(data.size() * 2);
    for (uint8_t b : data) {
        out.push_back(kHexLowerChars[b >> 4]);
        out.push_back(kHexLowerChars[b & 0x0F]);
    }
    return out;
}

Result<std::vector<uint8_t>, EncodingError> hex_decode_lower(std::string_view input) {
    if (input.size() % 2 != 0) {
        return Err(EncodingError{EncodingErrorKind::InvalidLength, "odd hex length"});
    }
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    std::vector<uint8_t> out;
    out.reserve(input.size() / 2);
    for (size_t i = 0; i < input.size(); i += 2) {
        int hi = nibble(input[i]);
        int lo = nibble(input[i + 1]);
        if (hi < 0 || lo < 0) {
            if (!out.empty()) {
                OPENSSL_cleanse(out.data(), out.size());
            }
            return Err(
                EncodingError{EncodingErrorKind::InvalidCharacter, "invalid lowercase hex char"});
        }
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return out;
}

std::string base32_encode_nopad(std::span<const uint8_t> data) {
    return encode_5bit(data, kBase32StdChars);
}

Result<std::vector<uint8_t>, EncodingError> base32_decode_nopad(std::string_view input) {
    return decode_5bit(input, base32_std_table(), false);
}

Result<std::vector<uint8_t>, EncodingError> base32_decode_nopad_ci(std::string_view input) {
    return decode_5bit(input, base32_std_table(), true);
}

std::string base32_dnssec_encode(std::span<const uint8_t> data) {
    return encode_5bit(data, kBase32DnssecChars);
}

Result<std::vector<uint8_t>, EncodingError> base32_dnssec_decode(std::string_view input) {
    return decode_5bit(input, base32_dnssec_table(), false);
}

std::string z32_encode(std::span<const uint8_t> data) {
    return encode_5bit(data, kZ32Chars);
}

Result<std::vector<uint8_t>, EncodingError> z32_decode(std::string_view input) {
    return decode_5bit(input, z32_table(), false);
}

std::string base64url_encode_nopad(std::span<const uint8_t> data) {
    return encode_6bit(data, kBase64UrlChars, false);
}

Result<std::vector<uint8_t>, EncodingError> base64url_decode_nopad(std::string_view input) {
    return decode_6bit(input, base64url_table(), false);
}

std::string base64_encode(std::span<const uint8_t> data) {
    return encode_6bit(data, kBase64StdChars, true);
}

Result<std::vector<uint8_t>, EncodingError> base64_decode(std::string_view input) {
    return decode_6bit(input, base64_std_table(), true);
}

}  // namespace iroh::base
