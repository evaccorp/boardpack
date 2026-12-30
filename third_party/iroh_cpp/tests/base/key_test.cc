#include "iroh/base/key.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "iroh/base/encoding.hpp"
#include "iroh/base/postcard.hpp"

namespace iroh::base {
namespace {

TEST(KeyTest, PublicKeyPostcardMatchesExpectedHex) {
    auto pk_res = PublicKey::from_str(
        "ae58ff8833241ac82d6ff7611046ed67b5072d142c588d0063e942d9a75502b6");
    ASSERT_TRUE(pk_res.is_ok()) << pk_res.error().message;

    PostcardEncoder enc;
    pk_res.value().encode_postcard(enc);

    auto expected = hex_decode_lower(
        "ae58ff8833241ac82d6ff7611046ed67b5072d142c588d0063e942d9a75502b6");
    ASSERT_TRUE(expected.is_ok());
    EXPECT_EQ(enc.bytes(), expected.value());
}

TEST(KeyTest, PublicKeyPostcardRoundtripZeroPoint) {
    std::array<uint8_t, 32> zeros{};
    auto key_res = PublicKey::from_bytes(zeros);
    ASSERT_TRUE(key_res.is_ok()) << key_res.error().message;

    PostcardEncoder enc;
    key_res.value().encode_postcard(enc);
    ASSERT_EQ(enc.bytes().size(), 32u);

    PostcardDecoder dec(enc.bytes());
    auto key2_res = PublicKey::decode_postcard(dec);
    ASSERT_TRUE(key2_res.is_ok());
    EXPECT_TRUE(dec.finish().is_ok());
    EXPECT_EQ(key_res.value(), key2_res.value());
}

TEST(KeyTest, PublicKeyJsonRoundtripZeroPoint) {
    std::array<uint8_t, 32> zeros{};
    auto key = PublicKey::from_bytes(zeros).value();

    nlohmann::json j = key;
    ASSERT_TRUE(j.is_string());
    EXPECT_EQ(j.get<std::string>().size(), 64u);

    auto key2 = public_key_from_json(j);
    ASSERT_TRUE(key2.is_ok());
    EXPECT_EQ(key, key2.value());
}

TEST(KeyTest, FromStrHexAndBase32) {
    std::array<uint8_t, 32> seed{};
    for (size_t i = 0; i < seed.size(); ++i) seed[i] = static_cast<uint8_t>(i * 7 + 3);
    SecretKey key = SecretKey::from_bytes(seed);

    std::string hex_seed = hex_encode_lower(key.to_bytes());
    auto parsed_sk_hex = SecretKey::from_str(hex_seed);
    ASSERT_TRUE(parsed_sk_hex.is_ok());
    EXPECT_EQ(parsed_sk_hex.value().to_bytes(), key.to_bytes());

    std::string b32_seed = base32_encode_nopad(key.to_bytes());
    auto parsed_sk_b32 = SecretKey::from_str(b32_seed);
    ASSERT_TRUE(parsed_sk_b32.is_ok());
    EXPECT_EQ(parsed_sk_b32.value().to_bytes(), key.to_bytes());

    auto pk = key.public_key();
    auto parsed_pk_hex = PublicKey::from_str(pk.to_string());
    ASSERT_TRUE(parsed_pk_hex.is_ok());
    EXPECT_EQ(parsed_pk_hex.value(), pk);

    std::string b32_pk = base32_encode_nopad(pk.as_bytes());
    for (char& c : b32_pk) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    auto parsed_pk_b32 = PublicKey::from_str(b32_pk);
    ASSERT_TRUE(parsed_pk_b32.is_ok());
    EXPECT_EQ(parsed_pk_b32.value(), pk);
}

TEST(KeyTest, RegressionParseEndpointIdNoPanic) {
    auto res = PublicKey::from_str("foobarbaz");
    EXPECT_TRUE(res.is_err());
}

TEST(KeyTest, SignaturePostcardRoundtrip) {
    SecretKey key = SecretKey::generate();
    std::string msg = "hello world";
    Signature sig = key.sign(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t*>(msg.data()), msg.size()));

    PostcardEncoder enc;
    sig.encode_postcard(enc);
    ASSERT_EQ(enc.bytes().size(), 64u);  // No length prefix in iroh-base.

