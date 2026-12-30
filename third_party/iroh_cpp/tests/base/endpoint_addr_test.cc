#include "iroh/base/endpoint_addr.hpp"

#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

#include "iroh/base/postcard.hpp"

namespace iroh::base {
namespace {

TEST(EndpointAddrTest, RoundtripNewAddrType) {
    // Mirrors iroh-base/src/endpoint_addr.rs::test_roundtrip_new_addr_type:
    // forward-compatible enum { Relay=0, Ip=1, Cool(u16)=2 } deserializes old TransportAddr bytes.
    struct NewAddrType {
        uint32_t tag = 0;  // 0=Relay, 1=Ip, 2=Cool
        RelayUrl relay;
        SocketAddr ip;
        uint16_t cool = 0;

        bool operator==(const NewAddrType& o) const {
            if (tag != o.tag) return false;
            if (tag == 0) return relay == o.relay;
            if (tag == 1) return ip == o.ip;
            return cool == o.cool;
        }
        void encode(PostcardEncoder& enc) const {
            enc.write_variant(tag);
            if (tag == 0) relay.encode_postcard(enc);
            else if (tag == 1) ip.encode_postcard(enc);
            else enc.write_u16(cool);
        }
        static Result<NewAddrType, PostcardError> decode(PostcardDecoder& dec) {
            auto t = dec.read_variant();
            if (t.is_err()) return Err(std::move(t).error());
            NewAddrType out;
            out.tag = t.value();
            if (out.tag == 0) {
                auto r = RelayUrl::decode_postcard(dec);
                if (r.is_err()) return Err(std::move(r).error());
                out.relay = std::move(r).value();
            } else if (out.tag == 1) {
                auto r = SocketAddr::decode_postcard(dec);
                if (r.is_err()) return Err(std::move(r).error());
                out.ip = r.value();
            } else if (out.tag == 2) {
                auto r = dec.read_u16();
                if (r.is_err()) return Err(std::move(r).error());
                out.cool = r.value();
            } else {
                return Err(PostcardError{PostcardErrorKind::InvalidVariant, "bad tag"});
            }
            return out;
        }
    };

    auto ip = SocketAddr::parse("127.0.0.1:9").value();
    auto relay = RelayUrl::parse("https://example.com").value();
    std::vector<TransportAddr> old_vec = {
        TransportAddr::ip(ip),
        TransportAddr::relay(relay),
    };

    PostcardEncoder old_enc;
    old_enc.write_usize(old_vec.size());
    for (const auto& a : old_vec) a.encode_postcard(old_enc);

    PostcardDecoder old_dec(old_enc.bytes());
    auto count = old_dec.read_usize().value();
    ASSERT_EQ(count, 2u);
    std::vector<TransportAddr> old_back;
    for (size_t i = 0; i < count; ++i) {
        old_back.push_back(TransportAddr::decode_postcard(old_dec).value());
    }
    EXPECT_TRUE(old_dec.finish().is_ok());
    EXPECT_EQ(old_vec, old_back);

    // Roundtrip NewAddrType including new variant Cool(4).
    NewAddrType n_ip{1, {}, ip, 0};
    NewAddrType n_relay{0, relay, {}, 0};
    NewAddrType n_cool{2, {}, {}, 4};
    std::vector<NewAddrType> new_vec = {n_ip, n_relay, n_cool};

    PostcardEncoder new_enc;
    new_enc.write_usize(new_vec.size());
    for (const auto& x : new_vec) x.encode(new_enc);

    PostcardDecoder new_dec(new_enc.bytes());
    ASSERT_EQ(new_dec.read_usize().value(), 3u);
    std::vector<NewAddrType> new_back;
    for (size_t i = 0; i < 3; ++i) {
        new_back.push_back(NewAddrType::decode(new_dec).value());
    }
    EXPECT_TRUE(new_dec.finish().is_ok());
    EXPECT_EQ(new_vec, new_back);

    // Deserialize old TransportAddr wire bytes directly into Vec<NewAddrType>.
    PostcardDecoder compat_dec(old_enc.bytes());
    ASSERT_EQ(compat_dec.read_usize().value(), 2u);
    std::vector<NewAddrType> old_into_new;
    for (size_t i = 0; i < 2; ++i) {
        old_into_new.push_back(NewAddrType::decode(compat_dec).value());
    }
    EXPECT_TRUE(compat_dec.finish().is_ok());
    EXPECT_EQ(old_into_new, (std::vector<NewAddrType>{n_ip, n_relay}));
}

TEST(EndpointAddrTest, CustomAddrRoundtrip) {
    // Small id, small data (BLE MAC)
    {
        std::vector<uint8_t> data = {0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0xf6};
        auto addr = CustomAddr::from_parts(1, data);
        std::string s = addr.to_string();
        EXPECT_EQ(s, "1_a1b2c3d4e5f6");
        auto parsed = CustomAddr::from_str(s);
        ASSERT_TRUE(parsed.is_ok());
        EXPECT_EQ(addr, parsed.value());

        auto bin = addr.to_vec();
        auto from_bin = CustomAddr::from_bytes(bin);
        ASSERT_TRUE(from_bin.is_ok());
        EXPECT_EQ(addr, from_bin.value());
    }

    // Larger id, 32-byte data (Tor pubkey)
    {
        std::vector<uint8_t> data(32, 0xab);
        auto addr = CustomAddr::from_parts(42, data);
        std::string s = addr.to_string();
        EXPECT_EQ(s, "2a_abababababababababababababababababababababababababababababababab");
        auto parsed = CustomAddr::from_str(s);
        ASSERT_TRUE(parsed.is_ok());
        EXPECT_EQ(addr, parsed.value());
    }

    // Zero id, empty data
    {
        auto addr = CustomAddr::from_parts(0, {});
        EXPECT_EQ(addr.to_string(), "0_");
        auto parsed = CustomAddr::from_str("0_");
        ASSERT_TRUE(parsed.is_ok());
        EXPECT_EQ(addr, parsed.value());
    }

    // Large id
    {
        std::vector<uint8_t> data = {0x01, 0x02};
        auto addr = CustomAddr::from_parts(0xdeadbeefULL, data);
        EXPECT_EQ(addr.to_string(), "deadbeef_0102");
        auto parsed = CustomAddr::from_str("deadbeef_0102");
        ASSERT_TRUE(parsed.is_ok());
        EXPECT_EQ(addr, parsed.value());
    }
}

TEST(EndpointAddrTest, CustomAddrSerdeRoundtrip) {
    for (size_t len : {0u, 1u, 29u, 30u, 31u, 32u, 255u}) {
        std::vector<uint8_t> data(len);
        for (size_t i = 0; i < len; ++i) data[i] = static_cast<uint8_t>(i);
        auto addr = CustomAddr::from_parts(0x544f52ULL, data);

        PostcardEncoder enc;
        addr.encode_postcard(enc);

        // Must match plain (u64, bytes) postcard layout.
        PostcardEncoder expected;
        expected.write_u64(0x544f52ULL);
        expected.write_bytes(data);
        EXPECT_EQ(enc.bytes(), expected.bytes());

        PostcardDecoder dec(enc.bytes());
        auto back = CustomAddr::decode_postcard(dec);
        ASSERT_TRUE(back.is_ok());
        EXPECT_TRUE(dec.finish().is_ok());
        EXPECT_EQ(addr, back.value());

        // JSON roundtrip
        nlohmann::json j = addr;
        auto from_j = custom_addr_from_json(j);
        ASSERT_TRUE(from_j.is_ok());
        EXPECT_EQ(addr, from_j.value());
    }
}

TEST(EndpointAddrTest, CustomAddrDeserializeIsCanonical) {
    for (size_t len : {5u, 30u, 31u}) {
        std::vector<uint8_t> data(len, 9);
        auto addr = CustomAddr::from_parts(0x544f52ULL, data);
        PostcardEncoder enc;
        addr.encode_postcard(enc);
        PostcardDecoder dec(enc.bytes());
        auto back = CustomAddr::decode_postcard(dec).value();

        EXPECT_EQ(back, addr);
        std::set<CustomAddr> s = {back, addr};
        EXPECT_EQ(s.size(), 1u);
    }
}

TEST(EndpointAddrTest, CustomAddrDeserializeOversizedInlineSafe) {
    // Crafted postcard bytes matching the historical Rust inline-size overflow regression.
    PostcardEncoder crafted;
    crafted.write_u64(0x544f52ULL);
    crafted.write_u32(0);
    crafted.write_u8(255);
    std::array<uint8_t, 30> payload{};
    payload.fill(9);
    crafted.write_fixed_bytes(payload);

    PostcardDecoder dec(crafted.bytes());
    auto res = CustomAddr::decode_postcard(dec);
    if (res.is_ok()) {
        EXPECT_EQ(res.value().data().size(), res.value().to_vec().size() - 8);
        (void)res.value().to_string();
    }
}

TEST(EndpointAddrTest, EndpointAddrDeserializeArbitraryBitFlipsNeverCrash) {
    std::array<uint8_t, 32> zeros{};
    auto id = PublicKey::from_bytes(zeros).value();
    std::vector<uint8_t> custom_bytes(30, 9);
    EndpointAddr addr(id);
    addr.with_custom_addr(CustomAddr::from_parts(0x544f52ULL, custom_bytes));

    PostcardEncoder enc;
    addr.encode_postcard(enc);
    const auto& ser = enc.bytes();

    // Flipping any single bit must never crash or OOM.
    for (size_t idx = 0; idx < ser.size(); ++idx) {
        for (int bit = 0; bit < 8; ++bit) {
            auto crafted = ser;
            crafted[idx] ^= static_cast<uint8_t>(1u << bit);
            PostcardDecoder dec(crafted);
            auto parsed = EndpointAddr::decode_postcard(dec);
            if (parsed.is_ok()) {
                for (const auto& a : parsed.value().addrs) {
                    (void)a.to_string();
                    if (a.is_custom()) {
                        (void)a.as_custom().to_vec();
                    }
                }
            }
        }
    }
}

TEST(EndpointAddrTest, CustomAddrParseErrors) {
    EXPECT_TRUE(CustomAddr::from_str("abc123").is_err());
    EXPECT_TRUE(CustomAddr::from_str("xyz_0102").is_err());
    EXPECT_TRUE(CustomAddr::from_str("1_ghij").is_err());
    EXPECT_TRUE(CustomAddr::from_str("1_abc").is_err());
    EXPECT_TRUE(CustomAddr::from_bytes(std::vector<uint8_t>{1, 2, 3}).is_err());
    // VERIFY-BASE-3: reject uppercase hex id and leading zeros on id.
    EXPECT_TRUE(CustomAddr::from_str("A_0102").is_err());
    EXPECT_TRUE(CustomAddr::from_str("1F_0102").is_err());
    EXPECT_TRUE(CustomAddr::from_str("01_02").is_err());
    EXPECT_TRUE(CustomAddr::from_str("00_").is_err());
    EXPECT_TRUE(CustomAddr::from_str("0_").is_ok());
}

TEST(EndpointAddrTest, SsrfDisallowedIpPredicates) {
    // Disallowed IPv4 ranges
    for (const char* ip : {
             "0.0.0.0", "0.1.2.3", "10.0.0.1", "100.64.0.1", "100.127.255.255",
             "127.0.0.1", "127.255.255.254", "169.254.169.254", "172.16.0.1",
             "172.31.255.255", "192.0.0.1", "192.0.2.1", "192.168.1.1",
             "198.18.0.1", "198.19.255.255", "198.51.100.1", "203.0.113.1",
             "224.0.0.1", "240.0.0.1", "255.255.255.255",
         }) {
        auto parsed = Ipv4Addr::parse(ip);
        ASSERT_TRUE(parsed.is_ok()) << ip;
        EXPECT_TRUE(is_disallowed_ipv4(parsed.value())) << ip;
    }
    // Public IPv4 boundaries
    for (const char* ip : {
             "1.1.1.1", "8.8.8.8", "100.63.255.255", "100.128.0.0",
             "172.15.255.255", "172.32.0.0", "192.0.1.1", "198.17.255.255",
             "198.20.0.0", "223.255.255.255",
         }) {
        auto parsed = Ipv4Addr::parse(ip);
        ASSERT_TRUE(parsed.is_ok()) << ip;
        EXPECT_FALSE(is_disallowed_ipv4(parsed.value())) << ip;
    }

    // Disallowed IPv6 ranges (including embedded private IPv4)
    for (const char* ip : {
             "::", "::1", "::8.8.8.8", "::ffff:127.0.0.1", "::ffff:169.254.169.254",
             "::ffff:0:1.1.1.1", "64:ff9b::10.0.0.1", "64:ff9b:1::1", "100::1",
             "2001::1", "2001:db8::1", "2002:7f00:0001::1", "2002:a9fe:a9fe::1",
             "fc00::1", "fd12:3456::1", "fe80::1", "fec0::1", "ff02::1",
         }) {
        auto parsed = Ipv6Addr::parse(ip);
        ASSERT_TRUE(parsed.is_ok()) << ip;
        EXPECT_TRUE(is_disallowed_ipv6(parsed.value())) << ip;
    }
    // Public IPv6 (including embedded public IPv4)
    for (const char* ip : {
             "2606:4700:4700::1111", "2001:4860:4860::8888",
             "::ffff:8.8.8.8", "64:ff9b::1.1.1.1", "2002:0101:0101::1",
         }) {
        auto parsed = Ipv6Addr::parse(ip);
        ASSERT_TRUE(parsed.is_ok()) << ip;
        EXPECT_FALSE(is_disallowed_ipv6(parsed.value())) << ip;
    }
}

TEST(EndpointAddrTest, SocketAddrAndEndpointAddrJsonRoundtrip) {
    auto v4 = SocketAddr::parse("192.168.1.10:7842");
    ASSERT_TRUE(v4.is_ok());
    EXPECT_EQ(v4.value().to_string(), "192.168.1.10:7842");

    auto v6 = SocketAddr::parse("[2001:0db8:0000:0000::1]:443");
    ASSERT_TRUE(v6.is_ok());
    EXPECT_EQ(v6.value().to_string(), "[2001:db8::1]:443");

    // RFC 4291 / RFC 5952 IPv6 edge cases: reject embedded IPv4 before '::', format ::ffff:a.b.c.d.
    EXPECT_TRUE(Ipv6Addr::parse("127.0.0.1::1").is_err());
    auto v4_mapped = Ipv6Addr::parse("::ffff:127.0.0.1");
    ASSERT_TRUE(v4_mapped.is_ok());
    EXPECT_EQ(v4_mapped.value().to_string(), "::ffff:127.0.0.1");

    auto sk = SecretKey::generate();
    EndpointAddr ep(sk.public_key());
    ep.with_relay_url(RelayUrl::parse("https://use1-1.relay.n0.iroh.link.").value())
        .with_ip_addr(v4.value())
        .with_ip_addr(v6.value())
        .with_custom_addr(CustomAddr::from_parts(0x20, sk.public_key().as_bytes()));

    // Postcard roundtrip
    PostcardEncoder enc;
    ep.encode_postcard(enc);
    PostcardDecoder dec(enc.bytes());
    auto back = EndpointAddr::decode_postcard(dec);
    ASSERT_TRUE(back.is_ok());
    EXPECT_TRUE(dec.finish().is_ok());
    EXPECT_EQ(back.value(), ep);

    // JSON roundtrip
    nlohmann::json j = ep;
    auto from_j = endpoint_addr_from_json(j);
    ASSERT_TRUE(from_j.is_ok());
    EXPECT_EQ(from_j.value(), ep);
}

}  // namespace
}  // namespace iroh::base
