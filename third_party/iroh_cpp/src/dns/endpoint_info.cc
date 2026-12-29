#include "iroh/dns/endpoint_info.hpp"

#include <algorithm>
#include <set>

#include "iroh/base/postcard.hpp"

namespace iroh::dns {
namespace {

void dedup_preserving_order(std::vector<base::TransportAddr>& items) {
    std::set<base::TransportAddr> seen;
    std::vector<base::TransportAddr> out;
    out.reserve(items.size());
    for (auto& item : items) {
        if (seen.insert(item).second) {
            out.push_back(std::move(item));
        }
    }
    items = std::move(out);
}

}  // namespace

// --- UserData ---

Result<UserData, MaxLengthExceededError> UserData::from_str(std::string_view s) {
    if (s.size() > kMaxLength) {
        return Err(MaxLengthExceededError{"max length exceeded"});
    }
    auto bytes = std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(s.data()), s.size());
    if (!base::is_valid_utf8(bytes)) {
        return Err(MaxLengthExceededError{"invalid UTF-8 in UserData"});
    }
    return UserData(std::string(s));
}

// --- AddrFilter ---

AddrFilter AddrFilter::unfiltered() {
    return AddrFilter();
}

AddrFilter AddrFilter::relay_only() {
    return AddrFilter([](const std::vector<base::TransportAddr>& addrs) {
        std::vector<base::TransportAddr> out;
        for (const auto& a : addrs) {
            if (a.is_relay()) out.push_back(a);
        }
        return out;
    });
}

AddrFilter AddrFilter::ip_only() {
    return AddrFilter([](const std::vector<base::TransportAddr>& addrs) {
        std::vector<base::TransportAddr> out;
        for (const auto& a : addrs) {
            if (!a.is_relay()) out.push_back(a);
        }
        return out;
    });
}

std::vector<base::TransportAddr> AddrFilter::apply(
    const std::vector<base::TransportAddr>& addrs) const {
    if (!fn_) return addrs;
    return fn_(addrs);
}

// --- EndpointData ---

EndpointData::EndpointData(std::vector<base::TransportAddr> addrs) : addrs_(std::move(addrs)) {
    dedup_preserving_order(addrs_);
}

EndpointData EndpointData::from_endpoint_addr(const base::EndpointAddr& addr) {
    std::vector<base::TransportAddr> list(addr.addrs.begin(), addr.addrs.end());
    return EndpointData(std::move(list));
}

EndpointData& EndpointData::with_user_data(UserData user_data) {
    user_data_ = std::move(user_data);
    return *this;
}

void EndpointData::set_user_data(std::optional<UserData> user_data) {
    user_data_ = std::move(user_data);
}

void EndpointData::add_relay_url(base::RelayUrl url) {
    auto addr = base::TransportAddr::relay(std::move(url));
    if (std::find(addrs_.begin(), addrs_.end(), addr) == addrs_.end()) {
        addrs_.push_back(std::move(addr));
    }
}

void EndpointData::add_ip_addrs(const std::vector<base::SocketAddr>& addrs) {
    std::vector<base::TransportAddr> wrapped;
    wrapped.reserve(addrs.size());
    for (const auto& a : addrs) {
        wrapped.push_back(base::TransportAddr::ip(a));
    }
    add_addrs(wrapped);
}

void EndpointData::add_addrs(const std::vector<base::TransportAddr>& addrs) {
    std::set<base::TransportAddr> seen(addrs_.begin(), addrs_.end());
    for (const auto& a : addrs) {
        if (seen.insert(a).second) {
            addrs_.push_back(a);
        }
    }
}

void EndpointData::clear_ip_addrs() {
    addrs_.erase(std::remove_if(addrs_.begin(), addrs_.end(),
                                [](const base::TransportAddr& a) { return a.is_ip(); }),
                 addrs_.end());
}

void EndpointData::clear_relay_urls() {
    addrs_.erase(std::remove_if(addrs_.begin(), addrs_.end(),
                                [](const base::TransportAddr& a) { return a.is_relay(); }),
                 addrs_.end());
}

std::vector<base::RelayUrl> EndpointData::relay_urls() const {
    std::vector<base::RelayUrl> out;
    for (const auto& a : addrs_) {
        if (a.is_relay()) out.push_back(a.as_relay());
    }
    return out;
}

std::vector<base::SocketAddr> EndpointData::ip_addrs() const {
    std::vector<base::SocketAddr> out;
    for (const auto& a : addrs_) {
        if (a.is_ip()) out.push_back(a.as_ip());
    }
    return out;
}

std::vector<base::CustomAddr> EndpointData::custom_addrs() const {
    std::vector<base::CustomAddr> out;
    for (const auto& a : addrs_) {
        if (a.is_custom()) out.push_back(a.as_custom());
    }
    return out;
}

std::vector<base::TransportAddr> EndpointData::filtered_addrs(const AddrFilter& filter) const {
    return filter.apply(addrs_);
}

