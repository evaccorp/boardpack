#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

#include "iroh/base/relay_url.hpp"
#include "iroh/base/result.hpp"
#include "iroh/relay/http.hpp"

namespace iroh::relay {

/// Configuration for QUIC address discovery on a relay server.
struct RelayQuicConfig {
    uint16_t port = kDefaultRelayQuicPort;

    RelayQuicConfig() = default;
    explicit RelayQuicConfig(uint16_t p) noexcept : port(p) {}

    auto operator<=>(const RelayQuicConfig& other) const = default;
};

/// Information about a specific relay server.
struct RelayConfig {
    base::RelayUrl url;
    std::optional<RelayQuicConfig> quic = RelayQuicConfig{};
    std::optional<std::string> auth_token;

    RelayConfig() = default;
    explicit RelayConfig(base::RelayUrl relay_url)
        : url(std::move(relay_url)), quic(RelayQuicConfig{}), auth_token(std::nullopt) {}
    RelayConfig(base::RelayUrl relay_url,
                std::optional<RelayQuicConfig> quic_cfg,
                std::optional<std::string> token = std::nullopt)
        : url(std::move(relay_url)), quic(quic_cfg), auth_token(std::move(token)) {}

    [[nodiscard]] static RelayConfig from_url(base::RelayUrl relay_url) {
        return RelayConfig(std::move(relay_url));
    }

    /// Returns a copy of this config with `auth_token` set.
    [[nodiscard]] RelayConfig with_auth_token(std::string token) const {
        RelayConfig copy = *this;
        copy.auth_token = std::move(token);
        return copy;
    }

    auto operator<=>(const RelayConfig& other) const = default;
};

/// Ordered map of relay server configurations keyed by `RelayUrl`.
class RelayMap {
public:
    RelayMap() = default;

    [[nodiscard]] static RelayMap empty() { return RelayMap(); }

    [[nodiscard]] static RelayMap from_url(base::RelayUrl url);
    [[nodiscard]] static RelayMap from_config(RelayConfig config);

    [[nodiscard]] static RelayMap from_urls(std::span<const base::RelayUrl> urls);
    [[nodiscard]] static RelayMap from_urls(std::initializer_list<base::RelayUrl> urls);

    [[nodiscard]] static RelayMap from_configs(std::span<const RelayConfig> configs);
    [[nodiscard]] static RelayMap from_configs(std::initializer_list<RelayConfig> configs);

    [[nodiscard]] static Result<RelayMap, base::RelayUrlParseError> try_from_strs(
        std::span<const std::string_view> urls);
    [[nodiscard]] static Result<RelayMap, base::RelayUrlParseError> try_from_strs(
        std::initializer_list<std::string_view> urls);

    [[nodiscard]] std::vector<base::RelayUrl> urls() const;
    [[nodiscard]] std::vector<RelayConfig> relays() const;

    [[nodiscard]] bool contains(const base::RelayUrl& url) const;
    [[nodiscard]] std::optional<RelayConfig> get(const base::RelayUrl& url) const;

    [[nodiscard]] size_t len() const noexcept { return relays_.size(); }
    [[nodiscard]] size_t size() const noexcept { return relays_.size(); }
    [[nodiscard]] bool is_empty() const noexcept { return relays_.empty(); }

    std::optional<RelayConfig> insert(base::RelayUrl url, RelayConfig config);
    std::optional<RelayConfig> insert(RelayConfig config);
    std::optional<RelayConfig> remove(const base::RelayUrl& url);

    /// Inserts all entries from `other` into this map (overwriting existing keys).
    void extend(const RelayMap& other);

    /// Sets `auth_token` on all currently configured entries and returns an updated `RelayMap`.
    /// Entries added afterwards are not affected (matching `iroh_relay::RelayMap::with_auth_token`).
    [[nodiscard]] RelayMap with_auth_token(std::string_view auth_token) const;

    /// In-place variant of `with_auth_token`.
    void set_auth_token(std::string_view auth_token);

    bool operator==(const RelayMap& other) const = default;

private:
    std::map<base::RelayUrl, RelayConfig> relays_;
};

std::ostream& operator<<(std::ostream& os, const RelayConfig& cfg);

void to_json(nlohmann::json& j, const RelayQuicConfig& cfg);
void from_json(const nlohmann::json& j, RelayQuicConfig& cfg);
void to_json(nlohmann::json& j, const RelayConfig& cfg);
[[nodiscard]] Result<RelayConfig, base::RelayUrlParseError> relay_config_from_json(
    const nlohmann::json& j);

}  // namespace iroh::relay
