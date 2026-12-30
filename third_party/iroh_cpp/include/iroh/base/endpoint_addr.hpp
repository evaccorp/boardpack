#pragma once

#include <array>
#include <compare>
#include <cstdint>
#include <functional>
#include <ostream>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <nlohmann/json.hpp>

#include "iroh/base/key.hpp"
#include "iroh/base/postcard.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/base/result.hpp"

namespace iroh::base {

/// IPv4 address (4 network-order octets).
struct Ipv4Addr {
    std::array<uint8_t, 4> octets{};

    [[nodiscard]] static Result<Ipv4Addr, Error> parse(std::string_view s);
    [[nodiscard]] std::string to_string() const;

    auto operator<=>(const Ipv4Addr& other) const = default;
};

/// IPv6 address (16 network-order octets).
struct Ipv6Addr {
    std::array<uint8_t, 16> octets{};

    [[nodiscard]] static Result<Ipv6Addr, Error> parse(std::string_view s);
    /// RFC 5952 canonical compressed format (without brackets).
    [[nodiscard]] std::string to_string() const;

    auto operator<=>(const Ipv6Addr& other) const = default;
};

/// Returns true if `ip` belongs to a non-global / special-purpose IPv4 range
/// disallowed for untrusted outbound connections (RFC 6890 / SSRF defense).
[[nodiscard]] bool is_disallowed_ipv4(const Ipv4Addr& ip) noexcept;

/// Returns true if `ip` belongs to a non-global / special-purpose IPv6 range
/// or embeds a disallowed IPv4 address (RFC 6890 / SSRF defense).
[[nodiscard]] bool is_disallowed_ipv6(const Ipv6Addr& ip) noexcept;

/// IPv4 or IPv6 socket address (IP + port).
class SocketAddr {
public:
    SocketAddr() : addr_(Ipv4Addr{}), port_(0) {}
    SocketAddr(Ipv4Addr ip, uint16_t port) : addr_(ip), port_(port) {}
    SocketAddr(Ipv6Addr ip, uint16_t port) : addr_(ip), port_(port) {}

    /// Parses "a.b.c.d:port" or "[ipv6]:port".
    [[nodiscard]] static Result<SocketAddr, Error> parse(std::string_view s);

    [[nodiscard]] bool is_ipv4() const noexcept { return std::holds_alternative<Ipv4Addr>(addr_); }
    [[nodiscard]] bool is_ipv6() const noexcept { return std::holds_alternative<Ipv6Addr>(addr_); }
    [[nodiscard]] const Ipv4Addr& as_ipv4() const { return std::get<Ipv4Addr>(addr_); }
    [[nodiscard]] const Ipv6Addr& as_ipv6() const { return std::get<Ipv6Addr>(addr_); }
    [[nodiscard]] uint16_t port() const noexcept { return port_; }

    [[nodiscard]] std::string to_string() const;

    // Postcard encoding matching Rust std::net::SocketAddr (variant 0 = V4, variant 1 = V6).
    void encode_postcard(PostcardEncoder& enc) const;
    [[nodiscard]] static Result<SocketAddr, PostcardError> decode_postcard(PostcardDecoder& dec);

    auto operator<=>(const SocketAddr& other) const = default;

private:
    std::variant<Ipv4Addr, Ipv6Addr> addr_;
    uint16_t port_ = 0;
};

enum class CustomAddrParseErrorKind {
    MissingSeparator,
    InvalidId,
    InvalidData,
};

struct CustomAddrParseError {
    CustomAddrParseErrorKind kind;
    std::string message;

    bool operator==(const CustomAddrParseError& other) const = default;
};

/// Custom transport address: u64 transport id + opaque byte payload.
///
/// String format: `<lowercase_hex_id>_<lowercase_hex_data>` (no 0x prefix, no leading zeros on id).
/// Raw binary format: 8-byte little-endian u64 id followed by raw data bytes.
/// Postcard format: ULEB128 u64 id followed by ULEB128 length + raw data bytes.
class CustomAddr {
public:
    CustomAddr() = default;

    [[nodiscard]] static CustomAddr from_parts(uint64_t id, std::span<const uint8_t> data);
    [[nodiscard]] static Result<CustomAddr, CustomAddrParseError> from_str(std::string_view s);
    [[nodiscard]] static Result<CustomAddr, Error> from_bytes(std::span<const uint8_t> bytes);

    [[nodiscard]] uint64_t id() const noexcept { return id_; }
    [[nodiscard]] std::span<const uint8_t> data() const noexcept { return data_; }

    [[nodiscard]] std::string to_string() const;
    [[nodiscard]] std::vector<uint8_t> to_vec() const;

    void encode_postcard(PostcardEncoder& enc) const;
    [[nodiscard]] static Result<CustomAddr, PostcardError> decode_postcard(PostcardDecoder& dec);

