#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <map>
#include <optional>
#include <ostream>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/result.hpp"

namespace iroh::quic {

namespace detail {
/// Fills `dst` with cryptographically strong random bytes (implemented via OpenSSL RAND_bytes).
void fill_random_bytes(uint8_t* dst, size_t len);

/// FNV-1a hash over 16 IPv6 octets.
inline size_t hash_ipv6_octets(const std::array<uint8_t, 16>& octets) noexcept {
    uint64_t h = 14695981039346656037ULL;
    for (uint8_t b : octets) {
        h ^= static_cast<uint64_t>(b);
        h *= 1099511628211ULL;
    }
    return static_cast<size_t>(h);
}
}  // namespace detail

/// Prefix/L of all IPv6 Unique Local Addresses (RFC 4193).
inline constexpr uint8_t kAddrPrefixL = 0xfd;

/// Global ID used in n0's Unique Local Addresses: `fd15:70a:510b::/48`.
inline constexpr std::array<uint8_t, 5> kAddrGlobalId = {0x15, 0x07, 0x0a, 0x51, 0x0b};

/// Subnet ID for EndpointIdMappedAddr: `fd15:70a:510b:0::/64`.
inline constexpr std::array<uint8_t, 2> kEndpointIdSubnet = {0x00, 0x00};

/// Subnet ID for RelayMappedAddr: `fd15:70a:510b:1::/64`.
inline constexpr std::array<uint8_t, 2> kRelayMappedSubnet = {0x00, 0x01};

/// Subnet ID for CustomMappedAddr: `fd15:70a:510b:3::/64`.
inline constexpr std::array<uint8_t, 2> kCustomMappedSubnet = {0x00, 0x03};

/// Dummy port used for all mapped socket addresses.
inline constexpr uint16_t kDefaultFakePort = 12345;

/// Default fake IPv6 address: `fd15:70a:510b:0:ffff:ffff:ffff:ffff`.
inline constexpr base::Ipv6Addr kDefaultFakeIpv6{{
    0xfd, 0x15, 0x07, 0x0a, 0x51, 0x0b, 0x00, 0x00,
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
}};

/// Default fake socket address: `[fd15:70a:510b:0:ffff:ffff:ffff:ffff]:12345`.
inline const base::SocketAddr kDefaultFakeAddr(kDefaultFakeIpv6, kDefaultFakePort);

/// Default maximum entries in an `AddrMap` before LRU eviction (4096).
inline constexpr size_t kDefaultAddrMapCapacity = 4096;

/// Returns true if `addr` falls anywhere inside iroh's reserved synthetic ULA prefix
/// `fd15:70a:510b::/48` (used to reject spoofed external ULA addresses on real IP paths).
[[nodiscard]] bool is_iroh_mapped_ula(const base::Ipv6Addr& addr) noexcept;
[[nodiscard]] bool is_iroh_mapped_ula(const base::SocketAddr& addr) noexcept;

struct MappedAddrError {
    std::string message;
    bool operator==(const MappedAddrError& other) const = default;
};

/// IPv6 ULA mapped address representing an EndpointId across any/all paths (`fd15:70a:510b:0::/64`).
class EndpointIdMappedAddr {
public:
    EndpointIdMappedAddr() = default;

    /// Generates a new random EndpointIdMappedAddr in `fd15:70a:510b:0::/64`.
    [[nodiscard]] static EndpointIdMappedAddr generate();

    [[nodiscard]] static Result<EndpointIdMappedAddr, MappedAddrError> try_from(
        const base::Ipv6Addr& addr);
    [[nodiscard]] static Result<EndpointIdMappedAddr, MappedAddrError> try_from(
        const base::SocketAddr& addr);

    [[nodiscard]] const base::Ipv6Addr& ipv6() const noexcept { return addr_; }
    [[nodiscard]] base::SocketAddr private_socket_addr() const noexcept {
        return base::SocketAddr(addr_, kDefaultFakePort);
    }
    [[nodiscard]] std::string to_string() const;