    PostcardDecoder dec(enc.bytes());
    auto sig2 = Signature::decode_postcard(dec);
    ASSERT_TRUE(sig2.is_ok());
    EXPECT_TRUE(dec.finish().is_ok());
    EXPECT_EQ(sig, sig2.value());
}

TEST(KeyTest, CrossCrateRustSnapshots) {
    // Matches iroh-relay/src/protos/relay.rs: SecretKey::from_bytes(&[42u8; 32]).public()
    std::array<uint8_t, 32> seed42{};
    seed42.fill(42);
    auto pk42 = SecretKey::from_bytes(seed42).public_key();
    EXPECT_EQ(pk42.to_string(),
              "197f6b23e16c8532c6abc838facd5ea789be0c76b2920334039bfa8b3d368d61");
    EXPECT_EQ(pk42.fmt_short(), "197f6b23e1");

    // Matches iroh/src/tls/name.rs: SecretKey::from_bytes(&[0; 32]).public() -> BASE32_DNSSEC
    std::array<uint8_t, 32> seed0{};
    auto pk0 = SecretKey::from_bytes(seed0).public_key();
    EXPECT_EQ(base32_dnssec_encode(pk0.as_bytes()),
              "7dl2ff6emqi2qol3l382krodedij45bn3nh479hqo14a32qpr8kg");

    // Matches iroh-dns/src/endpoint_info.rs: z32 <-> hex EndpointId
    auto pk_dns =
        PublicKey::from_z32("dgjpkxyn3zyrk3zfads5duwdgbqpkwbjxfj4yt7rezidr3fijccy");
    ASSERT_TRUE(pk_dns.is_ok()) << pk_dns.error().message;
    EXPECT_EQ(pk_dns.value().to_string(),
              "1992d53c02cdc04566e5c0edb1ce83305cd550297953a047a445ea3264b54b18");
    EXPECT_EQ(pk_dns.value().to_z32(), "dgjpkxyn3zyrk3zfads5duwdgbqpkwbjxfj4yt7rezidr3fijccy");

    // Matches iroh-dns/src/endpoint_info.rs: base32 SecretKey string
    auto sk_b32 =
        SecretKey::from_str("vpnk377obfvzlipnsfbqba7ywkkenc4xlpmovt5tsfujoa75zqia");
    ASSERT_TRUE(sk_b32.is_ok());
}

TEST(KeyTest, SpkiDerRoundtripAndValidation) {
    SecretKey sk = SecretKey::generate();
    PublicKey pk = sk.public_key();
    auto spki = pk.to_spki_der();
    ASSERT_EQ(spki.size(), 44u);
    EXPECT_EQ(spki[0], 0x30);
    EXPECT_EQ(spki[1], 0x2a);
    EXPECT_EQ(spki[11], 0x00);

    auto parsed = PublicKey::from_spki_der(spki);
    ASSERT_TRUE(parsed.is_ok());
    EXPECT_EQ(parsed.value(), pk);

    // Corrupt prefix -> rejected.
    auto bad = spki;
    bad[5] ^= 0x01;
    EXPECT_TRUE(PublicKey::from_spki_der(bad).is_err());
    EXPECT_TRUE(PublicKey::from_spki_der(std::span<const uint8_t>(spki.data(), 43)).is_err());
}

TEST(KeyTest, InvalidCurvePointRejected) {
    // Find and test known non-curve y coordinates (approx 50% of all 32-byte values are off-curve).
    int rejected = 0;
    int accepted = 0;
    for (uint8_t v = 0; v < 32; ++v) {
        std::array<uint8_t, 32> candidate{};
        candidate[0] = v;
        if (PublicKey::from_bytes(candidate).is_ok()) {
            ++accepted;
        } else {
            ++rejected;
        }
    }
    // y = 0 and y = 1 are on-curve; y = 2 has u=3, v=4d+1 (check exact split: both must be > 0).
    EXPECT_GT(accepted, 0);
    EXPECT_GT(rejected, 0);
    // Specifically verify y = 5 (0x05, 0, ..., 0) is rejected or check deterministic invalid vector:
    // Verify that any rejected point fails consistently.
    std::array<uint8_t, 32> known_bad{};
    known_bad[0] = 2;  // u = 3, v = 4d+1 -> non-residue mod p
    EXPECT_TRUE(PublicKey::from_bytes(known_bad).is_err());
}

TEST(KeyTest, VerifyStrictChecks) {
    SecretKey sk = SecretKey::generate();
    PublicKey pk = sk.public_key();
    const std::string msg = "strict verification test";
    auto msg_span =
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(msg.data()), msg.size());
    Signature sig = sk.sign(msg_span);
    EXPECT_TRUE(pk.verify(msg_span, sig).is_ok());

    // Tampered message fails.
    const std::string bad_msg = "strict verification tes!";
    EXPECT_TRUE(
        pk.verify(std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(bad_msg.data()),
                                           bad_msg.size()),
                  sig)
            .is_err());

    // Non-canonical S >= L fails (adding L to S or setting top byte of S to 0xFF).
    auto bad_s_bytes = sig.to_bytes();
    bad_s_bytes[63] = 0xFF;
    EXPECT_TRUE(pk.verify(msg_span, Signature::from_bytes(bad_s_bytes)).is_err());

    // Small-order public key ([0; 32], order 4) fails strict verification even though from_bytes succeeds.
    std::array<uint8_t, 32> zero_key{};
    auto weak_pk = PublicKey::from_bytes(zero_key);
    ASSERT_TRUE(weak_pk.is_ok());
    std::array<uint8_t, 64> forged{};  // R = [0; 32] (order 4), S = 0
    EXPECT_TRUE(weak_pk.value().verify(msg_span, Signature::from_bytes(forged)).is_err());

    // Identity public key (0x01, 0, ...) with identity R (0x01, 0, ...) and S = 0:
    // satisfies [0]B = O + [k]O mathematically, but verify_strict MUST reject it!
    std::array<uint8_t, 32> id_bytes{};
    id_bytes[0] = 1;
    auto id_pk = PublicKey::from_bytes(id_bytes);
    ASSERT_TRUE(id_pk.is_ok());
    std::array<uint8_t, 64> id_sig{};
    id_sig[0] = 1;  // R = identity, S = 0
    EXPECT_TRUE(id_pk.value().verify(msg_span, Signature::from_bytes(id_sig)).is_err());
}

