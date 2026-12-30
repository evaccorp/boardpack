#include <gtest/gtest.h>

#include <cstdint>
#include <limits>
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

TEST(PkarrAndWireTest, SignedPacketUncheckedAndDefaultBoundsSafety) {
    // 1. Default-constructed SignedPacket must be bounds-safe across all accessors.
    SignedPacket empty;
    EXPECT_TRUE(empty.as_bytes().empty());
    EXPECT_TRUE(empty.encoded_packet().empty());
    EXPECT_TRUE(empty.to_relay_payload().empty());
    EXPECT_EQ(empty.timestamp(), Timestamp::from_micros(0));
    EXPECT_EQ(empty.public_key(), base::PublicKey{});
    EXPECT_EQ(empty.signature(), base::Signature{});
    EXPECT_TRUE(empty.txt_records("_iroh").empty());
    EXPECT_TRUE(empty.all_txt_records().empty());
    EXPECT_FALSE(empty.more_recent_than(empty));
    EXPECT_FALSE(empty.to_string().empty());

    // 2. from_bytes_unchecked / from_parts_unchecked must reject invalid off-curve pubkeys.
    std::array<uint8_t, 32> invalid_pk{};
    invalid_pk[0] = 2;  // y = 2 is off-curve on Ed25519.
    std::array<uint8_t, 64> dummy_sig{};
    std::vector<uint8_t> valid_dns(12, 0);
    valid_dns[2] = 0x80;  // QR = 1, 0 records

    auto bad_parts = SignedPacket::from_parts_unchecked(invalid_pk, dummy_sig,
                                                        Timestamp::from_micros(1), valid_dns);
    ASSERT_TRUE(bad_parts.is_err());
    EXPECT_EQ(bad_parts.error().kind, SignedPacketVerifyErrorKind::InvalidKey);

    std::vector<uint8_t> bad_raw(kPkarrHeaderSize + valid_dns.size(), 0);
    bad_raw[0] = 2;
    bad_raw[kPkarrHeaderSize + 2] = 0x80;
    auto bad_bytes = SignedPacket::from_bytes_unchecked(bad_raw);
    ASSERT_TRUE(bad_bytes.is_err());
    EXPECT_EQ(bad_bytes.error().kind, SignedPacketVerifyErrorKind::InvalidKey);
}

TEST(PkarrAndWireTest, DnsWireRejectsForwardPointersSizeCapAndForbiddenLabelChars) {
    // 1. Forward compression pointer (offset 12 -> offset 24 where root 0x00 sits) rejected.
    std::vector<uint8_t> forward_ptr = {
        0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
        // Answer RR at offset 12: pointer to offset 24 (forward!)
        0xC0, 0x18, 0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x1E, 0x00, 0x01,
        0x00,  // offset 24: RDATA containing 0x00
    };
    auto fwd_res = decode_dns_packet(forward_ptr);
    ASSERT_TRUE(fwd_res.is_err());
    EXPECT_EQ(fwd_res.error().kind, DnsWireErrorKind::CompressionLoop);

    // 2. Valid multi-hop backward pointer chain succeeds (RR2 -> RR1 suffix).
    // Header (12B), RR1 name at 12: [1,'a', 3,'c','o','m', 0] (7B; 'com' at offset 14),
    // RR1 hdr (10B) + RDLEN=1 [0x00] (1B) => RR2 at offset 30 (0x1E): [1,'b', 0xC0, 0x0E] -> "b.com",
    // RR3 at offset 45: [1,'c', 0xC0, 0x1E] -> "c.b.com".
    std::vector<uint8_t> multi_hop = {
        0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x03, 0x00, 0x00, 0x00, 0x00,
        // RR1 (offset 12): "a.com" TXT ""
        0x01, 'a', 0x03, 'c', 'o', 'm', 0x00,
        0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x1E, 0x00, 0x01, 0x00,
        // RR2 (offset 30): "b" + ptr(14 = "com")
        0x01, 'b', 0xC0, 0x0E,
        0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x1E, 0x00, 0x01, 0x00,
        // RR3 (offset 45): "c" + ptr(30 = "b.com")
        0x01, 'c', 0xC0, 0x1E,
        0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x1E, 0x00, 0x01, 0x00,
    };
    auto hop_res = decode_dns_packet(multi_hop);
    ASSERT_TRUE(hop_res.is_ok()) << hop_res.error().message;
    ASSERT_EQ(hop_res.value().txt_answers.size(), 3u);
    EXPECT_EQ(hop_res.value().txt_answers[0].name, "a.com");
    EXPECT_EQ(hop_res.value().txt_answers[1].name, "b.com");
    EXPECT_EQ(hop_res.value().txt_answers[2].name, "c.b.com");

    // 3. Packet larger than kMaxWireDnsPacketSize (65535) rejected.
    std::vector<uint8_t> oversized(kMaxWireDnsPacketSize + 1, 0);
    auto big_res = decode_dns_packet(oversized);
    ASSERT_TRUE(big_res.is_err());
    EXPECT_EQ(big_res.error().kind, DnsWireErrorKind::PacketTooLarge);

    // 4. Literal '.' and '\0' inside a wire DNS label are rejected.
    std::vector<uint8_t> dot_in_label = {
        0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
        0x03, 'a', '.', 'b', 0x00,
        0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x1E, 0x00, 0x00,
    };
    auto dot_res = decode_dns_packet(dot_in_label);
    ASSERT_TRUE(dot_res.is_err());
    EXPECT_EQ(dot_res.error().kind, DnsWireErrorKind::InvalidName);

    std::vector<uint8_t> nul_in_label = {
        0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
        0x03, 'a', '\0', 'b', 0x00,
        0x00, 0x10, 0x00, 0x01, 0x00, 0x00, 0x00, 0x1E, 0x00, 0x00,
    };
    auto nul_res = decode_dns_packet(nul_in_label);
    ASSERT_TRUE(nul_res.is_err());
    EXPECT_EQ(nul_res.error().kind, DnsWireErrorKind::InvalidName);
}