    auto operator<=>(const EndpointIdMappedAddr& other) const = default;

private:
    explicit EndpointIdMappedAddr(base::Ipv6Addr addr) : addr_(addr) {}
    base::Ipv6Addr addr_{};
};

/// IPv6 ULA mapped address representing a `(RelayUrl, EndpointId)` path (`fd15:70a:510b:1::/64`).
class RelayMappedAddr {
public:
    RelayMappedAddr() = default;

    /// Generates a new random RelayMappedAddr in `fd15:70a:510b:1::/64`.
    [[nodiscard]] static RelayMappedAddr generate();

    [[nodiscard]] static Result<RelayMappedAddr, MappedAddrError> try_from(
        const base::Ipv6Addr& addr);
    [[nodiscard]] static Result<RelayMappedAddr, MappedAddrError> try_from(
        const base::SocketAddr& addr);

    [[nodiscard]] const base::Ipv6Addr& ipv6() const noexcept { return addr_; }
    [[nodiscard]] base::SocketAddr private_socket_addr() const noexcept {
        return base::SocketAddr(addr_, kDefaultFakePort);
    }
    [[nodiscard]] std::string to_string() const;

    auto operator<=>(const RelayMappedAddr& other) const = default;

private:
    explicit RelayMappedAddr(base::Ipv6Addr addr) : addr_(addr) {}
    base::Ipv6Addr addr_{};
};

/// IPv6 ULA mapped address representing a custom transport address (`fd15:70a:510b:3::/64`).
class CustomMappedAddr {
public:
    CustomMappedAddr() = default;

    /// Generates a new random CustomMappedAddr in `fd15:70a:510b:3::/64`.
    [[nodiscard]] static CustomMappedAddr generate();

    [[nodiscard]] static Result<CustomMappedAddr, MappedAddrError> try_from(
        const base::Ipv6Addr& addr);
    [[nodiscard]] static Result<CustomMappedAddr, MappedAddrError> try_from(
        const base::SocketAddr& addr);

    [[nodiscard]] const base::Ipv6Addr& ipv6() const noexcept { return addr_; }
    [[nodiscard]] base::SocketAddr private_socket_addr() const noexcept {
        return base::SocketAddr(addr_, kDefaultFakePort);
    }
    [[nodiscard]] std::string to_string() const;

    auto operator<=>(const CustomMappedAddr& other) const = default;

private:
    explicit CustomMappedAddr(base::Ipv6Addr addr) : addr_(addr) {}
    base::Ipv6Addr addr_{};
};

/// Classifies a SocketAddr into either one of the synthetic mapped ULA types or a real IP address.
class MultipathMappedAddr {
public:
    [[nodiscard]] static MultipathMappedAddr from_socket_addr(const base::SocketAddr& addr);

    [[nodiscard]] bool is_mixed() const noexcept {
        return std::holds_alternative<EndpointIdMappedAddr>(value_);
    }
    [[nodiscard]] bool is_relay() const noexcept {
        return std::holds_alternative<RelayMappedAddr>(value_);
    }
    [[nodiscard]] bool is_ip() const noexcept {
        return std::holds_alternative<base::SocketAddr>(value_);
    }
    [[nodiscard]] bool is_custom() const noexcept {
        return std::holds_alternative<CustomMappedAddr>(value_);
    }

    [[nodiscard]] const EndpointIdMappedAddr& as_mixed() const {
        return std::get<EndpointIdMappedAddr>(value_);
    }
    [[nodiscard]] const RelayMappedAddr& as_relay() const {
        return std::get<RelayMappedAddr>(value_);
    }
    [[nodiscard]] const base::SocketAddr& as_ip() const {
        return std::get<base::SocketAddr>(value_);
    }
    [[nodiscard]] const CustomMappedAddr& as_custom() const {
        return std::get<CustomMappedAddr>(value_);
    }

    [[nodiscard]] base::SocketAddr to_socket_addr() const noexcept;

