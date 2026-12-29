#include "iroh/quic/mapped_addrs.hpp"

#include <set>
#include <utility>

#include <gtest/gtest.h>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"

namespace iroh::quic {
namespace {

TEST(MappedAddrsTest, DefaultFakeAddrMatchesIrohSpec) {
    EXPECT_EQ(kDefaultFakePort, 12345);
    ASSERT_TRUE(kDefaultFakeAddr.is_ipv6());
    EXPECT_EQ(kDefaultFakeAddr.port(), 12345);

    const auto& octets = kDefaultFakeAddr.as_ipv6().octets;
    EXPECT_EQ(octets[0], 0xfd);
    EXPECT_EQ(octets[1], 0x15);
    EXPECT_EQ(octets[2], 0x07);
    EXPECT_EQ(octets[3], 0x0a);
    EXPECT_EQ(octets[4], 0x51);
    EXPECT_EQ(octets[5], 0x0b);
    EXPECT_EQ(octets[6], 0x00);
    EXPECT_EQ(octets[7], 0x00);
    for (size_t i = 8; i < 16; ++i) {
        EXPECT_EQ(octets[i], 0xff);
    }

    auto parsed = EndpointIdMappedAddr::try_from(kDefaultFakeAddr);
    ASSERT_TRUE(parsed.is_ok());
    EXPECT_EQ(parsed.value().private_socket_addr(), kDefaultFakeAddr);
}

TEST(MappedAddrsTest, SubnetsAreDisjointAndClassifiedProperly) {
    auto ep = EndpointIdMappedAddr::generate();
    auto relay = RelayMappedAddr::generate();
    auto custom = CustomMappedAddr::generate();

    EXPECT_EQ(ep.ipv6().octets[6], 0x00);
    EXPECT_EQ(ep.ipv6().octets[7], 0x00);
    EXPECT_EQ(relay.ipv6().octets[6], 0x00);
    EXPECT_EQ(relay.ipv6().octets[7], 0x01);
    EXPECT_EQ(custom.ipv6().octets[6], 0x00);
    EXPECT_EQ(custom.ipv6().octets[7], 0x03);

    EXPECT_EQ(ep.private_socket_addr().port(), kDefaultFakePort);
    EXPECT_EQ(relay.private_socket_addr().port(), kDefaultFakePort);
    EXPECT_EQ(custom.private_socket_addr().port(), kDefaultFakePort);

    // Cross-subnet conversions must fail.
    EXPECT_TRUE(EndpointIdMappedAddr::try_from(relay.ipv6()).is_err());
    EXPECT_TRUE(EndpointIdMappedAddr::try_from(custom.ipv6()).is_err());
    EXPECT_TRUE(RelayMappedAddr::try_from(ep.ipv6()).is_err());
    EXPECT_TRUE(RelayMappedAddr::try_from(custom.ipv6()).is_err());
    EXPECT_TRUE(CustomMappedAddr::try_from(ep.ipv6()).is_err());
    EXPECT_TRUE(CustomMappedAddr::try_from(relay.ipv6()).is_err());

    // Real IPv4 and IPv6 addresses must not match mapped subnets.
    auto ipv4 = base::SocketAddr::parse("127.0.0.1:4433").value();
    auto ipv6 = base::SocketAddr::parse("[::1]:4433").value();
    EXPECT_TRUE(EndpointIdMappedAddr::try_from(ipv4).is_err());
    EXPECT_TRUE(RelayMappedAddr::try_from(ipv4).is_err());
    EXPECT_TRUE(CustomMappedAddr::try_from(ipv4).is_err());
    EXPECT_TRUE(EndpointIdMappedAddr::try_from(ipv6).is_err());

    // MultipathMappedAddr classification.
    auto m_ep = MultipathMappedAddr::from_socket_addr(ep.private_socket_addr());
    EXPECT_TRUE(m_ep.is_mixed());
    EXPECT_EQ(m_ep.as_mixed(), ep);

    auto m_relay = MultipathMappedAddr::from_socket_addr(relay.private_socket_addr());
    EXPECT_TRUE(m_relay.is_relay());
    EXPECT_EQ(m_relay.as_relay(), relay);

    auto m_custom = MultipathMappedAddr::from_socket_addr(custom.private_socket_addr());
    EXPECT_TRUE(m_custom.is_custom());
    EXPECT_EQ(m_custom.as_custom(), custom);

    auto m_v4 = MultipathMappedAddr::from_socket_addr(ipv4);
    EXPECT_TRUE(m_v4.is_ip());
    EXPECT_EQ(m_v4.as_ip(), ipv4);

    auto m_v6 = MultipathMappedAddr::from_socket_addr(ipv6);
    EXPECT_TRUE(m_v6.is_ip());
    EXPECT_EQ(m_v6.as_ip(), ipv6);
}

TEST(MappedAddrsTest, AddrMapBidirectionalLookupAndUniqueness) {
    using RelayKey = std::pair<base::RelayUrl, base::EndpointId>;
    AddrMap<RelayKey, RelayMappedAddr> relay_map;
    EXPECT_TRUE(relay_map.empty());

    auto url1 = base::RelayUrl::parse("https://use1-1.relay.n0.iroh.link.").value();
    auto url2 = base::RelayUrl::parse("https://euc1-1.relay.n0.iroh.link.").value();
    auto id1 = base::SecretKey::generate().public_key();
    auto id2 = base::SecretKey::generate().public_key();

    RelayKey k1{url1, id1};
    RelayKey k2{url2, id1};
    RelayKey k3{url1, id2};

    auto a1 = relay_map.get(k1);
    auto a1_again = relay_map.get(k1);
    EXPECT_EQ(a1, a1_again);

    auto a2 = relay_map.get(k2);
    auto a3 = relay_map.get(k3);
    EXPECT_NE(a1, a2);
    EXPECT_NE(a1, a3);
    EXPECT_NE(a2, a3);
    EXPECT_EQ(relay_map.size(), 3u);

    EXPECT_EQ(relay_map.lookup(a1), k1);
    EXPECT_EQ(relay_map.lookup(a2), k2);
    EXPECT_EQ(relay_map.lookup(a3), k3);
    EXPECT_EQ(relay_map.lookup(RelayMappedAddr::generate()), std::nullopt);

    EXPECT_TRUE(relay_map.remove_by_key(k2));
    EXPECT_FALSE(relay_map.contains_key(k2));
    EXPECT_FALSE(relay_map.contains_addr(a2));
    EXPECT_EQ(relay_map.size(), 2u);

    EXPECT_TRUE(relay_map.remove_by_addr(a3));
    EXPECT_EQ(relay_map.size(), 1u);

    relay_map.clear();
    EXPECT_TRUE(relay_map.empty());
}

TEST(MappedAddrsTest, AddrMapWithCustomAddr) {
    AddrMap<base::CustomAddr, CustomMappedAddr> custom_map;
    auto c1 = base::CustomAddr::from_str("20_01020304").value();
    auto c2 = base::CustomAddr::from_str("544f52_deadbeef").value();

    auto m1 = custom_map.get(c1);
    auto m2 = custom_map.get(c2);
    EXPECT_NE(m1, m2);
    EXPECT_EQ(custom_map.lookup(m1), c1);
    EXPECT_EQ(custom_map.lookup(m2), c2);
}

TEST(MappedAddrsTest, AddrMapBoundedLruEvictionPreservesActiveEntries) {
    AddrMap<int, RelayMappedAddr> map(3);
    EXPECT_EQ(map.capacity(), 3u);

    auto a1 = map.get(1);
    auto a2 = map.get(2);
    auto a3 = map.get(3);
    EXPECT_EQ(map.size(), 3u);

    // Touch entry 1 via lookup() so entry 2 becomes the least-recently-used entry.
    EXPECT_EQ(map.lookup(a1), 1);

    // Inserting entry 4 must evict entry 2 while keeping active entry 1 intact.
    auto a4 = map.get(4);
    EXPECT_EQ(map.size(), 3u);
    EXPECT_TRUE(map.contains_key(1));
    EXPECT_FALSE(map.contains_key(2));
    EXPECT_FALSE(map.contains_addr(a2));
    EXPECT_TRUE(map.contains_key(3));
    EXPECT_TRUE(map.contains_key(4));
    EXPECT_EQ(map.lookup(a4), 4);

    // Shrinking capacity evicts oldest remaining entries.
    map.set_capacity(1);
    EXPECT_EQ(map.size(), 1u);
    EXPECT_TRUE(map.contains_key(4));
    (void)a3;
}

TEST(MappedAddrsTest, RejectsNonFakePortAndDetectsReservedUlaPrefix) {
    auto relay = RelayMappedAddr::generate();
    base::SocketAddr wrong_port(relay.ipv6(), 9999);

    EXPECT_TRUE(RelayMappedAddr::try_from(wrong_port).is_err());
    EXPECT_TRUE(EndpointIdMappedAddr::try_from(wrong_port).is_err());
    EXPECT_TRUE(CustomMappedAddr::try_from(wrong_port).is_err());

    // MultipathMappedAddr must not silently rewrite port 9999 to 12345, while
    // is_iroh_mapped_ula still flags any address inside fd15:70a:510b::/48.
    auto classified = MultipathMappedAddr::from_socket_addr(wrong_port);
    EXPECT_TRUE(classified.is_ip());
    EXPECT_EQ(classified.to_socket_addr().port(), 9999);
    EXPECT_TRUE(is_iroh_mapped_ula(wrong_port));

    auto real_v6 = base::SocketAddr::parse("[2001:db8::1]:4433").value();
    EXPECT_FALSE(is_iroh_mapped_ula(real_v6));
}

}  // namespace
}  // namespace iroh::quic
