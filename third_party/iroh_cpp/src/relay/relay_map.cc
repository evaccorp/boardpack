#include "iroh/relay/relay_map.hpp"

#include <limits>
#include <utility>

namespace iroh::relay {

RelayMap RelayMap::from_url(base::RelayUrl url) {
    RelayMap map;
    RelayConfig cfg(url);
    map.relays_.emplace(std::move(url), std::move(cfg));
    return map;
}

RelayMap RelayMap::from_config(RelayConfig config) {
    RelayMap map;
    base::RelayUrl key = config.url;
    map.relays_.emplace(std::move(key), std::move(config));
    return map;
}

RelayMap RelayMap::from_urls(std::span<const base::RelayUrl> urls) {
    RelayMap map;
    for (const auto& url : urls) {
        map.relays_.insert_or_assign(url, RelayConfig(url));
    }
    return map;
}

RelayMap RelayMap::from_urls(std::initializer_list<base::RelayUrl> urls) {
    return from_urls(std::span<const base::RelayUrl>(urls.begin(), urls.size()));
}

RelayMap RelayMap::from_configs(std::span<const RelayConfig> configs) {
    RelayMap map;
    for (const auto& cfg : configs) {
        map.relays_.insert_or_assign(cfg.url, cfg);
    }
    return map;
}

RelayMap RelayMap::from_configs(std::initializer_list<RelayConfig> configs) {
    return from_configs(std::span<const RelayConfig>(configs.begin(), configs.size()));
}

Result<RelayMap, base::RelayUrlParseError> RelayMap::try_from_strs(
    std::span<const std::string_view> urls) {
    RelayMap map;
    for (std::string_view s : urls) {
        auto parsed = base::RelayUrl::parse(s);
        if (parsed.is_err()) {
            return Err(std::move(parsed).error());
        }
        auto url = std::move(parsed).value();
        map.relays_.insert_or_assign(url, RelayConfig(url));
    }
    return map;
}

Result<RelayMap, base::RelayUrlParseError> RelayMap::try_from_strs(
    std::initializer_list<std::string_view> urls) {
    return try_from_strs(std::span<const std::string_view>(urls.begin(), urls.size()));
}

std::vector<base::RelayUrl> RelayMap::urls() const {
    std::vector<base::RelayUrl> out;
    out.reserve(relays_.size());
    for (const auto& [url, _] : relays_) {
        out.push_back(url);
    }
    return out;
}

std::vector<RelayConfig> RelayMap::relays() const {
    std::vector<RelayConfig> out;
    out.reserve(relays_.size());
    for (const auto& [_, cfg] : relays_) {
        out.push_back(cfg);
    }
    return out;
}

bool RelayMap::contains(const base::RelayUrl& url) const {
    return relays_.find(url) != relays_.end();
}

std::optional<RelayConfig> RelayMap::get(const base::RelayUrl& url) const {
    auto it = relays_.find(url);
    if (it == relays_.end()) {
        return std::nullopt;
    }
    return it->second;
}

std::optional<RelayConfig> RelayMap::insert(base::RelayUrl url, RelayConfig config) {
    if (url.as_str().empty()) {
        return std::nullopt;
    }
    if (!config.url.as_str().empty() && config.url != url) {
        return std::nullopt;
    }
    if (config.url.as_str().empty()) {
        config.url = url;
    }
    auto it = relays_.find(url);
    if (it != relays_.end()) {
        RelayConfig prev = std::move(it->second);
        it->second = std::move(config);
        return prev;
    }
    relays_.emplace(std::move(url), std::move(config));
    return std::nullopt;
}

std::optional<RelayConfig> RelayMap::insert(RelayConfig config) {
    base::RelayUrl key = config.url;
    return insert(std::move(key), std::move(config));
}

std::optional<RelayConfig> RelayMap::remove(const base::RelayUrl& url) {
    auto it = relays_.find(url);
    if (it == relays_.end()) {
        return std::nullopt;
    }
    RelayConfig prev = std::move(it->second);
    relays_.erase(it);
    return prev;
}

void RelayMap::extend(const RelayMap& other) {
    for (const auto& [url, cfg] : other.relays_) {
        relays_.insert_or_assign(url, cfg);
    }
}

RelayMap RelayMap::with_auth_token(std::string_view auth_token) const {
    RelayMap copy = *this;
    copy.set_auth_token(auth_token);
    return copy;
}

void RelayMap::set_auth_token(std::string_view auth_token) {
    for (auto& [_, cfg] : relays_) {
        cfg.auth_token = std::string(auth_token);
    }
}

std::ostream& operator<<(std::ostream& os, const RelayConfig& cfg) {
    return os << cfg.url;
}

namespace {

std::optional<uint16_t> extract_valid_port(const nlohmann::json& port_j) {
    if (port_j.is_number_unsigned()) {
        const uint64_t raw = port_j.get<uint64_t>();
        if (raw > 0 && raw <= std::numeric_limits<uint16_t>::max()) {
            return static_cast<uint16_t>(raw);
        }
        return std::nullopt;
    }
    if (port_j.is_number_integer()) {
        const int64_t raw = port_j.get<int64_t>();
        if (raw > 0 && raw <= static_cast<int64_t>(std::numeric_limits<uint16_t>::max())) {
            return static_cast<uint16_t>(raw);
        }
        return std::nullopt;
    }
    return std::nullopt;
}

}  // namespace

void to_json(nlohmann::json& j, const RelayQuicConfig& cfg) {
    j = nlohmann::json{{"port", cfg.port}};
}

void from_json(const nlohmann::json& j, RelayQuicConfig& cfg) {
    cfg.port = kDefaultRelayQuicPort;
    if (j.is_object() && j.contains("port")) {
        if (auto p = extract_valid_port(j.at("port")); p.has_value()) {
            cfg.port = *p;
        }
    }
}

void to_json(nlohmann::json& j, const RelayConfig& cfg) {
    j = nlohmann::json::object();
    j["url"] = cfg.url;
    if (cfg.quic.has_value()) {
        j["quic"] = *cfg.quic;
    } else {
        j["quic"] = nullptr;
    }
    if (cfg.auth_token.has_value()) {
        j["auth_token"] = *cfg.auth_token;
    }
}

Result<RelayConfig, base::RelayUrlParseError> relay_config_from_json(const nlohmann::json& j) {
    if (!j.is_object() || !j.contains("url")) {
        return Err(base::RelayUrlParseError{"RelayConfig JSON missing 'url' field"});
    }
    auto url = base::relay_url_from_json(j.at("url"));
    if (url.is_err()) {
        return Err(std::move(url).error());
    }
    RelayConfig cfg(std::move(url).value());
    if (j.contains("quic")) {
        const auto& quic_j = j.at("quic");
        if (quic_j.is_null()) {
            cfg.quic = std::nullopt;
        } else if (quic_j.is_object()) {
            RelayQuicConfig qcfg;
            if (quic_j.contains("port")) {
                auto parsed_port = extract_valid_port(quic_j.at("port"));
                if (!parsed_port.has_value()) {
                    return Err(base::RelayUrlParseError{
                        "RelayQuicConfig port must be an integer in 1..65535"});
                }
                qcfg.port = *parsed_port;
            }
            cfg.quic = qcfg;
        } else {
            return Err(base::RelayUrlParseError{"Invalid RelayQuicConfig JSON type"});
        }
    }
    if (j.contains("auth_token")) {
        const auto& tok_j = j.at("auth_token");
        if (tok_j.is_null()) {
            cfg.auth_token = std::nullopt;
        } else if (tok_j.is_string()) {
            cfg.auth_token = tok_j.get<std::string>();
        } else {
            return Err(base::RelayUrlParseError{"RelayConfig 'auth_token' must be a string or null"});
        }
    }
    return cfg;
}

}  // namespace iroh::relay