    auto operator<=>(const MultipathMappedAddr& other) const = default;

private:
    explicit MultipathMappedAddr(EndpointIdMappedAddr a) : value_(a) {}
    explicit MultipathMappedAddr(RelayMappedAddr a) : value_(a) {}
    explicit MultipathMappedAddr(base::SocketAddr a) : value_(a) {}
    explicit MultipathMappedAddr(CustomMappedAddr a) : value_(a) {}

    std::variant<EndpointIdMappedAddr, RelayMappedAddr, base::SocketAddr, CustomMappedAddr> value_;
};

std::ostream& operator<<(std::ostream& os, const EndpointIdMappedAddr& addr);
std::ostream& operator<<(std::ostream& os, const RelayMappedAddr& addr);
std::ostream& operator<<(std::ostream& os, const CustomMappedAddr& addr);

}  // namespace iroh::quic

namespace std {
template <>
struct hash<iroh::quic::EndpointIdMappedAddr> {
    size_t operator()(const iroh::quic::EndpointIdMappedAddr& addr) const noexcept {
        return iroh::quic::detail::hash_ipv6_octets(addr.ipv6().octets);
    }
};

template <>
struct hash<iroh::quic::RelayMappedAddr> {
    size_t operator()(const iroh::quic::RelayMappedAddr& addr) const noexcept {
        return iroh::quic::detail::hash_ipv6_octets(addr.ipv6().octets);
    }
};

template <>
struct hash<iroh::quic::CustomMappedAddr> {
    size_t operator()(const iroh::quic::CustomMappedAddr& addr) const noexcept {
        return iroh::quic::detail::hash_ipv6_octets(addr.ipv6().octets);
    }
};
}  // namespace std

namespace iroh::quic {

/// Single-threaded, WASM-safe, bounded-LRU bidirectional map between a key `K` and a mapped
/// address `V`.
///
/// `V` must provide `static V generate()`, equality, and `std::hash<V>`.
/// `K` must be strictly weak ordered (`operator<` / `operator<=>`).
template <typename K, typename V>
class AddrMap {
public:
    explicit AddrMap(size_t max_entries = kDefaultAddrMapCapacity) : max_entries_(max_entries) {}

    AddrMap(const AddrMap&) = delete;
    AddrMap& operator=(const AddrMap&) = delete;

    AddrMap(AddrMap&& other) noexcept : max_entries_(other.max_entries_) {
        lru_.splice(lru_.end(), other.lru_);
        forward_ = std::move(other.forward_);
        reverse_ = std::move(other.reverse_);
        pin_counts_ = std::move(other.pin_counts_);
        other.forward_.clear();
        other.reverse_.clear();
        other.pin_counts_.clear();
        other.lru_.clear();
    }

    AddrMap& operator=(AddrMap&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        forward_.clear();
        reverse_.clear();
        pin_counts_.clear();
        lru_.clear();
        max_entries_ = other.max_entries_;
        lru_.splice(lru_.end(), other.lru_);
        forward_ = std::move(other.forward_);
        reverse_ = std::move(other.reverse_);
        pin_counts_ = std::move(other.pin_counts_);
        other.forward_.clear();
        other.reverse_.clear();
        other.pin_counts_.clear();
        other.lru_.clear();
        return *this;
    }

    /// Returns the mapped address for `key`, generating a unique random one if absent and
    /// evicting the least-recently-used entry when `size() >= capacity()`.
    [[nodiscard]] V get(const K& key) {
        auto it = forward_.find(key);
        if (it != forward_.end()) {
            lru_.splice(lru_.begin(), lru_, it->second.second);
            return it->second.first;
        }
        V candidate = V::generate();
        while (reverse_.find(candidate) != reverse_.end()) {
            candidate = V::generate();
        }
        if (max_entries_ == 0) {
            return candidate;
        }
        evict_to_fit(max_entries_ - 1);
        lru_.push_front(key);
        forward_.emplace(key, std::make_pair(candidate, lru_.begin()));
        reverse_.emplace(candidate, key);
        return candidate;
    }