TEST(PkarrAndWireTest, WireHardeningUtf8FramingHeaderTrailingAndPkarrChecks) {
    // ASTRA6-BASE-11: multi-byte UTF-8 split across 255B TXT chunk boundary decodes cleanly.
    std::string split_utf8(254, 'a');
    split_utf8 += "\xC3\xA9";  // 'é' spans byte 254..255 across chunks.
    auto enc_split = encode_dns_txt_reply("test.example", {split_utf8}, 30);
    ASSERT_TRUE(enc_split.is_ok()) << enc_split.error().message;
    auto dec_split = decode_dns_packet(enc_split.value());
    ASSERT_TRUE(dec_split.is_ok()) << dec_split.error().message;
    ASSERT_EQ(dec_split.value().txt_answers.size(), 1u);
    EXPECT_EQ(dec_split.value().txt_answers[0].joined_text(), split_utf8);

    // Invalid UTF-8 and NUL in encode_dns_txt_reply name rejected.
    EXPECT_TRUE(encode_dns_txt_reply(std::string_view("a\0b", 3), {"x"}, 30).is_err());
    EXPECT_TRUE(encode_dns_txt_reply("\xFF\xFE", {"x"}, 30).is_err());

    // ASTRA6-BASE-12: rdlen == 0 rejected in Answer, Authority, Additional; bad framing in
    // Authority/non-IN TXT rejected.
    auto make_rr_pkt = [](uint16_t an, uint16_t ns, uint16_t ar, uint16_t rr_class,
                          const std::vector<uint8_t>& rdata) {
        std::vector<uint8_t> pkt = {
            0x00, 0x00, 0x80, 0x00,
            0x00, 0x00,
            static_cast<uint8_t>(an >> 8), static_cast<uint8_t>(an & 0xFF),
            static_cast<uint8_t>(ns >> 8), static_cast<uint8_t>(ns & 0xFF),
            static_cast<uint8_t>(ar >> 8), static_cast<uint8_t>(ar & 0xFF),
            0x01, 'a', 0x00,
            0x00, 0x10,
            static_cast<uint8_t>(rr_class >> 8), static_cast<uint8_t>(rr_class & 0xFF),
            0x00, 0x00, 0x00, 0x1E,
            static_cast<uint8_t>(rdata.size() >> 8), static_cast<uint8_t>(rdata.size() & 0xFF),
        };
        pkt.insert(pkt.end(), rdata.begin(), rdata.end());
        return pkt;
    };
    EXPECT_TRUE(decode_dns_packet(make_rr_pkt(1, 0, 0, kDnsClassIn, {})).is_err());
    EXPECT_TRUE(decode_dns_packet(make_rr_pkt(0, 1, 0, kDnsClassIn, {})).is_err());
    EXPECT_TRUE(decode_dns_packet(make_rr_pkt(0, 0, 1, kDnsClassIn, {})).is_err());
    EXPECT_TRUE(decode_dns_packet(make_rr_pkt(0, 1, 0, kDnsClassIn, {0x05, 'a'})).is_err());
    EXPECT_TRUE(decode_dns_packet(make_rr_pkt(1, 0, 0, 3, {0x05, 'a'})).is_err());  // CH class

    // ASTRA6-BASE-13: trailing bytes rejected.
    std::vector<uint8_t> with_trailing(13, 0);
    with_trailing[2] = 0x80;
    auto trail_res = decode_dns_packet(with_trailing);
    ASSERT_TRUE(trail_res.is_err());
    EXPECT_EQ(trail_res.error().kind, DnsWireErrorKind::TrailingBytes);

    // ASTRA6-BASE-15: huge TXT value rejected with PacketTooLarge before allocating RDATA.
    auto huge_txt = encode_dns_txt_reply("a.example", {std::string(70000, 'x')}, 30);
    ASSERT_TRUE(huge_txt.is_err());
    EXPECT_EQ(huge_txt.error().kind, DnsWireErrorKind::PacketTooLarge);

    // VERIFY-BASE-1: QR=1, OPCODE=0, TC=0, RCODE=0 required; AA/RD/RA/AD/CD allowed.
    for (uint16_t bad_flags : {uint16_t{0x0000}, uint16_t{0x8800}, uint16_t{0x8200},
                               uint16_t{0x8003}}) {
        std::vector<uint8_t> hdr(12, 0);
        hdr[2] = static_cast<uint8_t>(bad_flags >> 8);
        hdr[3] = static_cast<uint8_t>(bad_flags & 0xFF);
        auto res = decode_dns_packet(hdr);
        ASSERT_TRUE(res.is_err()) << std::hex << bad_flags;
        EXPECT_EQ(res.error().kind, DnsWireErrorKind::InvalidHeader);
    }
    {
        std::vector<uint8_t> hdr(12, 0);
        // QR=1 | AA | RD | RA | AD | CD (0x85B0)
        hdr[2] = 0x85;
        hdr[3] = 0xB0;
        EXPECT_TRUE(decode_dns_packet(hdr).is_ok());
    }

    // ASTRA6-BASE-14: case-insensitive _iroh / origin / name normalization.
    auto sk = SecretKey::generate();
    std::string origin = sk.public_key().to_z32();
    std::string upper_origin = origin;
    for (char& c : upper_origin) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    EXPECT_EQ(normalize_pkarr_name(upper_origin, "_IROH." + upper_origin), "_iroh." + origin);

    // ASTRA6-BASE-16: reject timestamps > INT64_MAX.
    const uint64_t over_max = static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1;
    EXPECT_TRUE(SignedPacket::from_txt_strings(sk, "_iroh", {"relay=https://a.example/"}, 30,
                                               Timestamp::from_micros(over_max))
                    .is_err());
    auto good_pkt = SignedPacket::from_txt_strings(sk, "_iroh", {"relay=https://a.example/"}, 30,
                                                   Timestamp::from_micros(1234))
                        .value();
    auto bad_parts = SignedPacket::from_parts_unchecked(
        good_pkt.public_key().as_bytes(), good_pkt.signature().to_bytes(),
        Timestamp::from_micros(over_max), good_pkt.encoded_packet());
    ASSERT_TRUE(bad_parts.is_err());
    EXPECT_EQ(bad_parts.error().kind, SignedPacketVerifyErrorKind::InvalidTimestamp);

    // ASTRA6-BASE-18: out-of-zone TXT records skipped in all_txt_records().
    auto foreign_dns = encode_dns_txt_reply("_iroh.otherzone.example", {"k=v"}, 30).value();
    auto foreign_pkt = SignedPacket::from_parts_unchecked(
                           good_pkt.public_key().as_bytes(), good_pkt.signature().to_bytes(),
                           Timestamp::from_micros(1234), foreign_dns)
                           .value();
    EXPECT_TRUE(foreign_pkt.all_txt_records().empty());
}

}  // namespace
}  // namespace iroh::dns
