#include "iroh/dns/endpoint_info.hpp"

#include <gtest/gtest.h>

#include <string>
#include <vector>

namespace iroh::dns {
namespace {

using base::CustomAddr;
using base::EndpointId;
using base::RelayUrl;
using base::SecretKey;
using base::SocketAddr;
using base::TransportAddr;

TEST(EndpointInfoTest, TxtAttrRoundtrip) {
    EndpointData endpoint_data({
        TransportAddr::relay(RelayUrl::parse("https://example.com").value()),
        TransportAddr::ip(SocketAddr::parse("127.0.0.1:1234").value()),
    });
    endpoint_data.with_user_data(UserData::from_str("foobar").value());

    auto endpoint_id =
        EndpointId::from_str("vpnk377obfvzlipnsfbqba7ywkkenc4xlpmovt5tsfujoa75zqia").value();
    auto expected = EndpointInfo::from_parts(endpoint_id, endpoint_data);
    auto attrs = expected.to_txt_attrs();
    auto actual = EndpointInfo::from_txt_attrs(attrs);
    EXPECT_EQ(expected, actual);

    // Deterministic ordering: relay, addr, user-data.
    auto strs = attrs.to_txt_strings();
    ASSERT_EQ(strs.size(), 3u);
    EXPECT_EQ(strs[0], "relay=https://example.com/");
    EXPECT_EQ(strs[1], "addr=127.0.0.1:1234");
    EXPECT_EQ(strs[2], "user-data=foobar");
}

TEST(EndpointInfoTest, SignedPacketRoundtrip) {
    auto secret_key =
        SecretKey::from_str("vpnk377obfvzlipnsfbqba7ywkkenc4xlpmovt5tsfujoa75zqia").value();
    EndpointData endpoint_data({
        TransportAddr::relay(RelayUrl::parse("https://example.com").value()),
        TransportAddr::ip(SocketAddr::parse("127.0.0.1:1234").value()),
    });
    endpoint_data.with_user_data(UserData::from_str("foobar").value());

    auto expected = EndpointInfo::from_parts(secret_key.public_key(), endpoint_data);
    auto packet_res = expected.to_pkarr_signed_packet(secret_key, 30);
    ASSERT_TRUE(packet_res.is_ok()) << packet_res.error().message;

    // Verify wire roundtrip through SignedPacket::from_bytes and relay payload.
    auto verified = SignedPacket::from_bytes(packet_res.value().as_bytes());
    ASSERT_TRUE(verified.is_ok()) << verified.error().message;

    auto actual = EndpointInfo::from_pkarr_signed_packet(verified.value());
    ASSERT_TRUE(actual.is_ok()) << actual.error().message;
    EXPECT_EQ(expected, actual.value());
}

TEST(EndpointInfoTest, TxtAttrRoundtripWithCustomAddr) {
    auto bt_addr = CustomAddr::from_parts(1, std::vector<uint8_t>{0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0xf6});
    auto tor_addr = CustomAddr::from_parts(42, std::vector<uint8_t>(32, 0xab));

    EndpointData endpoint_data({
        TransportAddr::relay(RelayUrl::parse("https://example.com").value()),
        TransportAddr::ip(SocketAddr::parse("127.0.0.1:1234").value()),
        TransportAddr::custom(bt_addr),
        TransportAddr::custom(tor_addr),
    });
    auto endpoint_id =
        EndpointId::from_str("vpnk377obfvzlipnsfbqba7ywkkenc4xlpmovt5tsfujoa75zqia").value();
    auto expected = EndpointInfo::from_parts(endpoint_id, endpoint_data);
    auto attrs = expected.to_txt_attrs();
    auto actual = EndpointInfo::from_txt_attrs(attrs);
    EXPECT_EQ(expected, actual);
}

TEST(EndpointInfoTest, SignedPacketRoundtripWithCustomAddr) {
    auto secret_key =
        SecretKey::from_str("vpnk377obfvzlipnsfbqba7ywkkenc4xlpmovt5tsfujoa75zqia").value();

    auto bt_addr = CustomAddr::from_parts(1, std::vector<uint8_t>{0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0xf6});
    auto tor_addr = CustomAddr::from_parts(42, std::vector<uint8_t>(32, 0xab));

    EndpointData endpoint_data({
        TransportAddr::relay(RelayUrl::parse("https://example.com").value()),
        TransportAddr::ip(SocketAddr::parse("127.0.0.1:1234").value()),
        TransportAddr::custom(bt_addr),
        TransportAddr::custom(tor_addr),
    });
    endpoint_data.with_user_data(UserData::from_str("foobar").value());

    auto expected = EndpointInfo::from_parts(secret_key.public_key(), endpoint_data);
    auto packet = expected.to_pkarr_signed_packet(secret_key, 30);
    ASSERT_TRUE(packet.is_ok()) << packet.error().message;
    auto actual = EndpointInfo::from_pkarr_signed_packet(packet.value());
    ASSERT_TRUE(actual.is_ok()) << actual.error().message;
    EXPECT_EQ(expected, actual.value());
}

TEST(EndpointInfoTest, FromTxtLookup) {
    const std::string name =
        "_iroh.dgjpkxyn3zyrk3zfads5duwdgbqpkwbjxfj4yt7rezidr3fijccy.dns.iroh.link.";
    const std::vector<std::string> records = {
        "addr=192.168.96.145:60165",
        "addr=213.208.157.87:60165",
        "relay=https://euw1-1.relay.iroh.network./",
    };

    auto info = EndpointInfo::from_txt_lookup(name, records);
    ASSERT_TRUE(info.is_ok()) << info.error().message;

    auto expected_id =
        EndpointId::from_str("1992d53c02cdc04566e5c0edb1ce83305cd550297953a047a445ea3264b54b18")
            .value();
    EndpointInfo expected(expected_id);
    expected.with_relay_url(RelayUrl::parse("https://euw1-1.relay.iroh.network./").value())
        .with_ip_addrs({
            SocketAddr::parse("192.168.96.145:60165").value(),
            SocketAddr::parse("213.208.157.87:60165").value(),
        });

    EXPECT_EQ(info.value(), expected);
}

TEST(EndpointInfoTest, UserDataBoundsAndUtf8) {
    std::string max_ok(UserData::kMaxLength, 'a');
    EXPECT_TRUE(UserData::from_str(max_ok).is_ok());

    std::string too_long(UserData::kMaxLength + 1, 'a');
    EXPECT_TRUE(UserData::from_str(too_long).is_err());

    std::string bad_utf8("\xFF\xFE", 2);
    EXPECT_TRUE(UserData::from_str(bad_utf8).is_err());
}

TEST(EndpointInfoTest, AddrFilterModes) {
    auto r = TransportAddr::relay(RelayUrl::parse("https://use1-1.relay.n0.iroh.link.").value());
    auto ip = TransportAddr::ip(SocketAddr::parse("127.0.0.1:4433").value());
    auto custom = TransportAddr::custom(CustomAddr::from_parts(0x20, std::vector<uint8_t>{1, 2}));
    EndpointData data({r, ip, custom});
    data.with_user_data(UserData::from_str("meta").value());

    EXPECT_EQ(data.apply_filter(AddrFilter::unfiltered()).addrs(), data.addrs());
    EXPECT_EQ(data.apply_filter(AddrFilter::relay_only()).addrs(), std::vector<TransportAddr>{r});
    EXPECT_EQ(data.apply_filter(AddrFilter::ip_only()).addrs(),
              (std::vector<TransportAddr>{ip}));
    EXPECT_EQ(data.apply_filter(AddrFilter::relay_only()).user_data(), data.user_data());

    // Custom filter reordering
    AddrFilter reversed([](const std::vector<TransportAddr>& in) {
        return std::vector<TransportAddr>(in.rbegin(), in.rend());
    });
    EXPECT_EQ(data.filtered_addrs(reversed), (std::vector<TransportAddr>{custom, ip, r}));
}

TEST(EndpointInfoTest, TxtAttrsErrorsAndMalformedValueSkipping) {
    auto sk = SecretKey::generate();
    auto id = sk.public_key();

    // Missing '=' rejected
    auto bad_fmt = TxtAttrs::from_strings(id, {"not_a_kv"});
    ASSERT_TRUE(bad_fmt.is_err());
    EXPECT_EQ(bad_fmt.error().kind, ParseErrorKind::UnexpectedFormat);

    // Unknown key rejected
    auto bad_key = TxtAttrs::from_strings(id, {"unknown=123"});
    ASSERT_TRUE(bad_key.is_err());
    EXPECT_EQ(bad_key.error().kind, ParseErrorKind::AttrFromString);

    // Wrong first label rejected
    auto bad_label = TxtAttrs::from_txt_lookup("_other." + id.to_z32() + ".dns.iroh.link.", {});
    ASSERT_TRUE(bad_label.is_err());
    EXPECT_EQ(bad_label.error().kind, ParseErrorKind::NotAnIrohRecord);

    // Too few labels rejected
    auto few_labels = TxtAttrs::from_txt_lookup("_iroh", {});
    ASSERT_TRUE(few_labels.is_err());
    EXPECT_EQ(few_labels.error().kind, ParseErrorKind::NumLabels);

    // Valid keys with malformed values are silently skipped when constructing EndpointInfo.
    auto attrs = TxtAttrs::from_strings(id, {
                                                "relay=not-a-url",
                                                "relay=https://good.example/",
                                                "addr=not-an-addr",
                                                "addr=10.0.0.1:9999",
                                            });
    ASSERT_TRUE(attrs.is_ok());
    auto info = EndpointInfo::from_txt_attrs(attrs.value());
    ASSERT_EQ(info.relay_urls().size(), 1u);
    EXPECT_EQ(info.relay_urls()[0].as_str(), "https://good.example/");
    ASSERT_EQ(info.ip_addrs().size(), 1u);
    EXPECT_EQ(info.ip_addrs()[0].to_string(), "10.0.0.1:9999");

    // ASTRA6-BASE-14: uppercase _IROH and z32 labels accepted.
    std::string upper_z32 = id.to_z32();
    for (char& c : upper_z32) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    auto upper_id = endpoint_id_from_txt_name("_IROH." + upper_z32 + ".DNS.IROH.LINK.");
    ASSERT_TRUE(upper_id.is_ok()) << upper_id.error().message;
    EXPECT_EQ(upper_id.value(), id);

    // ASTRA6-BASE-17: mismatched endpoint_id vs signing key fails.
    auto other_sk = SecretKey::generate();
    EXPECT_TRUE(attrs.value().to_pkarr_signed_packet(other_sk, 30).is_err());
}

}  // namespace
}  // namespace iroh::dns
