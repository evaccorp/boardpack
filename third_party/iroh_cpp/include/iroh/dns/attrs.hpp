#pragma once

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "iroh/base/key.hpp"
#include "iroh/base/result.hpp"
#include "iroh/dns/pkarr.hpp"

namespace iroh::dns {

/// The DNS label for iroh TXT records (`_iroh.<z32-endpoint-id>.<origin>`).
inline constexpr std::string_view kIrohTxtName = "_iroh";

/// Official n0 address lookup DNS origins.
inline constexpr std::string_view kN0DnsEndpointOriginProd = "dns.iroh.link.";
inline constexpr std::string_view kN0DnsEndpointOriginStaging = "staging-dns.iroh.link.";

/// Supported attributes inside `_iroh` TXT resource records (ordered matching Rust enum).
enum class IrohAttr {
    Relay = 0,     // "relay"
    Addr = 1,      // "addr"
    UserData = 2,  // "user-data"
};

[[nodiscard]] std::string_view iroh_attr_to_str(IrohAttr attr) noexcept;
[[nodiscard]] std::optional<IrohAttr> iroh_attr_from_str(std::string_view s) noexcept;

enum class EncodingErrorKind {
    FailedBuildingPacket,
};

struct EncodingError {
    EncodingErrorKind kind;
    std::string message;

    bool operator==(const EncodingError& other) const = default;
};

enum class ParseErrorKind {
    UnexpectedFormat,
    AttrFromString,
    NumLabels,
    Utf8,
    NotAnIrohRecord,
    DecodingError,
};

struct ParseError {
    ParseErrorKind kind;
    std::string message;

    bool operator==(const ParseError& other) const = default;
};

/// Parses an `EndpointId` from `_iroh.<z32-endpoint-id>[.<origin>...]`.
[[nodiscard]] Result<base::EndpointId, ParseError> endpoint_id_from_txt_name(
    std::string_view name);

/// Attributes parsed from or encoded into `_iroh` TXT records.
class TxtAttrs {
public:
    TxtAttrs() = default;

    [[nodiscard]] static TxtAttrs from_parts(
        base::EndpointId endpoint_id,
        const std::vector<std::pair<IrohAttr, std::string>>& pairs);

    [[nodiscard]] static Result<TxtAttrs, ParseError> from_strings(
        base::EndpointId endpoint_id,
        const std::vector<std::string>& strings);

    [[nodiscard]] static Result<TxtAttrs, ParseError> from_txt_lookup(
        std::string_view domain_name,
        const std::vector<std::string>& lookup_values);

    [[nodiscard]] static Result<TxtAttrs, ParseError> from_pkarr_signed_packet(
        const SignedPacket& packet);

    [[nodiscard]] const base::EndpointId& endpoint_id() const noexcept { return endpoint_id_; }
    [[nodiscard]] const std::map<IrohAttr, std::vector<std::string>>& attrs() const noexcept {
        return attrs_;
    }

    /// Converts to deterministic `"{key}={value}"` strings (ordered by `IrohAttr`).
    [[nodiscard]] std::vector<std::string> to_txt_strings() const;

    /// Builds and signs a Pkarr `SignedPacket` containing these TXT attributes.
    [[nodiscard]] Result<SignedPacket, EncodingError> to_pkarr_signed_packet(
        const base::SecretKey& secret_key,
        uint32_t ttl,
        std::optional<Timestamp> timestamp_override = std::nullopt) const;

    bool operator==(const TxtAttrs& other) const = default;

private:
    base::EndpointId endpoint_id_;
    std::map<IrohAttr, std::vector<std::string>> attrs_;
};

}  // namespace iroh::dns
