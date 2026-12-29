#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/relay_url.hpp"
#include "iroh/base/result.hpp"

namespace iroh::relay {

/// Relative path under which the relay accepts WebSocket relaying connections.
/// Joined onto a normalized RelayUrl (e.g. `https://example.com/prefix/` -> `.../prefix/relay`).
inline constexpr std::string_view RELAY_PATH = "relay";
inline constexpr std::string_view RELAY_RELATIVE_PATH = "relay";

/// Relative path under which the relay accepts HTTP latency probes.
/// Joined onto a normalized RelayUrl (e.g. `https://example.com/prefix/` -> `.../prefix/ping`).
inline constexpr std::string_view RELAY_PROBE_PATH = "ping";
inline constexpr std::string_view RELAY_PROBE_RELATIVE_PATH = "ping";

/// HTTP header name for 0-RTT TLS key-material client authentication.
inline constexpr std::string_view CLIENT_AUTH_HEADER = "x-iroh-relay-client-auth-v1";

/// URL query parameter name used for bearer tokens in browser/WASM environments.
inline constexpr std::string_view AUTH_TOKEN_URL_QUERY_PARAM = "token";

/// Default QUIC port for relay QUIC address discovery ("QUIC" on a phone keypad).
inline constexpr uint16_t kDefaultRelayQuicPort = 7842;

/// Relay protocol version negotiated via `Sec-WebSocket-Protocol`.
/// Ordered oldest-to-newest so `<`/`>=`/`max` naturally compare by newer version.
enum class ProtocolVersion : uint8_t {
    /// Version 1 ("iroh-relay-v1"): original protocol with `Health` frame (id 11).
    V1 = 1,
    /// Version 2 ("iroh-relay-v2"): replaces `Health` (11) with `Status` (13).
    V2 = 2,
    /// Version 3 ("iroh-relay-v3"): binds challenge signature to canonical relay URL.
    V3 = 3,
};

/// Total number of `ProtocolVersion` variants (used by exhaustiveness tests).
inline constexpr size_t kProtocolVersionCount = 3;

/// Oldest supported protocol version.
inline constexpr ProtocolVersion kOldestProtocolVersion = ProtocolVersion::V1;

/// Default protocol version (matches `iroh_relay::http::ProtocolVersion::default()` = V2).
inline constexpr ProtocolVersion kDefaultProtocolVersion = ProtocolVersion::V2;

/// All supported protocol versions, newest first (matching `ProtocolVersion::ALL`).
inline constexpr std::array<ProtocolVersion, kProtocolVersionCount> kAllProtocolVersions = {
    ProtocolVersion::V3,
    ProtocolVersion::V2,
    ProtocolVersion::V1,
};

/// Wire string identifier for `ProtocolVersion` (`"iroh-relay-v1"`..`"iroh-relay-v3"`).
[[nodiscard]] constexpr std::string_view protocol_version_to_str(ProtocolVersion version) noexcept {
    switch (version) {
        case ProtocolVersion::V1:
            return "iroh-relay-v1";
        case ProtocolVersion::V2:
            return "iroh-relay-v2";
        case ProtocolVersion::V3:
            return "iroh-relay-v3";
    }
    return "";
}

/// Alias returning `std::string` wire identifier for `ProtocolVersion`.
[[nodiscard]] inline std::string to_string(ProtocolVersion version) {
    return std::string(protocol_version_to_str(version));
}

/// Parses a `Sec-WebSocket-Protocol` wire string into `ProtocolVersion`.
[[nodiscard]] std::optional<ProtocolVersion> parse_protocol_version(std::string_view s) noexcept;

/// Returns all supported `ProtocolVersion`s at or above `min_version`, newest first.
[[nodiscard]] std::vector<ProtocolVersion> offered_protocol_versions(
    ProtocolVersion min_version = kOldestProtocolVersion);

/// Returns all supported wire protocol strings at or above `min_version`, newest first
/// (e.g. `{"iroh-relay-v3", "iroh-relay-v2", "iroh-relay-v1"}`).
[[nodiscard]] std::vector<std::string> offered_protocols(
    ProtocolVersion min_version = kOldestProtocolVersion);

/// Joins `versions` into a comma-separated `Sec-WebSocket-Protocol` header value
/// (e.g. `"iroh-relay-v3, iroh-relay-v2"`).
[[nodiscard]] std::string join_protocols(std::span<const ProtocolVersion> versions);

/// Returns true iff `selected >= min_version`.
[[nodiscard]] constexpr bool is_allowed_min(ProtocolVersion selected,
                                            ProtocolVersion min_version) noexcept {
    return selected >= min_version;
}

/// Returns true iff `version` binds the handshake challenge signature to the canonical relay URL.
[[nodiscard]] constexpr bool binds_relay_url(ProtocolVersion version) noexcept {
    return version >= ProtocolVersion::V3;
}

std::ostream& operator<<(std::ostream& os, ProtocolVersion version);

/// Convenience namespace mirroring `ProtocolVersion::ALL` / `parse` / `offered_protocols`.
namespace protocol_version {

inline constexpr auto ALL = kAllProtocolVersions;
inline constexpr ProtocolVersion OLDEST = kOldestProtocolVersion;
inline constexpr ProtocolVersion DEFAULT = kDefaultProtocolVersion;

[[nodiscard]] inline std::optional<ProtocolVersion> parse(std::string_view s) noexcept {
    return parse_protocol_version(s);
}

[[nodiscard]] inline constexpr std::string_view to_str(ProtocolVersion version) noexcept {
    return protocol_version_to_str(version);
}

[[nodiscard]] inline std::vector<std::string> offered_protocols(
    ProtocolVersion min_version = OLDEST) {
    return ::iroh::relay::offered_protocols(min_version);
}

[[nodiscard]] inline std::vector<ProtocolVersion> at_least(ProtocolVersion min_version = OLDEST) {
    return offered_protocol_versions(min_version);
}

[[nodiscard]] inline constexpr bool is_allowed_min(ProtocolVersion selected,
                                                   ProtocolVersion min_version) noexcept {
    return ::iroh::relay::is_allowed_min(selected, min_version);
}

}  // namespace protocol_version

enum class HttpErrorKind {
    InvalidRelayUrl,
    InvalidAuthToken,
};

struct HttpError {
    HttpErrorKind kind;
    std::string message;