    auto operator<=>(const CustomAddr& other) const = default;

private:
    uint64_t id_ = 0;
    std::vector<uint8_t> data_;
};

/// Transport address variant: Relay(0), Ip(1), Custom(2).
class TransportAddr {
public:
    static constexpr uint32_t kVariantRelay = 0;
    static constexpr uint32_t kVariantIp = 1;
    static constexpr uint32_t kVariantCustom = 2;

    TransportAddr() : value_(RelayUrl{}) {}

    [[nodiscard]] static TransportAddr relay(RelayUrl url) {
        return TransportAddr(std::move(url));
    }
    [[nodiscard]] static TransportAddr ip(SocketAddr addr) { return TransportAddr(addr); }
    [[nodiscard]] static TransportAddr custom(CustomAddr addr) {
        return TransportAddr(std::move(addr));
    }

    [[nodiscard]] bool is_relay() const noexcept {
        return std::holds_alternative<RelayUrl>(value_);
    }
    [[nodiscard]] bool is_ip() const noexcept {
        return std::holds_alternative<SocketAddr>(value_);
    }
    [[nodiscard]] bool is_custom() const noexcept {
        return std::holds_alternative<CustomAddr>(value_);
    }

    [[nodiscard]] const RelayUrl& as_relay() const { return std::get<RelayUrl>(value_); }
    [[nodiscard]] const SocketAddr& as_ip() const { return std::get<SocketAddr>(value_); }
    [[nodiscard]] const CustomAddr& as_custom() const { return std::get<CustomAddr>(value_); }

    [[nodiscard]] std::string to_string() const;

    void encode_postcard(PostcardEncoder& enc) const;
    [[nodiscard]] static Result<TransportAddr, PostcardError> decode_postcard(PostcardDecoder& dec);

    auto operator<=>(const TransportAddr& other) const = default;

private:
    explicit TransportAddr(RelayUrl url) : value_(std::move(url)) {}
    explicit TransportAddr(SocketAddr addr) : value_(addr) {}
    explicit TransportAddr(CustomAddr addr) : value_(std::move(addr)) {}

    std::variant<RelayUrl, SocketAddr, CustomAddr> value_;
};

/// Network-level addressing information for an iroh endpoint (`EndpointId` + sorted `TransportAddr`s).
struct EndpointAddr {
    EndpointId id;
    std::set<TransportAddr> addrs;

    EndpointAddr() = default;
    explicit EndpointAddr(EndpointId endpoint_id) : id(endpoint_id) {}
    EndpointAddr(EndpointId endpoint_id, std::set<TransportAddr> transport_addrs)
        : id(endpoint_id), addrs(std::move(transport_addrs)) {}

    [[nodiscard]] static EndpointAddr from_parts(EndpointId id,
                                                 std::vector<TransportAddr> transport_addrs);

    EndpointAddr& with_relay_url(RelayUrl url);
    EndpointAddr& with_ip_addr(SocketAddr addr);
    EndpointAddr& with_custom_addr(CustomAddr addr);
    EndpointAddr& with_addrs(const std::vector<TransportAddr>& transport_addrs);

    [[nodiscard]] bool is_empty() const noexcept { return addrs.empty(); }
    [[nodiscard]] std::vector<SocketAddr> ip_addrs() const;
    [[nodiscard]] std::vector<RelayUrl> relay_urls() const;
    [[nodiscard]] std::vector<CustomAddr> custom_addrs() const;

    void encode_postcard(PostcardEncoder& enc) const;
    [[nodiscard]] static Result<EndpointAddr, PostcardError> decode_postcard(PostcardDecoder& dec);

    auto operator<=>(const EndpointAddr& other) const = default;
};

std::ostream& operator<<(std::ostream& os, const SocketAddr& addr);
std::ostream& operator<<(std::ostream& os, const CustomAddr& addr);
std::ostream& operator<<(std::ostream& os, const TransportAddr& addr);

// nlohmann::json serialization matching Rust serde_json representation.
void to_json(nlohmann::json& j, const SocketAddr& addr);
[[nodiscard]] Result<SocketAddr, Error> socket_addr_from_json(const nlohmann::json& j);

void to_json(nlohmann::json& j, const CustomAddr& addr);
[[nodiscard]] Result<CustomAddr, Error> custom_addr_from_json(const nlohmann::json& j);

void to_json(nlohmann::json& j, const TransportAddr& addr);
[[nodiscard]] Result<TransportAddr, Error> transport_addr_from_json(const nlohmann::json& j);

void to_json(nlohmann::json& j, const EndpointAddr& addr);
[[nodiscard]] Result<EndpointAddr, Error> endpoint_addr_from_json(const nlohmann::json& j);

}  // namespace iroh::base