TEST(KeyTest, SmallOrderDetectionAndCanonicalPointValidation) {
    // Valid random public key is not small-order.
    const PublicKey valid_pk = SecretKey::generate().public_key();
    EXPECT_FALSE(valid_pk.is_small_order());

    // Canonical torsion points: from_bytes accepts (iroh-base parity), is_small_order() is true.
    std::array<uint8_t, 32> zero_pt{};  // order 4: (sqrt(-1), 0)
    auto pk_zero = PublicKey::from_bytes(zero_pt);
    ASSERT_TRUE(pk_zero.is_ok());
    EXPECT_TRUE(pk_zero.value().is_small_order());

    std::array<uint8_t, 32> identity_pt{};  // order 1: (0, 1)
    identity_pt[0] = 1;
    auto pk_id = PublicKey::from_bytes(identity_pt);
    ASSERT_TRUE(pk_id.is_ok());
    EXPECT_TRUE(pk_id.value().is_small_order());

    std::array<uint8_t, 32> order2_pt{};  // order 2: (0, p - 1)
    order2_pt.fill(0xFF);
    order2_pt[0] = 0xEC;
    order2_pt[31] = 0x7F;
    auto pk_ord2 = PublicKey::from_bytes(order2_pt);
    ASSERT_TRUE(pk_ord2.is_ok());
    EXPECT_TRUE(pk_ord2.value().is_small_order());

    // Order-8 torsion point from RFC 8032 / ed25519-dalek test vectors.
    auto ord8_vec =
        hex_decode_lower("c7176a703d4dd84fba3c0b760d10670f2a2053fa2c39ccc64ec7fd7792ac037a").value();
    auto pk_ord8 = PublicKey::try_from(ord8_vec);
    ASSERT_TRUE(pk_ord8.is_ok());
    EXPECT_TRUE(pk_ord8.value().is_small_order());

    // RFC 8032 §5.1.3: reject non-canonical y >= p (p = 2^255 - 19 = ed ff ... ff 7f).
    std::array<uint8_t, 32> y_eq_p{};
    y_eq_p.fill(0xFF);
    y_eq_p[0] = 0xED;
    y_eq_p[31] = 0x7F;
    EXPECT_TRUE(PublicKey::from_bytes(y_eq_p).is_err());

    std::array<uint8_t, 32> y_eq_p_plus_1 = y_eq_p;
    y_eq_p_plus_1[0] = 0xEE;
    EXPECT_TRUE(PublicKey::from_bytes(y_eq_p_plus_1).is_err());

    std::array<uint8_t, 32> y_max{};
    y_max.fill(0xFF);
    y_max[31] = 0x7F;
    EXPECT_TRUE(PublicKey::from_bytes(y_max).is_err());

    // RFC 8032 §5.1.3: reject negative zero (x == 0 && sign_bit == 1).
    std::array<uint8_t, 32> neg_zero_id = identity_pt;
    neg_zero_id[31] = 0x80;
    EXPECT_TRUE(PublicKey::from_bytes(neg_zero_id).is_err());

    std::array<uint8_t, 32> neg_zero_ord2 = order2_pt;
    neg_zero_ord2[31] = 0xFF;
    EXPECT_TRUE(PublicKey::from_bytes(neg_zero_ord2).is_err());

    // SecretKey::from_str rejects malformed keys cleanly and move-ctor zeroizes source.
    EXPECT_TRUE(SecretKey::from_str("not-a-valid-key").is_err());
    // ASTRA6-BASE-5: invalid hex, invalid base32, and non-zero trailing base32 bits.
    EXPECT_TRUE(SecretKey::from_str(std::string(64, 'g')).is_err());
    EXPECT_TRUE(SecretKey::from_str(std::string(64, 'A')).is_err());  // uppercase hex rejected
    EXPECT_TRUE(SecretKey::from_str(std::string(52, '0')).is_err());  // invalid base32 char
    EXPECT_TRUE(SecretKey::from_str(std::string(51, 'A') + "B").is_err());  // non-zero pad bits
    SecretKey sk1 = SecretKey::generate();
    const auto orig_seed = sk1.to_bytes();
    SecretKey sk2(std::move(sk1));
    EXPECT_EQ(sk2.to_bytes(), orig_seed);
    std::array<uint8_t, 32> all_zeros{};
    EXPECT_EQ(sk1.to_bytes(), all_zeros);
}

}  // namespace
}  // namespace iroh::base