    bool operator==(const HttpError& other) const = default;
};

/// Returns true iff `url` is non-empty, has no userinfo (`@` in authority), no backslash,
/// and no ASCII control/whitespace or non-ASCII bytes (`<= 0x20` or `>= 0x7F`).
[[nodiscard]] bool is_safe_relay_url(const base::RelayUrl& url) noexcept;

/// Builds the WebSocket upgrade URL for a relay (`ws://` or `wss://`, joined with `RELAY_PATH`).
/// If `use_query_token` is true and `auth_token` is set, appends `?token=<percent_encoded>`.
[[nodiscard]] Result<std::string, HttpError> relay_ws_url(
    const base::RelayUrl& url,
    std::optional<std::string_view> auth_token = std::nullopt,
    bool use_query_token = false);

/// Builds the HTTP latency probe URL for a relay (joined with `RELAY_PROBE_PATH`).
/// Enforces `http://` or `https://` scheme and URL hygiene (no userinfo/controls/backslashes).
[[nodiscard]] Result<std::string, HttpError> relay_ping_url(const base::RelayUrl& url);

/// Validates `token` as an HTTP header field value and formats `"Bearer <token>"`.
/// Rejects control characters (CR, LF, NUL, < 0x20 except HTAB), DEL (0x7F), and non-ASCII bytes.
[[nodiscard]] Result<std::string, HttpError> bearer_auth_header(std::string_view token);

}  // namespace iroh::relay
