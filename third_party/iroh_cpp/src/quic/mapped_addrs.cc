#include "iroh/quic/mapped_addrs.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>

#include <openssl/rand.h>

namespace iroh::quic {

namespace detail {
void fill_random_bytes(uint8_t* dst, size_t len) {
    if (len == 0) {
        return;
    }
    if (dst == nullptr) {
        std::abort();
    }
    constexpr size_t kMaxChunk = static_cast<size_t>(std::numeric_limits<int>::max());
    size_t offset = 0;
    while (offset < len) {
        const size_t chunk = std::min<size_t>(len - offset, kMaxChunk);
        if (RAND_bytes(dst + offset, static_cast<int>(chunk)) != 1) {
            std::abort();
        }
        offset += chunk;
    }
}
}  // namespace detail

bool is_iroh_mapped_ula(const base::Ipv6Addr& addr) noexcept {
    return addr.octets[0] == kAddrPrefixL &&
           std::equal(kAddrGlobalId.begin(), kAddrGlobalId.end(), addr.octets.begin() + 1);
}

bool is_iroh_mapped_ula(const base::SocketAddr& addr) noexcept {
    return addr.is_ipv6() && is_iroh_mapped_ula(addr.as_ipv6());
}

namespace {

base::Ipv6Addr generate_mapped_ipv6(const std::array<uint8_t, 2>& subnet) {
    base::Ipv6Addr addr{};
    addr.octets[0] = kAddrPrefixL;
    std::memcpy(addr.octets.data() + 1, kAddrGlobalId.data(), kAddrGlobalId.size());
    std::memcpy(addr.octets.data() + 6, subnet.data(), subnet.size());
    detail::fill_random_bytes(addr.octets.data() + 8, 8);
    return addr;
}

bool matches_prefix(const base::Ipv6Addr& addr, const std::array<uint8_t, 2>& subnet) {
    return addr.octets[0] == kAddrPrefixL &&
           std::equal(kAddrGlobalId.begin(), kAddrGlobalId.end(), addr.octets.begin() + 1) &&
           std::equal(subnet.begin(), subnet.end(), addr.octets.begin() + 6);
}

}  // namespace

EndpointIdMappedAddr EndpointIdMappedAddr::generate() {
    return EndpointIdMappedAddr(generate_mapped_ipv6(kEndpointIdSubnet));
}

Result<EndpointIdMappedAddr, MappedAddrError> EndpointIdMappedAddr::try_from(
    const base::Ipv6Addr& addr) {
    if (matches_prefix(addr, kEndpointIdSubnet)) {
        return EndpointIdMappedAddr(addr);
    }
    return make_err(MappedAddrError{"IPv6 address is not in EndpointIdMappedAddr subnet"});
}

Result<EndpointIdMappedAddr, MappedAddrError> EndpointIdMappedAddr::try_from(
    const base::SocketAddr& addr) {
    if (!addr.is_ipv6()) {
        return make_err(MappedAddrError{"SocketAddr is IPv4, not EndpointIdMappedAddr"});
    }
    if (addr.port() != kDefaultFakePort) {
        return make_err(MappedAddrError{"SocketAddr port does not match kDefaultFakePort"});
    }
    return try_from(addr.as_ipv6());
}

std::string EndpointIdMappedAddr::to_string() const {
    return "EndpointIdMappedAddr(" + addr_.to_string() + ")";
}

RelayMappedAddr RelayMappedAddr::generate() {
    return RelayMappedAddr(generate_mapped_ipv6(kRelayMappedSubnet));
}

Result<RelayMappedAddr, MappedAddrError> RelayMappedAddr::try_from(const base::Ipv6Addr& addr) {
    if (matches_prefix(addr, kRelayMappedSubnet)) {
        return RelayMappedAddr(addr);
    }
    return make_err(MappedAddrError{"IPv6 address is not in RelayMappedAddr subnet"});
}

Result<RelayMappedAddr, MappedAddrError> RelayMappedAddr::try_from(const base::SocketAddr& addr) {
    if (!addr.is_ipv6()) {
        return make_err(MappedAddrError{"SocketAddr is IPv4, not RelayMappedAddr"});
    }
    if (addr.port() != kDefaultFakePort) {
        return make_err(MappedAddrError{"SocketAddr port does not match kDefaultFakePort"});
    }
    return try_from(addr.as_ipv6());
}

std::string RelayMappedAddr::to_string() const {
    return "RelayMappedAddr(" + addr_.to_string() + ")";
}

CustomMappedAddr CustomMappedAddr::generate() {
    return CustomMappedAddr(generate_mapped_ipv6(kCustomMappedSubnet));
}

Result<CustomMappedAddr, MappedAddrError> CustomMappedAddr::try_from(const base::Ipv6Addr& addr) {
    if (matches_prefix(addr, kCustomMappedSubnet)) {
        return CustomMappedAddr(addr);
    }
    return make_err(MappedAddrError{"IPv6 address is not in CustomMappedAddr subnet"});
}

Result<CustomMappedAddr, MappedAddrError> CustomMappedAddr::try_from(const base::SocketAddr& addr) {
    if (!addr.is_ipv6()) {
        return make_err(MappedAddrError{"SocketAddr is IPv4, not CustomMappedAddr"});
    }
    if (addr.port() != kDefaultFakePort) {
        return make_err(MappedAddrError{"SocketAddr port does not match kDefaultFakePort"});
    }
    return try_from(addr.as_ipv6());
}

std::string CustomMappedAddr::to_string() const {
    return "CustomMappedAddr(" + addr_.to_string() + ")";
}

MultipathMappedAddr MultipathMappedAddr::from_socket_addr(const base::SocketAddr& addr) {
    if (addr.is_ipv6()) {
        if (auto mixed = EndpointIdMappedAddr::try_from(addr)) {
            return MultipathMappedAddr(mixed.value());
        }
        if (auto relay = RelayMappedAddr::try_from(addr)) {
            return MultipathMappedAddr(relay.value());
        }
        if (auto custom = CustomMappedAddr::try_from(addr)) {
            return MultipathMappedAddr(custom.value());
        }
    }
    return MultipathMappedAddr(addr);
}

base::SocketAddr MultipathMappedAddr::to_socket_addr() const noexcept {
    if (is_mixed()) {
        return as_mixed().private_socket_addr();
    }
    if (is_relay()) {
        return as_relay().private_socket_addr();
    }
    if (is_custom()) {
        return as_custom().private_socket_addr();
    }
    return as_ip();
}

std::ostream& operator<<(std::ostream& os, const EndpointIdMappedAddr& addr) {
    return os << addr.to_string();
}

std::ostream& operator<<(std::ostream& os, const RelayMappedAddr& addr) {
    return os << addr.to_string();
}

std::ostream& operator<<(std::ostream& os, const CustomMappedAddr& addr) {
    return os << addr.to_string();
}

}  // namespace iroh::quic