    /// Looks up the mapped address for `key` without allocating a new entry.
    [[nodiscard]] std::optional<V> find(const K& key) const {
        auto it = forward_.find(key);
        if (it == forward_.end()) {
            return std::nullopt;
        }
        lru_.splice(lru_.begin(), lru_, it->second.second);
        return it->second.first;
    }

    /// Performs the reverse lookup from mapped address `addr` to its original key `K`.
    [[nodiscard]] std::optional<K> lookup(const V& addr) const {
        auto it = reverse_.find(addr);
        if (it == reverse_.end()) {
            return std::nullopt;
        }
        if (auto fit = forward_.find(it->second); fit != forward_.end()) {
            lru_.splice(lru_.begin(), lru_, fit->second.second);
        }
        return it->second;
    }

    [[nodiscard]] bool contains_key(const K& key) const {
        return forward_.find(key) != forward_.end();
    }

    [[nodiscard]] bool contains_addr(const V& addr) const {
        return reverse_.find(addr) != reverse_.end();
    }

    bool pin_key(const K& key) {
        if (forward_.find(key) == forward_.end()) {
            return false;
        }
        ++pin_counts_[key];
        return true;
    }

    bool unpin_key(const K& key) {
        auto it = pin_counts_.find(key);
        if (it == pin_counts_.end() || it->second == 0) {
            return false;
        }
        if (--it->second == 0) {
            pin_counts_.erase(it);
            evict_to_fit(max_entries_);
        }
        return true;
    }

    [[nodiscard]] bool is_pinned(const K& key) const {
        auto it = pin_counts_.find(key);
        return it != pin_counts_.end() && it->second > 0;
    }

    [[nodiscard]] size_t pin_count(const K& key) const {
        auto it = pin_counts_.find(key);
        return it != pin_counts_.end() ? it->second : 0;
    }

    [[nodiscard]] size_t pinned_size() const noexcept { return pin_counts_.size(); }

    bool remove_by_key(const K& key) {
        auto it = forward_.find(key);
        if (it == forward_.end()) {
            return false;
        }
        reverse_.erase(it->second.first);
        lru_.erase(it->second.second);
        forward_.erase(it);
        pin_counts_.erase(key);
        return true;
    }

    bool remove_by_addr(const V& addr) {
        auto it = reverse_.find(addr);
        if (it == reverse_.end()) {
            return false;
        }
        if (auto fit = forward_.find(it->second); fit != forward_.end()) {
            lru_.erase(fit->second.second);
            forward_.erase(fit);
        }
        pin_counts_.erase(it->second);
        reverse_.erase(it);
        return true;
    }

    [[nodiscard]] size_t size() const noexcept { return forward_.size(); }
    [[nodiscard]] size_t capacity() const noexcept { return max_entries_; }
    [[nodiscard]] bool empty() const noexcept { return forward_.empty(); }

    void set_capacity(size_t max_entries) {
        max_entries_ = max_entries;
        evict_to_fit(max_entries_);
    }

    void clear() {
        forward_.clear();
        reverse_.clear();
        pin_counts_.clear();
        lru_.clear();
    }

private:
    using LruList = std::list<K>;

    void evict_to_fit(size_t target_size) {
        auto it = lru_.end();
        while (forward_.size() > target_size && it != lru_.begin()) {
            --it;
            if (is_pinned(*it)) {
                continue;
            }
            if (auto fit = forward_.find(*it); fit != forward_.end()) {
                reverse_.erase(fit->second.first);
                forward_.erase(fit);
            }
            it = lru_.erase(it);
        }
    }

    size_t max_entries_ = kDefaultAddrMapCapacity;
    mutable LruList lru_;
    std::map<K, std::pair<V, typename LruList::iterator>> forward_;
    std::unordered_map<V, K> reverse_;
    std::map<K, size_t> pin_counts_;
};

}  // namespace iroh::quic
