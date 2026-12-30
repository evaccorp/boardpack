#include "iroh/base/endpoint_addr.hpp"

#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstring>

#include "iroh/base/encoding.hpp"

namespace iroh::base {
namespace {

bool parse_u16_strict(std::string_view s, uint16_t& out) {
    if (s.empty() || s.size() > 5) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    uint32_t v = 0;
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || ptr != s.data() + s.size() || v > 65535) return false;
    out = static_cast<uint16_t>(v);
    return true;
}

bool parse_hex_u16(std::string_view s, uint16_t& out) {
    if (s.empty() || s.size() > 4) return false;
    uint32_t v = 0;
    for (char c : s) {
        uint32_t d = 0;
        if (c >= '0' && c <= '9') {
            d = static_cast<uint32_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = static_cast<uint32_t>(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            d = static_cast<uint32_t>(c - 'A' + 10);
        } else {
            return false;
        }
        v = (v << 4) | d;
    }
    out = static_cast<uint16_t>(v);
    return true;
}

}  // namespace

// --- Ipv4Addr ---

Result<Ipv4Addr, Error> Ipv4Addr::parse(std::string_view s) {
    Ipv4Addr out{};
    size_t pos = 0;
    for (int i = 0; i < 4; ++i) {
        size_t dot = s.find('.', pos);
        if (i < 3 && dot == std::string_view::npos) {
            return Err(Error{"invalid IPv4 address"});
        }
        if (i == 3 && dot != std::string_view::npos) {
            return Err(Error{"invalid IPv4 address"});
        }
        std::string_view part =
            (dot == std::string_view::npos) ? s.substr(pos) : s.substr(pos, dot - pos);
        if (part.empty() || part.size() > 3) {
            return Err(Error{"invalid IPv4 octet"});
        }
        if (part.size() > 1 && part[0] == '0') {
            return Err(Error{"leading zero in IPv4 octet"});
        }
        for (char c : part) {
            if (c < '0' || c > '9') return Err(Error{"invalid IPv4 octet"});
        }
        uint32_t v = 0;
        auto [ptr, ec] = std::from_chars(part.data(), part.data() + part.size(), v);
        if (ec != std::errc{} || ptr != part.data() + part.size() || v > 255) {
            return Err(Error{"IPv4 octet out of range"});
        }
        out.octets[static_cast<size_t>(i)] = static_cast<uint8_t>(v);
        pos = dot + 1;
    }
    return out;
}

std::string Ipv4Addr::to_string() const {
    return std::to_string(octets[0]) + "." + std::to_string(octets[1]) + "." +
           std::to_string(octets[2]) + "." + std::to_string(octets[3]);
}

bool is_disallowed_ipv4(const Ipv4Addr& ip) noexcept {
    const uint8_t a = ip.octets[0];
    const uint8_t b = ip.octets[1];
    const uint8_t c = ip.octets[2];
    if (a == 0) return true;                                  // 0.0.0.0/8
    if (a == 10) return true;                                 // 10.0.0.0/8
    if (a == 100 && (b & 0xC0u) == 64) return true;           // 100.64.0.0/10
    if (a == 127) return true;                                // 127.0.0.0/8
    if (a == 169 && b == 254) return true;                    // 169.254.0.0/16
    if (a == 172 && (b & 0xF0u) == 16) return true;           // 172.16.0.0/12
    if (a == 192 && b == 0 && c == 0) return true;            // 192.0.0.0/24
    if (a == 192 && b == 0 && c == 2) return true;            // 192.0.2.0/24
    if (a == 192 && b == 168) return true;                    // 192.168.0.0/16
    if (a == 198 && (b == 18 || b == 19)) return true;        // 198.18.0.0/15
    if (a == 198 && b == 51 && c == 100) return true;         // 198.51.100.0/24
    if (a == 203 && b == 0 && c == 113) return true;          // 203.0.113.0/24
    if (a >= 224) return true;                                // 224.0.0.0/4..255.255.255.255
    return false;
}

bool is_disallowed_ipv6(const Ipv6Addr& ip) noexcept {
    const auto& b = ip.octets;
    const bool zero_0_7 = b[0] == 0 && b[1] == 0 && b[2] == 0 && b[3] == 0 &&
                          b[4] == 0 && b[5] == 0 && b[6] == 0 && b[7] == 0;
    const bool zero_8_9 = b[8] == 0 && b[9] == 0;
    const bool zero_10_11 = b[10] == 0 && b[11] == 0;

    // ::/96 (includes ::, ::1, deprecated IPv4-compatible)
    if (zero_0_7 && zero_8_9 && zero_10_11) return true;
    // ::ffff:0:0/96 (IPv4-mapped)
    if (zero_0_7 && zero_8_9 && b[10] == 0xFFu && b[11] == 0xFFu) {
        return is_disallowed_ipv4(Ipv4Addr{{b[12], b[13], b[14], b[15]}});
    }
    // ::ffff:0:0:0/96 (RFC 6890 non-global IPv4-translated)
    if (zero_0_7 && b[8] == 0xFFu && b[9] == 0xFFu && zero_10_11) return true;
    // 64:ff9b::/96 (NAT64 well-known prefix)
    if (b[0] == 0x00u && b[1] == 0x64u && b[2] == 0xFFu && b[3] == 0x9Bu &&
        b[4] == 0 && b[5] == 0 && b[6] == 0 && b[7] == 0 && zero_8_9 && zero_10_11) {
        return is_disallowed_ipv4(Ipv4Addr{{b[12], b[13], b[14], b[15]}});
    }
    // 64:ff9b:1::/48 (NAT64 local-use)
    if (b[0] == 0x00u && b[1] == 0x64u && b[2] == 0xFFu && b[3] == 0x9Bu &&
        b[4] == 0x00u && b[5] == 0x01u) {
        return true;
    }
    // 100::/64 (discard-only)
    if (b[0] == 0x01u && b[1] == 0x00u && b[2] == 0 && b[3] == 0 &&
        b[4] == 0 && b[5] == 0 && b[6] == 0 && b[7] == 0) {
        return true;
    }
    // 2001::/32 (Teredo)
    if (b[0] == 0x20u && b[1] == 0x01u && b[2] == 0x00u && b[3] == 0x00u) return true;
    // 2001:db8::/32 (documentation)
    if (b[0] == 0x20u && b[1] == 0x01u && b[2] == 0x0Du && b[3] == 0xB8u) return true;
    // 2002::/16 (6to4)
    if (b[0] == 0x20u && b[1] == 0x02u) {
        return is_disallowed_ipv4(Ipv4Addr{{b[2], b[3], b[4], b[5]}});
    }
    // fc00::/7 (ULA)
    if ((b[0] & 0xFEu) == 0xFCu) return true;
    // fe80::/10 (link-local)
    if (b[0] == 0xFEu && (b[1] & 0xC0u) == 0x80u) return true;
    // fec0::/10 (deprecated site-local)
    if (b[0] == 0xFEu && (b[1] & 0xC0u) == 0xC0u) return true;
    // ff00::/8 (multicast)
    if (b[0] == 0xFFu) return true;
    return false;
}

// --- Ipv6Addr ---

Result<Ipv6Addr, Error> Ipv6Addr::parse(std::string_view s) {
    if (s.empty()) {
        return Err(Error{"empty IPv6 address"});
    }
    std::vector<uint16_t> left;
    std::vector<uint16_t> right;
    bool seen_double_colon = false;

    auto parse_side = [](std::string_view part, std::vector<uint16_t>& groups,
                         bool allow_ipv4) -> bool {
        if (part.empty()) return true;
        size_t pos = 0;
        while (pos <= part.size()) {
            size_t colon = part.find(':', pos);
            std::string_view tok =
                (colon == std::string_view::npos) ? part.substr(pos) : part.substr(pos, colon - pos);
            if (tok.empty()) return false;
            // Support embedded trailing IPv4 ONLY at the end of the address (RFC 4291).
            if (allow_ipv4 && colon == std::string_view::npos &&
                tok.find('.') != std::string_view::npos) {
                auto v4 = Ipv4Addr::parse(tok);
                if (v4.is_err()) return false;
                const auto& o = v4.value().octets;
                groups.push_back(static_cast<uint16_t>((uint16_t(o[0]) << 8) | o[1]));
                groups.push_back(static_cast<uint16_t>((uint16_t(o[2]) << 8) | o[3]));
                return true;
            }
            uint16_t g = 0;
            if (!parse_hex_u16(tok, g)) return false;
            groups.push_back(g);
            if (colon == std::string_view::npos) break;
            pos = colon + 1;
        }
        return true;
    };

    size_t dc = s.find("::");
    if (dc != std::string_view::npos) {
        // Cannot have more than one "::"
        if (s.find("::", dc + 2) != std::string_view::npos) {
            return Err(Error{"multiple '::' in IPv6 address"});
        }
        seen_double_colon = true;
        if (!parse_side(s.substr(0, dc), left, false) ||
            !parse_side(s.substr(dc + 2), right, true)) {
            return Err(Error{"invalid IPv6 group"});
        }
    } else {
        if (!parse_side(s, left, true)) {
            return Err(Error{"invalid IPv6 group"});
        }
    }

    std::array<uint16_t, 8> words{};
    if (seen_double_colon) {
        if (left.size() + right.size() >= 8) {
            return Err(Error{"too many groups in compressed IPv6 address"});
        }
        for (size_t i = 0; i < left.size(); ++i) {
            words[i] = left[i];
        }
        size_t start_right = 8 - right.size();
        for (size_t i = 0; i < right.size(); ++i) {
            words[start_right + i] = right[i];
        }
    } else {
        if (left.size() != 8) {
            return Err(Error{"expected 8 groups in IPv6 address"});
        }
        for (size_t i = 0; i < 8; ++i) {
            words[i] = left[i];
        }
    }

    Ipv6Addr out{};
    for (size_t i = 0; i < 8; ++i) {
        out.octets[i * 2] = static_cast<uint8_t>(words[i] >> 8);
        out.octets[i * 2 + 1] = static_cast<uint8_t>(words[i] & 0xFFU);
    }
    return out;
}

std::string Ipv6Addr::to_string() const {
    std::array<uint16_t, 8> words{};
    for (size_t i = 0; i < 8; ++i) {
        words[i] = static_cast<uint16_t>((uint16_t(octets[i * 2]) << 8) | octets[i * 2 + 1]);
    }
    // RFC 5952 §5: format IPv4-mapped addresses (::ffff:a.b.c.d) with dotted-quad suffix.
    if (words[0] == 0 && words[1] == 0 && words[2] == 0 && words[3] == 0 && words[4] == 0 &&
        words[5] == 0xFFFFU) {
        Ipv4Addr mapped{{octets[12], octets[13], octets[14], octets[15]}};
        return "::ffff:" + mapped.to_string();
    }
    // RFC 5952: find longest run of consecutive zero words (length >= 2); tie goes to first.
    size_t best_start = 8;
    size_t best_len = 0;
    size_t cur_start = 0;
    size_t cur_len = 0;
    for (size_t i = 0; i < 8; ++i) {
        if (words[i] == 0) {
            if (cur_len == 0) cur_start = i;
            ++cur_len;
            if (cur_len > best_len) {
                best_len = cur_len;
                best_start = cur_start;
            }
        } else {
            cur_len = 0;
        }
    }
    if (best_len < 2) {
        best_start = 8;
        best_len = 0;
    }

    std::string out;
    for (size_t i = 0; i < 8;) {
        if (i == best_start) {
            out += "::";
            i += best_len;
            continue;
        }
        if (i > 0 && i != best_start + best_len) {
            out.push_back(':');
        }
        char buf[8];
        std::snprintf(buf, sizeof(buf), "%x", static_cast<unsigned>(words[i]));
        out += buf;
        ++i;
    }
    return out;
}

// --- SocketAddr ---

Result<SocketAddr, Error> SocketAddr::parse(std::string_view s) {
    if (s.empty()) {
        return Err(Error{"empty SocketAddr"});
    }
    if (s.front() == '[') {
        size_t close = s.find(']');
        if (close == std::string_view::npos || close + 2 >= s.size() || s[close + 1] != ':') {
            return Err(Error{"invalid IPv6 SocketAddr"});
        }
        auto v6 = Ipv6Addr::parse(s.substr(1, close - 1));
        if (v6.is_err()) return Err(std::move(v6).error());
        uint16_t port = 0;
        if (!parse_u16_strict(s.substr(close + 2), port)) {
            return Err(Error{"invalid port in IPv6 SocketAddr"});
        }
        return SocketAddr(v6.value(), port);
    }
    size_t colon = s.rfind(':');
    if (colon == std::string_view::npos) {
        return Err(Error{"missing port in SocketAddr"});
    }
    auto v4 = Ipv4Addr::parse(s.substr(0, colon));
    if (v4.is_err()) return Err(std::move(v4).error());
    uint16_t port = 0;
    if (!parse_u16_strict(s.substr(colon + 1), port)) {
        return Err(Error{"invalid port in IPv4 SocketAddr"});
    }
    return SocketAddr(v4.value(), port);
}

std::string SocketAddr::to_string() const {
    if (is_ipv4()) {
        return as_ipv4().to_string() + ":" + std::to_string(port_);
    }
    return "[" + as_ipv6().to_string() + "]:" + std::to_string(port_);
}

void SocketAddr::encode_postcard(PostcardEncoder& enc) const {
    if (is_ipv4()) {
        enc.write_variant(0);
        enc.write_fixed_bytes(as_ipv4().octets);
        enc.write_u16(port_);
    } else {
        enc.write_variant(1);
        enc.write_fixed_bytes(as_ipv6().octets);
        enc.write_u16(port_);
    }
}

Result<SocketAddr, PostcardError> SocketAddr::decode_postcard(PostcardDecoder& dec) {
    auto variant = dec.read_variant();
    if (variant.is_err()) return Err(std::move(variant).error());
    if (variant.value() == 0) {
        auto octets = dec.read_fixed_array<4>();
        if (octets.is_err()) return Err(std::move(octets).error());
        auto port = dec.read_u16();
        if (port.is_err()) return Err(std::move(port).error());
        return SocketAddr(Ipv4Addr{octets.value()}, port.value());
    }
    if (variant.value() == 1) {
        auto octets = dec.read_fixed_array<16>();
        if (octets.is_err()) return Err(std::move(octets).error());
        auto port = dec.read_u16();
        if (port.is_err()) return Err(std::move(port).error());
        return SocketAddr(Ipv6Addr{octets.value()}, port.value());
    }
    return Err(PostcardError{PostcardErrorKind::InvalidVariant, "invalid SocketAddr variant"});
}

// --- CustomAddr ---

CustomAddr CustomAddr::from_parts(uint64_t id, std::span<const uint8_t> data) {
    CustomAddr addr;
    addr.id_ = id;
    addr.data_.assign(data.begin(), data.end());
    return addr;
}

Result<CustomAddr, CustomAddrParseError> CustomAddr::from_str(std::string_view s) {
    size_t sep = s.find('_');
    if (sep == std::string_view::npos) {
        return Err(
            CustomAddrParseError{CustomAddrParseErrorKind::MissingSeparator, "missing '_' separator"});
    }
    std::string_view id_str = s.substr(0, sep);
    std::string_view data_str = s.substr(sep + 1);
    if (id_str.empty() || id_str.size() > 16 || (id_str.size() > 1 && id_str[0] == '0')) {
        return Err(CustomAddrParseError{CustomAddrParseErrorKind::InvalidId, "invalid id"});
    }
    uint64_t id = 0;
    for (char c : id_str) {
        uint64_t d = 0;
        if (c >= '0' && c <= '9') {
            d = static_cast<uint64_t>(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = static_cast<uint64_t>(c - 'a' + 10);
        } else {
            return Err(CustomAddrParseError{CustomAddrParseErrorKind::InvalidId, "invalid id"});
        }
        id = (id << 4) | d;
    }
    auto data = hex_decode_lower(data_str);
    if (data.is_err()) {
        return Err(CustomAddrParseError{CustomAddrParseErrorKind::InvalidData, "invalid data"});
    }
    return from_parts(id, data.value());
}

Result<CustomAddr, Error> CustomAddr::from_bytes(std::span<const uint8_t> bytes) {
    if (bytes.size() < 8) {
        return Err(Error{"data too short"});
    }
    uint64_t id = 0;
    for (int i = 7; i >= 0; --i) {
        id = (id << 8) | static_cast<uint64_t>(bytes[static_cast<size_t>(i)]);
    }
    return from_parts(id, bytes.subspan(8));
}

std::string CustomAddr::to_string() const {
    char id_buf[24];
    std::snprintf(id_buf, sizeof(id_buf), "%llx", static_cast<unsigned long long>(id_));
    return std::string(id_buf) + "_" + hex_encode_lower(data_);
}

std::vector<uint8_t> CustomAddr::to_vec() const {
    std::vector<uint8_t> out(8 + data_.size());
    for (size_t i = 0; i < 8; ++i) {
        out[i] = static_cast<uint8_t>((id_ >> (i * 8)) & 0xFFU);
    }
    if (!data_.empty()) {
        std::memcpy(out.data() + 8, data_.data(), data_.size());
    }
    return out;
}

void CustomAddr::encode_postcard(PostcardEncoder& enc) const {
    enc.write_u64(id_);
    enc.write_bytes(data_);
}

Result<CustomAddr, PostcardError> CustomAddr::decode_postcard(PostcardDecoder& dec) {
    auto id = dec.read_u64();
    if (id.is_err()) return Err(std::move(id).error());
    auto data = dec.read_bytes();
    if (data.is_err()) return Err(std::move(data).error());
    return from_parts(id.value(), data.value());
}

// --- TransportAddr ---

std::string TransportAddr::to_string() const {
    if (is_relay()) return "relay:" + as_relay().as_str();
    if (is_ip()) return "ip:" + as_ip().to_string();
    return "custom:" + as_custom().to_string();
}

void TransportAddr::encode_postcard(PostcardEncoder& enc) const {
    if (is_relay()) {
        enc.write_variant(kVariantRelay);
        as_relay().encode_postcard(enc);
    } else if (is_ip()) {
        enc.write_variant(kVariantIp);
        as_ip().encode_postcard(enc);
    } else {
        enc.write_variant(kVariantCustom);
        as_custom().encode_postcard(enc);
    }
}

Result<TransportAddr, PostcardError> TransportAddr::decode_postcard(PostcardDecoder& dec) {
    auto variant = dec.read_variant();
    if (variant.is_err()) return Err(std::move(variant).error());
    switch (variant.value()) {
        case kVariantRelay: {
            auto r = RelayUrl::decode_postcard(dec);
            if (r.is_err()) return Err(std::move(r).error());
            return TransportAddr::relay(std::move(r).value());
        }
        case kVariantIp: {
            auto r = SocketAddr::decode_postcard(dec);
            if (r.is_err()) return Err(std::move(r).error());
            return TransportAddr::ip(r.value());
        }
        case kVariantCustom: {
            auto r = CustomAddr::decode_postcard(dec);
            if (r.is_err()) return Err(std::move(r).error());
            return TransportAddr::custom(std::move(r).value());
        }
        default:
            return Err(
                PostcardError{PostcardErrorKind::InvalidVariant, "unknown TransportAddr variant"});
    }
}

// --- EndpointAddr ---

EndpointAddr EndpointAddr::from_parts(EndpointId id, std::vector<TransportAddr> transport_addrs) {
    EndpointAddr out(id);
    for (auto& a : transport_addrs) {
        out.addrs.insert(std::move(a));
    }
    return out;
}

EndpointAddr& EndpointAddr::with_relay_url(RelayUrl url) {
    addrs.insert(TransportAddr::relay(std::move(url)));
    return *this;
}

EndpointAddr& EndpointAddr::with_ip_addr(SocketAddr addr) {
    addrs.insert(TransportAddr::ip(addr));
    return *this;
}

EndpointAddr& EndpointAddr::with_custom_addr(CustomAddr addr) {
    addrs.insert(TransportAddr::custom(std::move(addr)));
    return *this;
}

EndpointAddr& EndpointAddr::with_addrs(const std::vector<TransportAddr>& transport_addrs) {
    for (const auto& a : transport_addrs) {
        addrs.insert(a);
    }
    return *this;
}

std::vector<SocketAddr> EndpointAddr::ip_addrs() const {
    std::vector<SocketAddr> out;
    for (const auto& a : addrs) {
        if (a.is_ip()) out.push_back(a.as_ip());
    }
    return out;
}

std::vector<RelayUrl> EndpointAddr::relay_urls() const {
    std::vector<RelayUrl> out;
    for (const auto& a : addrs) {
        if (a.is_relay()) out.push_back(a.as_relay());
    }
    return out;
}

std::vector<CustomAddr> EndpointAddr::custom_addrs() const {
    std::vector<CustomAddr> out;
    for (const auto& a : addrs) {
        if (a.is_custom()) out.push_back(a.as_custom());
    }
    return out;
}

void EndpointAddr::encode_postcard(PostcardEncoder& enc) const {
    id.encode_postcard(enc);
    enc.write_usize(addrs.size());
    for (const auto& a : addrs) {
        a.encode_postcard(enc);
    }
}

Result<EndpointAddr, PostcardError> EndpointAddr::decode_postcard(PostcardDecoder& dec) {
    auto id_res = PublicKey::decode_postcard(dec);
    if (id_res.is_err()) return Err(std::move(id_res).error());

    auto count_res = dec.read_usize();
    if (count_res.is_err()) return Err(std::move(count_res).error());
    size_t count = count_res.value();
    // Each TransportAddr takes at least 1 byte; reject impossible counts before looping.
    if (count > dec.remaining()) {
        return Err(PostcardError{PostcardErrorKind::UnexpectedEnd,
                                 "EndpointAddr addrs count exceeds remaining bytes"});
    }

    EndpointAddr out(id_res.value());
    for (size_t i = 0; i < count; ++i) {
        auto addr_res = TransportAddr::decode_postcard(dec);
        if (addr_res.is_err()) return Err(std::move(addr_res).error());
        out.addrs.insert(std::move(addr_res).value());
    }
    return out;
}

std::ostream& operator<<(std::ostream& os, const SocketAddr& addr) {
    return os << addr.to_string();
}

std::ostream& operator<<(std::ostream& os, const CustomAddr& addr) {
    return os << addr.to_string();
}

std::ostream& operator<<(std::ostream& os, const TransportAddr& addr) {
    return os << addr.to_string();
}

// --- JSON ---

void to_json(nlohmann::json& j, const SocketAddr& addr) {
    j = addr.to_string();
}

Result<SocketAddr, Error> socket_addr_from_json(const nlohmann::json& j) {
    if (!j.is_string()) return Err(Error{"expected string for SocketAddr"});
    return SocketAddr::parse(j.get<std::string>());
}

void to_json(nlohmann::json& j, const CustomAddr& addr) {
    j = nlohmann::json{
        {"id", addr.id()},
        {"data", std::vector<uint8_t>(addr.data().begin(), addr.data().end())},
    };
}

Result<CustomAddr, Error> custom_addr_from_json(const nlohmann::json& j) {
    if (!j.is_object() || !j.contains("id") || !j.contains("data")) {
        return Err(Error{"expected object with 'id' and 'data' for CustomAddr"});
    }
    if (!j["id"].is_number_unsigned() || !j["data"].is_array()) {
        return Err(Error{"invalid 'id' or 'data' types for CustomAddr"});
    }
    uint64_t id = j["id"].get<uint64_t>();
    std::vector<uint8_t> data;
    data.reserve(j["data"].size());
    for (const auto& elem : j["data"]) {
        if (!elem.is_number_unsigned()) {
            return Err(Error{"expected byte array in CustomAddr.data"});
        }
        uint64_t v = elem.get<uint64_t>();
        if (v > 255) {
            return Err(Error{"byte value out of range in CustomAddr.data"});
        }
        data.push_back(static_cast<uint8_t>(v));
    }
    return CustomAddr::from_parts(id, data);
}

void to_json(nlohmann::json& j, const TransportAddr& addr) {
    if (addr.is_relay()) {
        j = nlohmann::json{{"Relay", addr.as_relay()}};
    } else if (addr.is_ip()) {
        j = nlohmann::json{{"Ip", addr.as_ip()}};
    } else {
        j = nlohmann::json{{"Custom", addr.as_custom()}};
    }
}

Result<TransportAddr, Error> transport_addr_from_json(const nlohmann::json& j) {
    if (!j.is_object() || j.size() != 1) {
        return Err(Error{"expected single-key externally tagged object for TransportAddr"});
    }
    if (j.contains("Relay")) {
        auto r = relay_url_from_json(j["Relay"]);
        if (r.is_err()) return Err(Error{r.error().message});
        return TransportAddr::relay(std::move(r).value());
    }
    if (j.contains("Ip")) {
        auto r = socket_addr_from_json(j["Ip"]);
        if (r.is_err()) return Err(std::move(r).error());
        return TransportAddr::ip(r.value());
    }
    if (j.contains("Custom")) {
        auto r = custom_addr_from_json(j["Custom"]);
        if (r.is_err()) return Err(std::move(r).error());
        return TransportAddr::custom(std::move(r).value());
    }
    return Err(Error{"unknown TransportAddr JSON tag"});
}

void to_json(nlohmann::json& j, const EndpointAddr& addr) {
    nlohmann::json arr = nlohmann::json::array();
    for (const auto& a : addr.addrs) {
        arr.push_back(a);
    }
    j = nlohmann::json{{"id", addr.id}, {"addrs", std::move(arr)}};
}

Result<EndpointAddr, Error> endpoint_addr_from_json(const nlohmann::json& j) {
    if (!j.is_object() || !j.contains("id") || !j.contains("addrs") || !j["addrs"].is_array()) {
        return Err(Error{"expected object with 'id' and 'addrs' array for EndpointAddr"});
    }
    auto id_res = public_key_from_json(j["id"]);
    if (id_res.is_err()) return Err(Error{id_res.error().message});
    EndpointAddr out(id_res.value());
    for (const auto& elem : j["addrs"]) {
        auto a = transport_addr_from_json(elem);
        if (a.is_err()) return Err(std::move(a).error());
        out.addrs.insert(std::move(a).value());
    }
    return out;
}

}  // namespace iroh::base
