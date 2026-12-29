#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <vector>

#include "iroh/dns/dns_wire.hpp"
#include "iroh/dns/pkarr.hpp"

namespace iroh::dns {
namespace {

using base::SecretKey;

TEST(PkarrAndWireTest, Bep44SignableExactBytes) {
    const std::string dns = "test";
    auto bytes = bep44_signable(
        123456789ULL,
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(dns.data()), dns.size()));
    std::string as_str(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    EXPECT_EQ(as_str, "3:seqi123456789e1:v4:test");
}

TEST(PkarrAndWireTest, DnsWireCompressionAndMultiChunkTxt) {
    auto sk = SecretKey::generate();
    std::string origin = sk.public_key().to_z32();
    std::string fqdn = "_iroh." + origin;

    // 4 records under the same name should compress 2nd..4th names via 0xC0 0x0C pointer.
    std::vector<std::string> values = {
        "relay=https://use1-1.relay.n0.iroh.link./",
        "addr=192.0.2.1:4433",
        "addr=[2001:db8::1]:4433",
        std::string(300, 'x'),  // > 255 bytes -> multi-chunk TXT RDATA
    };
    auto encoded = encode_dns_txt_reply(fqdn, values, 30);
    ASSERT_TRUE(encoded.is_ok()) << encoded.error().message;
    // Exact compressed size: 12B header + 60B 1st name + 3*2B pointers (0xC0 0x0C)
    // + 4*10B RR headers + (42 + 20 + 24 + 302)B TXT RDATA = 506 bytes (vs 680B uncompressed).
    EXPECT_EQ(encoded.value().size(), 506u);
    // Verify 2nd RR starts with compression pointer 0xC0 0x0C (pointing to offset 12).
    const size_t rr2_offset = 12 + 60 + 10 + 42;
    ASSERT_LT(rr2_offset + 1, encoded.value().size());
    EXPECT_EQ(encoded.value()[rr2_offset], 0xC0);
    EXPECT_EQ(encoded.value()[rr2_offset + 1], 0x0C);

    auto decoded = decode_dns_packet(encoded.value());
    ASSERT_TRUE(decoded.is_ok()) << decoded.error().message;
    ASSERT_EQ(decoded.value().txt_answers.size(), 4u);
    for (size_t i = 0; i < values.size(); ++i) {
        EXPECT_EQ(decoded.value().txt_answers[i].name, fqdn);
        EXPECT_EQ(decoded.value().txt_answers[i].ttl, 30u);
        EXPECT_EQ(decoded.value().txt_answers[i].joined_text(), values[i]);
    }
    EXPECT_EQ(decoded.value().txt_answers[3].chunks.size(), 2u);
}

TEST(PkarrAndWireTest, DnsWireRejectsCompressionLoopsAndTruncation) {
    // 1. Self-pointing compression loop at offset 12 (0xC0 0x0C) in an Answer RR.
    std::vector<uint8_t> self_loop = {
        0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
        0xC0, 0x0C, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x1E, 0x00, 0x00,
    };
    auto res1 = decode_dns_packet(self_loop);
    ASSERT_TRUE(res1.is_err());
    EXPECT_EQ(res1.error().kind, DnsWireErrorKind::CompressionLoop);

    // 2. Mutual 2-node pointer cycle: offset 12 -> 14, offset 14 -> 12.
    std::vector<uint8_t> mutual_loop = {
        0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
        0xC0, 0x0E, 0xC0, 0x0C, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x1E, 0x00, 0x00,
    };
    auto res2 = decode_dns_packet(mutual_loop);
    ASSERT_TRUE(res2.is_err());
    EXPECT_EQ(res2.error().kind, DnsWireErrorKind::CompressionLoop);

    // 3. Out-of-bounds pointer and short header.
    std::vector<uint8_t> oob_ptr = {
        0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
        0xC0, 0xFF,
    };
    auto res3 = decode_dns_packet(oob_ptr);
    ASSERT_TRUE(res3.is_err());
    EXPECT_EQ(res3.error().kind, DnsWireErrorKind::InvalidPointer);

    std::vector<uint8_t> short_hdr(11, 0);
    auto res4 = decode_dns_packet(short_hdr);
    ASSERT_TRUE(res4.is_err());
    EXPECT_EQ(res4.error().kind, DnsWireErrorKind::PacketTooShort);
}

TEST(PkarrAndWireTest, SignedPacketTamperAndLimits) {
    auto sk = SecretKey::generate();
    auto pkt_res = SignedPacket::from_txt_strings(
        sk, "_iroh", {"relay=https://use1-1.relay.n0.iroh.link./"}, 30,
        Timestamp::from_micros(1700000000000000ULL));
    ASSERT_TRUE(pkt_res.is_ok()) << pkt_res.error().message;
    const auto& pkt = pkt_res.value();

    // Relay payload roundtrip (omits leading 32B pubkey).
    auto relay_payload = pkt.to_relay_payload();
    ASSERT_EQ(relay_payload.size(), pkt.as_bytes().size() - 32u);
    auto from_relay = SignedPacket::from_relay_payload(sk.public_key(), relay_payload);
    ASSERT_TRUE(from_relay.is_ok()) << from_relay.error().message;
    EXPECT_EQ(from_relay.value(), pkt);

    // Wrong public key rejects relay payload.
    auto other_sk = SecretKey::generate();
    EXPECT_TRUE(SignedPacket::from_relay_payload(other_sk.public_key(), relay_payload).is_err());

    // Tampering with signature, timestamp, or DNS byte fails verification.
    for (size_t idx : {size_t{32}, size_t{96}, pkt.as_bytes().size() - 1}) {
        std::vector<uint8_t> tampered(pkt.as_bytes().begin(), pkt.as_bytes().end());
        tampered[idx] ^= 0x01;
        auto v = SignedPacket::from_bytes(tampered);
        ASSERT_TRUE(v.is_err());
        EXPECT_EQ(v.error().kind, SignedPacketVerifyErrorKind::SignatureError);
    }

    // Too short (<104B) and too large (>1104B) rejected.
    std::vector<uint8_t> short_pkt(103, 0);
    auto r_short = SignedPacket::from_bytes(short_pkt);
    ASSERT_TRUE(r_short.is_err());
    EXPECT_EQ(r_short.error().kind, SignedPacketVerifyErrorKind::TooShort);

    std::vector<uint8_t> huge_pkt(kMaxSignedPacketSize + 1, 0);
    auto r_huge = SignedPacket::from_bytes(huge_pkt);
    ASSERT_TRUE(r_huge.is_err());
    EXPECT_EQ(r_huge.error().kind, SignedPacketVerifyErrorKind::TooLarge);

    // Building a DNS packet exceeding 1000 bytes fails with PacketTooLarge.
    std::vector<std::string> many_txts(12, "addr=" + std::string(100, 'a'));
    auto r_big_build = SignedPacket::from_txt_strings(sk, "_iroh", many_txts, 30);
    ASSERT_TRUE(r_big_build.is_err());
    EXPECT_EQ(r_big_build.error().kind, SignedPacketBuildErrorKind::PacketTooLarge);
}

TEST(PkarrAndWireTest, MonotonicTimestampAndMoreRecentThan) {
    Timestamp prev = Timestamp::now();
    for (int i = 0; i < 64; ++i) {
        Timestamp cur = Timestamp::now();
        EXPECT_GT(cur, prev);
        prev = cur;
    }

    auto sk = SecretKey::generate();
    auto p1 = SignedPacket::from_txt_strings(sk, "_iroh", {"relay=https://a.example/"}, 30,
                                             Timestamp::from_micros(1000))
                  .value();
    auto p2 = SignedPacket::from_txt_strings(sk, "_iroh", {"relay=https://a.example/"}, 30,
                                             Timestamp::from_micros(1001))
                  .value();
    auto p1_b = SignedPacket::from_txt_strings(sk, "_iroh", {"relay=https://b.example/"}, 30,
                                               Timestamp::from_micros(1000))
                    .value();

    EXPECT_TRUE(p2.more_recent_than(p1));
    EXPECT_FALSE(p1.more_recent_than(p2));
    // Equal timestamp tie-breaks lexicographically on encoded DNS packet.
    EXPECT_TRUE(p1_b.more_recent_than(p1));
    EXPECT_FALSE(p1.more_recent_than(p1_b));

    // Name normalization helpers
    std::string origin = sk.public_key().to_z32();
    EXPECT_EQ(normalize_pkarr_name(origin, "_iroh"), "_iroh." + origin);
    EXPECT_EQ(normalize_pkarr_name(origin, "_iroh."), "_iroh." + origin);
    EXPECT_EQ(normalize_pkarr_name(origin, "@"), origin);
    EXPECT_EQ(normalize_pkarr_name(origin, ""), origin);
    EXPECT_EQ(normalize_pkarr_name(origin, "_iroh." + origin), "_iroh." + origin);

    // from_parts_unchecked + all_txt_records
    auto unchecked = SignedPacket::from_parts_unchecked(
        p1.public_key().as_bytes(), p1.signature().to_bytes(), p1.timestamp(), p1.encoded_packet());
    ASSERT_TRUE(unchecked.is_ok());
    auto all = unchecked.value().all_txt_records();
    ASSERT_EQ(all.size(), 1u);
    EXPECT_EQ(all[0].first, "_iroh");
    EXPECT_EQ(all[0].second, "relay=https://a.example/");
}

}  // namespace
}  // namespace iroh::dns
