#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "iroh/base/encoding.hpp"
#include "iroh/base/postcard.hpp"
#include "iroh/base/result.hpp"
#include "iroh/base/varint.hpp"

namespace iroh::base {
namespace {

TEST(ResultTest, ValueAndVoidOperations) {
    auto ok = Result<int, Error>::ok(42);
    EXPECT_TRUE(ok.is_ok());
    EXPECT_EQ(ok.value(), 42);
    EXPECT_EQ(ok.value_or(0), 42);
    EXPECT_EQ(ok.map([](int x) { return x * 2; }).value(), 84);

    // ASTRA6-BASE-22: map() supports void-returning functors.
    int side_effect = 0;
    auto mapped_void_ok = ok.map([&](int x) { side_effect = x + 1; });
    EXPECT_TRUE(mapped_void_ok.is_ok());
    EXPECT_EQ(side_effect, 43);

    auto err = Result<int, Error>::err(Error{"boom"});
    EXPECT_TRUE(err.is_err());
    EXPECT_EQ(err.value_or(7), 7);
    EXPECT_EQ(err.error().message, "boom");
    side_effect = 0;
    auto mapped_void_err = err.map([&](int x) { side_effect = x; });
    EXPECT_TRUE(mapped_void_err.is_err());
    EXPECT_EQ(mapped_void_err.error().message, "boom");
    EXPECT_EQ(side_effect, 0);

    auto v_ok = Result<void, Error>::ok();
    EXPECT_TRUE(v_ok.is_ok());
    auto v_err = Result<void, Error>::err(Error{"fail"});
    EXPECT_TRUE(v_err.is_err());
}

TEST(EncodingTest, HexBase32Z32Base64Url) {
    std::vector<uint8_t> data = {0x00, 0x11, 0x22, 0xaa, 0xbb, 0xff};

    auto hx = hex_encode_lower(data);
    EXPECT_EQ(hx, "001122aabbff");
    EXPECT_EQ(hex_decode_lower(hx).value(), data);
    EXPECT_TRUE(hex_decode_lower("001122AABBFF").is_err());  // Strict lowercase
    EXPECT_TRUE(hex_decode_lower("abc").is_err());

    auto b32 = base32_encode_nopad(data);
    EXPECT_EQ(b32, "AAISFKV374");
    EXPECT_EQ(base32_decode_nopad(b32).value(), data);
    EXPECT_EQ(base32_decode_nopad_ci("aaisfkv374").value(), data);

    auto dnssec = base32_dnssec_encode(data);
    EXPECT_EQ(base32_dnssec_decode(dnssec).value(), data);

    auto z = z32_encode(data);
    EXPECT_EQ(z32_decode(z).value(), data);
    EXPECT_TRUE(z32_decode("a").is_err());  // Invalid length mod 8 == 1

    auto b64u = base64url_encode_nopad(data);
    EXPECT_EQ(base64url_decode_nopad(b64u).value(), data);

    auto b64 = base64_encode(data);
    EXPECT_EQ(base64_decode(b64).value(), data);
}

TEST(VarIntTest, Rfc9000VectorsAndBounds) {
    // RFC 9000 Appendix A.1 sample vectors
    struct Vec {
        std::vector<uint8_t> wire;
        uint64_t val;
    };
    const std::vector<Vec> vectors = {
        {{0x25}, 37},
        {{0x7b, 0xbd}, 15293},
        {{0x9d, 0x7f, 0x3e, 0x7d}, 494878333ULL},
        {{0xc2, 0x19, 0x7c, 0x5e, 0xff, 0x14, 0xe8, 0x8c}, 151288809941952652ULL},
    };
    for (const auto& v : vectors) {
        std::vector<uint8_t> encoded;
        ASSERT_TRUE(quic_varint_encode(v.val, encoded).is_ok());
        EXPECT_EQ(encoded, v.wire);
        EXPECT_EQ(quic_varint_encoded_len(v.val), v.wire.size());

        std::span<const uint8_t> sp(encoded);
        auto dec = quic_varint_decode(sp);
        ASSERT_TRUE(dec.is_ok());
        EXPECT_EQ(dec.value(), v.val);
        EXPECT_TRUE(sp.empty());
    }

    // Boundary values
    for (uint64_t x : {0ULL, 63ULL, 64ULL, 16383ULL, 16384ULL, (1ULL << 30) - 1, 1ULL << 30,
                       kQuicVarIntMax}) {
        std::vector<uint8_t> buf;
        ASSERT_TRUE(quic_varint_encode(x, buf).is_ok());
        EXPECT_EQ(buf.size(), quic_varint_encoded_len(x));
        std::span<const uint8_t> sp(buf);
        EXPECT_EQ(quic_varint_decode(sp).value(), x);
    }

    // Overflow and truncation
    std::vector<uint8_t> out;
    EXPECT_TRUE(quic_varint_encode(kQuicVarIntMax + 1, out).is_err());
    std::vector<uint8_t> trunc = {0x80, 0x01};
    std::span<const uint8_t> sp(trunc);
    EXPECT_TRUE(quic_varint_decode(sp).is_err());
}

TEST(PostcardTest, RoundtripsAndHardening) {
    PostcardEncoder enc;
    enc.write_bool(true);
    enc.write_bool(false);
    enc.write_u8(200);
    enc.write_u16(65535);
    enc.write_u32(0x12345678U);
    enc.write_u64(std::numeric_limits<uint64_t>::max());
    enc.write_bytes(std::vector<uint8_t>{1, 2, 3, 4});
    enc.write_string("hello iroh 🌍");

    PostcardDecoder dec(enc.bytes());
    EXPECT_EQ(dec.read_bool().value(), true);
    EXPECT_EQ(dec.read_bool().value(), false);
    EXPECT_EQ(dec.read_u8().value(), 200);
    EXPECT_EQ(dec.read_u16().value(), 65535);
    EXPECT_EQ(dec.read_u32().value(), 0x12345678U);
    EXPECT_EQ(dec.read_u64().value(), std::numeric_limits<uint64_t>::max());
    EXPECT_EQ(dec.read_bytes().value(), (std::vector<uint8_t>{1, 2, 3, 4}));
    EXPECT_EQ(dec.read_string().value(), "hello iroh 🌍");
    EXPECT_TRUE(dec.finish().is_ok());

    // Malicious huge byte length must NOT allocate or crash.
    std::vector<uint8_t> huge_len = {0xFF, 0xFF, 0xFF, 0xFF, 0x0F};
    PostcardDecoder dec_huge(huge_len);
    EXPECT_TRUE(dec_huge.read_bytes().is_err());

    // Invalid UTF-8 (overlong / surrogate) rejected.
    std::vector<uint8_t> bad_utf8 = {0x03, 0xED, 0xA0, 0x80};
    PostcardDecoder dec_utf8(bad_utf8);
    EXPECT_TRUE(dec_utf8.read_string().is_err());

    // Varint overflow on u16 (byte 2 > 0x03).
    std::vector<uint8_t> u16_ovf = {0x80, 0x80, 0x04};
    PostcardDecoder dec_ovf(u16_ovf);
    EXPECT_TRUE(dec_ovf.read_u16().is_err());
}

}  // namespace
}  // namespace iroh::base
