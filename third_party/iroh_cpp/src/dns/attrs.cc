#include "iroh/dns/attrs.hpp"

#include <string>

namespace iroh::dns {
namespace {

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

}  // namespace

std::string_view iroh_attr_to_str(IrohAttr attr) noexcept {
    switch (attr) {
        case IrohAttr::Relay:
            return "relay";
        case IrohAttr::Addr:
            return "addr";
        case IrohAttr::UserData:
            return "user-data";
    }
    return "";
}

std::optional<IrohAttr> iroh_attr_from_str(std::string_view s) noexcept {
    if (s == "relay") return IrohAttr::Relay;
    if (s == "addr") return IrohAttr::Addr;
    if (s == "user-data") return IrohAttr::UserData;
    return std::nullopt;
}

Result<base::EndpointId, ParseError> endpoint_id_from_txt_name(std::string_view name) {
    size_t dot1 = name.find('.');
    if (dot1 == std::string_view::npos) {
        return Err(ParseError{ParseErrorKind::NumLabels, "Expected at least 2 labels in DNS name"});
    }
    std::string label0_lower = ascii_lower(name.substr(0, dot1));
    if (label0_lower != kIrohTxtName) {
        return Err(ParseError{ParseErrorKind::NotAnIrohRecord,
                              "Record is not an '_iroh' record, got: " + label0_lower});
    }
    std::string_view rest = name.substr(dot1 + 1);
    size_t dot2 = rest.find('.');
    std::string label1_lower =
        ascii_lower((dot2 == std::string_view::npos) ? rest : rest.substr(0, dot2));
    auto id = base::EndpointId::from_z32(label1_lower);
    if (id.is_err()) {
        return Err(ParseError{ParseErrorKind::DecodingError, id.error().message});
    }
    return id.value();
}

TxtAttrs TxtAttrs::from_parts(base::EndpointId endpoint_id,
                              const std::vector<std::pair<IrohAttr, std::string>>& pairs) {
    TxtAttrs out;
    out.endpoint_id_ = endpoint_id;
    for (const auto& [k, v] : pairs) {
        out.attrs_[k].push_back(v);
    }
    return out;
}

Result<TxtAttrs, ParseError> TxtAttrs::from_strings(base::EndpointId endpoint_id,
                                                    const std::vector<std::string>& strings) {
    TxtAttrs out;
    out.endpoint_id_ = endpoint_id;
    for (const auto& s : strings) {
        size_t eq = s.find('=');
        if (eq == std::string::npos) {
            return Err(ParseError{ParseErrorKind::UnexpectedFormat,
                                  "Expected format `key=value`, received: " + s});
        }
        std::string_view key = std::string_view(s).substr(0, eq);
        std::string_view val = std::string_view(s).substr(eq + 1);
        auto attr = iroh_attr_from_str(key);
        if (!attr.has_value()) {
            return Err(ParseError{ParseErrorKind::AttrFromString,
                                  "Unknown iroh TXT attribute key: " + std::string(key)});
        }
        out.attrs_[*attr].emplace_back(val);
    }
    return out;
}

Result<TxtAttrs, ParseError> TxtAttrs::from_txt_lookup(
    std::string_view domain_name,
    const std::vector<std::string>& lookup_values) {
    auto id_res = endpoint_id_from_txt_name(domain_name);
    if (id_res.is_err()) return Err(std::move(id_res).error());
    return from_strings(id_res.value(), lookup_values);
}

Result<TxtAttrs, ParseError> TxtAttrs::from_pkarr_signed_packet(const SignedPacket& packet) {
    const base::EndpointId id = packet.public_key();
    const auto txt_strs = packet.txt_records(kIrohTxtName);
    return from_strings(id, txt_strs);
}

std::vector<std::string> TxtAttrs::to_txt_strings() const {
    std::vector<std::string> out;
    for (const auto& [k, values] : attrs_) {
        std::string_view key = iroh_attr_to_str(k);
        for (const auto& v : values) {
            out.push_back(std::string(key) + "=" + v);
        }
    }
    return out;
}

Result<SignedPacket, EncodingError> TxtAttrs::to_pkarr_signed_packet(
    const base::SecretKey& secret_key,
    uint32_t ttl,
    std::optional<Timestamp> timestamp_override) const {
    if (endpoint_id_ != secret_key.public_key()) {
        return Err(EncodingError{EncodingErrorKind::FailedBuildingPacket,
                                 "endpoint_id does not match secret_key public key"});
    }
    auto pkt = SignedPacket::from_txt_strings(secret_key, kIrohTxtName, to_txt_strings(), ttl,
                                              timestamp_override);
    if (pkt.is_err()) {
        return Err(EncodingError{EncodingErrorKind::FailedBuildingPacket, pkt.error().message});
    }
    return pkt.value();
}

}  // namespace iroh::dns
