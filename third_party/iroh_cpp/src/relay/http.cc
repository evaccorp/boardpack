#include "iroh/relay/http.hpp"

#include <string>

namespace iroh::relay {

std::optional<ProtocolVersion> parse_protocol_version(std::string_view s) noexcept {
    if (s == "iroh-relay-v1") {
        return ProtocolVersion::V1;
    }
    if (s == "iroh-relay-v2") {
        return ProtocolVersion::V2;
    }
    if (s == "iroh-relay-v3") {
        return ProtocolVersion::V3;
    }
    return std::nullopt;
}

std::vector<ProtocolVersion> offered_protocol_versions(ProtocolVersion min_version) {
    std::vector<ProtocolVersion> out;
    out.reserve(kAllProtocolVersions.size());
    for (ProtocolVersion v : kAllProtocolVersions) {
        if (is_allowed_min(v, min_version)) {
            out.push_back(v);
        }
    }
    return out;
}

std::vector<std::string> offered_protocols(ProtocolVersion min_version) {
    std::vector<std::string> out;
    out.reserve(kAllProtocolVersions.size());
    for (ProtocolVersion v : kAllProtocolVersions) {
        if (is_allowed_min(v, min_version)) {
            out.emplace_back(protocol_version_to_str(v));
        }
    }
    return out;
}

std::string join_protocols(std::span<const ProtocolVersion> versions) {
    std::string out;
    for (size_t i = 0; i < versions.size(); ++i) {
        if (i > 0) {
            out += ", ";
        }
        out += protocol_version_to_str(versions[i]);
    }
    return out;
}

std::ostream& operator<<(std::ostream& os, ProtocolVersion version) {
    return os << protocol_version_to_str(version);
}

namespace {

bool has_unsafe_url_chars(std::string_view s) noexcept {
    for (char c : s) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc <= 0x20U || uc >= 0x7FU || c == '\\') {
            return true;
        }
    }
    return false;
}

bool authority_has_userinfo(std::string_view serialized) noexcept {
    const size_t sep = serialized.find("://");
    if (sep == std::string_view::npos) {
        return true;
    }
    const std::string_view rest = serialized.substr(sep + 3);
    const size_t auth_end = rest.find_first_of("/?#");
    const std::string_view authority =
        (auth_end == std::string_view::npos) ? rest : rest.substr(0, auth_end);
    return authority.empty() || authority.find('@') != std::string_view::npos;
}

}  // namespace

bool is_safe_relay_url(const base::RelayUrl& url) noexcept {
    const std::string_view serialized = url.as_str();
    if (serialized.empty() || url.scheme().empty() || url.host().empty()) {
        return false;
    }
    if (has_unsafe_url_chars(serialized) || has_unsafe_url_chars(url.path())) {
        return false;
    }
    if (authority_has_userinfo(serialized)) {
        return false;
    }
    return true;
}

Result<std::string, HttpError> relay_ws_url(const base::RelayUrl& url,
                                            std::optional<std::string_view> auth_token,
                                            bool use_query_token) {
    const std::string_view scheme = url.scheme();
    if (scheme != "http" && scheme != "https" && scheme != "ws" && scheme != "wss") {
        return Err(HttpError{
            HttpErrorKind::InvalidRelayUrl,
            "Unsupported relay URL scheme for WebSocket: " + std::string(scheme),
        });
    }
    if (!is_safe_relay_url(url)) {
        return Err(HttpError{
            HttpErrorKind::InvalidRelayUrl,
            "Unsafe relay URL (userinfo, backslash, or control/whitespace characters forbidden)",
        });
    }
    std::optional<std::string_view> query_token =
        (use_query_token && auth_token.has_value()) ? auth_token : std::nullopt;
    auto res = url.to_websocket_url(RELAY_PATH, query_token);
    if (res.is_err()) {
        return Err(HttpError{HttpErrorKind::InvalidRelayUrl, std::move(res).error().message});
    }
    if (has_unsafe_url_chars(res.value()) || authority_has_userinfo(res.value())) {
        return Err(HttpError{
            HttpErrorKind::InvalidRelayUrl,
            "Constructed WebSocket URL contains unsafe characters or userinfo",
        });
    }
    return std::move(res).value();
}

Result<std::string, HttpError> relay_ping_url(const base::RelayUrl& url) {
    const std::string_view scheme = url.scheme();
    if (scheme != "http" && scheme != "https") {
        return Err(HttpError{
            HttpErrorKind::InvalidRelayUrl,
            "Unsupported relay URL scheme for HTTP ping probe: " + std::string(scheme),
        });
    }
    if (!is_safe_relay_url(url)) {
        return Err(HttpError{
            HttpErrorKind::InvalidRelayUrl,
            "Unsafe relay URL (userinfo, backslash, or control/whitespace characters forbidden)",
        });
    }
    auto res = url.join(RELAY_PROBE_PATH);
    if (res.is_err()) {
        return Err(HttpError{HttpErrorKind::InvalidRelayUrl, std::move(res).error().message});
    }
    if (has_unsafe_url_chars(res.value()) || authority_has_userinfo(res.value())) {
        return Err(HttpError{
            HttpErrorKind::InvalidRelayUrl,
            "Constructed ping URL contains unsafe characters or userinfo",
        });
    }
    return std::move(res).value();
}

Result<std::string, HttpError> bearer_auth_header(std::string_view token) {
    // Matches `http::HeaderValue::from_str(&format!("Bearer {token}"))`:
    // only printable ASCII (0x20..=0x7E) and horizontal tab (0x09) are valid HTTP header chars.
    for (unsigned char c : token) {
        const bool is_valid = (c >= 0x20U && c <= 0x7EU) || c == '\t';
        if (!is_valid) {
            return Err(HttpError{
                HttpErrorKind::InvalidAuthToken,
                "Authorization token set to a string that is not a valid HTTP header value",
            });
        }
    }
    std::string header;
    header.reserve(7 + token.size());
    header.append("Bearer ");
    header.append(token.data(), token.size());
    return header;
}

}  // namespace iroh::relay