EndpointData EndpointData::apply_filter(const AddrFilter& filter) const {
    EndpointData out(filter.apply(addrs_));
    out.set_user_data(user_data_);
    return out;
}

// --- EndpointInfo ---

EndpointInfo EndpointInfo::from_endpoint_addr(const base::EndpointAddr& addr) {
    return EndpointInfo(addr.id, EndpointData::from_endpoint_addr(addr));
}

EndpointInfo& EndpointInfo::with_relay_url(base::RelayUrl url) {
    data.add_relay_url(std::move(url));
    return *this;
}

EndpointInfo& EndpointInfo::with_ip_addrs(const std::vector<base::SocketAddr>& addrs) {
    data.add_ip_addrs(addrs);
    return *this;
}

EndpointInfo& EndpointInfo::with_custom_addrs(const std::vector<base::CustomAddr>& addrs) {
    std::vector<base::TransportAddr> wrapped;
    wrapped.reserve(addrs.size());
    for (const auto& a : addrs) {
        wrapped.push_back(base::TransportAddr::custom(a));
    }
    data.add_addrs(wrapped);
    return *this;
}

EndpointInfo& EndpointInfo::with_user_data(std::optional<UserData> user_data) {
    data.set_user_data(std::move(user_data));
    return *this;
}

base::EndpointAddr EndpointInfo::to_endpoint_addr() const {
    return base::EndpointAddr::from_parts(endpoint_id, data.addrs());
}

TxtAttrs EndpointInfo::to_txt_attrs() const {
    std::vector<std::pair<IrohAttr, std::string>> pairs;
    for (const auto& addr : data.addrs()) {
        if (addr.is_relay()) {
            pairs.emplace_back(IrohAttr::Relay, addr.as_relay().to_string());
        } else if (addr.is_ip()) {
            pairs.emplace_back(IrohAttr::Addr, addr.as_ip().to_string());
        } else {
            pairs.emplace_back(IrohAttr::Addr, addr.as_custom().to_string());
        }
    }
    if (data.user_data().has_value()) {
        pairs.emplace_back(IrohAttr::UserData, data.user_data()->to_string());
    }
    return TxtAttrs::from_parts(endpoint_id, pairs);
}

EndpointInfo EndpointInfo::from_txt_attrs(const TxtAttrs& attrs) {
    EndpointData data;
    const auto& map = attrs.attrs();

    // Relays first, then IP/Custom addrs (matching iroh-dns/src/endpoint_info.rs:514-540).
    if (auto it = map.find(IrohAttr::Relay); it != map.end()) {
        for (const auto& s : it->second) {
            auto url = base::RelayUrl::parse(s);
            if (url.is_ok()) {
                data.add_relay_url(std::move(url).value());
            }
        }
    }
    if (auto it = map.find(IrohAttr::Addr); it != map.end()) {
        std::vector<base::TransportAddr> parsed_addrs;
        for (const auto& s : it->second) {
            if (auto ip = base::SocketAddr::parse(s); ip.is_ok()) {
                parsed_addrs.push_back(base::TransportAddr::ip(ip.value()));
            } else if (auto custom = base::CustomAddr::from_str(s); custom.is_ok()) {
                parsed_addrs.push_back(base::TransportAddr::custom(std::move(custom).value()));
            }
        }
        data.add_addrs(parsed_addrs);
    }
    if (auto it = map.find(IrohAttr::UserData); it != map.end() && !it->second.empty()) {
        if (auto ud = UserData::from_str(it->second.front()); ud.is_ok()) {
            data.set_user_data(std::move(ud).value());
        }
    }
    return EndpointInfo(attrs.endpoint_id(), std::move(data));
}

std::vector<std::string> EndpointInfo::to_txt_strings() const {
    return to_txt_attrs().to_txt_strings();
}

Result<EndpointInfo, ParseError> EndpointInfo::from_txt_lookup(
    std::string_view domain_name,
    const std::vector<std::string>& lookup_values) {
    auto attrs = TxtAttrs::from_txt_lookup(domain_name, lookup_values);
    if (attrs.is_err()) return Err(std::move(attrs).error());
    return from_txt_attrs(attrs.value());
}

Result<EndpointInfo, ParseError> EndpointInfo::from_pkarr_signed_packet(
    const SignedPacket& packet) {
    auto attrs = TxtAttrs::from_pkarr_signed_packet(packet);
    if (attrs.is_err()) return Err(std::move(attrs).error());
    return from_txt_attrs(attrs.value());
}

Result<SignedPacket, EncodingError> EndpointInfo::to_pkarr_signed_packet(
    const base::SecretKey& secret_key,
    uint32_t ttl,
    std::optional<Timestamp> timestamp_override) const {
    return to_txt_attrs().to_pkarr_signed_packet(secret_key, ttl, timestamp_override);
}

}  // namespace iroh::dns
