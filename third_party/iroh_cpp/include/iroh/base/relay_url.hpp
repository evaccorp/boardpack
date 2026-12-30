#pragma once

#include <compare>
#include <cstdint>
#include <functional>
#include <optional>
#include <ostream>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "iroh/base/postcard.hpp"
#include "iroh/base/result.hpp"

namespace iroh::base {

struct RelayUrlParseError {
    std::string message;

    bool operator==(const RelayUrlParseError& other) const = default;
};

enum class HostKind {
    Domain,
    Ipv4,
    Ipv6,
};

/// Normalized URL identifying an iroh relay server (matching `iroh_base::RelayUrl`).
///
/// Guarantees:
/// - Scheme is ASCII lowercase.
/// - Domain host is IDNA/punycode ASCII lowercase (preserving any trailing dot for dialing).
/// - IPv6 host is RFC 5952 compressed inside brackets.
/// - Path always starts with '/' and ends with '/' (appended on construction/deserialization).
/// - Default ports for http/ws (80) and https/wss (443) are omitted in the serialized URL.
class RelayUrl {
public:
    RelayUrl() = default;

    [[nodiscard]] static Result<RelayUrl, RelayUrlParseError> parse(std::string_view input);

    [[nodiscard]] const std::string& as_str() const noexcept { return serialized_; }
    [[nodiscard]] std::string to_string() const { return serialized_; }
    [[nodiscard]] std::string debug_string() const { return "RelayUrl(\"" + serialized_ + "\")"; }

    [[nodiscard]] std::string_view scheme() const noexcept { return scheme_; }
    [[nodiscard]] HostKind host_kind() const noexcept { return host_kind_; }
    /// Host without brackets for IPv6 (e.g. "::1") or domain (preserving trailing '.' if present).
    [[nodiscard]] std::string_view host() const noexcept { return host_; }
    /// Returns the domain string if host_kind() == HostKind::Domain, else nullopt.
    [[nodiscard]] std::optional<std::string_view> domain() const noexcept;
    /// Explicit non-default port if specified.
    [[nodiscard]] std::optional<uint16_t> port() const noexcept { return port_; }
    /// Explicit port or known default (80 for http/ws, 443 for https/wss).
    [[nodiscard]] std::optional<uint16_t> port_or_known_default() const noexcept;
    /// Normalized path (always ends with '/').
    [[nodiscard]] std::string_view path() const noexcept { return path_; }
    /// Optional query string (without leading '?').
    [[nodiscard]] const std::optional<std::string>& query() const noexcept { return query_; }
    /// Optional fragment string (without leading '#').
    [[nodiscard]] const std::optional<std::string>& fragment() const noexcept { return fragment_; }

    /// Returns the canonical form of this URL used in relay v3 handshake signatures.
    ///
    /// Maps ws/wss -> http/https, drops default ports, userinfo, query, and fragment,
    /// strips a single trailing '.' from domains (rejecting empty or double-dot domains),
    /// and ensures path ends with '/'. Returns nullopt for unsupported schemes or invalid hosts.
    [[nodiscard]] std::optional<std::string> signature_canonical() const;

    /// Joins a relative path (e.g. "relay" or "ping") onto this relay URL's path.
    /// Returns a full URL string (does NOT force a trailing slash on the joined result).
    [[nodiscard]] Result<std::string, RelayUrlParseError> join(
        std::string_view relative_path) const;

    /// Converts this relay URL + relative path into a WebSocket URL (http/ws -> ws, else wss),
    /// optionally appending `?token=<percent_encoded_token>`.
    [[nodiscard]] Result<std::string, RelayUrlParseError> to_websocket_url(
        std::string_view relative_path,
        std::optional<std::string_view> auth_token_query = std::nullopt) const;

    // Postcard & JSON serialization (roundtrips through RelayUrl::parse so trailing '/' is enforced).
    void encode_postcard(PostcardEncoder& enc) const;
    [[nodiscard]] static Result<RelayUrl, PostcardError> decode_postcard(PostcardDecoder& dec);

    auto operator<=>(const RelayUrl& other) const noexcept {
        return serialized_ <=> other.serialized_;
    }
    bool operator==(const RelayUrl& other) const noexcept {
        return serialized_ == other.serialized_;
    }

private:
    std::string serialized_;
    std::string scheme_;
    std::optional<std::string> userinfo_;
    HostKind host_kind_ = HostKind::Domain;
    std::string host_;
    std::optional<uint16_t> port_;
    std::string path_;
    std::optional<std::string> query_;
    std::optional<std::string> fragment_;
};

std::ostream& operator<<(std::ostream& os, const RelayUrl& url);

void to_json(nlohmann::json& j, const RelayUrl& url);
[[nodiscard]] Result<RelayUrl, RelayUrlParseError> relay_url_from_json(const nlohmann::json& j);

/// Percent-encodes a query parameter value per WHATWG form-urlencoded / RFC 3986.
[[nodiscard]] std::string percent_encode_query_component(std::string_view value);

/// Returns true if `host` matches the WHATWG URL "ends in a number" check
/// (ignoring at most one trailing '.': final label is all ASCII digits or 0x/0X hex).
[[nodiscard]] bool host_ends_in_number(std::string_view host) noexcept;

}  // namespace iroh::base

namespace std {
template <>
struct hash<iroh::base::RelayUrl> {
    size_t operator()(const iroh::base::RelayUrl& url) const noexcept {
        return std::hash<std::string>{}(url.as_str());
    }
};
}  // namespace std
