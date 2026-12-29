#pragma once

#include <cstdint>
#include <string_view>
#include <vector>

#include "iroh/base/relay_url.hpp"

namespace iroh::net::defaults {

inline constexpr uint16_t kDefaultRelayQuicPort = 7842;
inline constexpr uint16_t kDefaultHttpPort = 80;
inline constexpr uint16_t kDefaultHttpsPort = 443;
inline constexpr uint16_t kDefaultMetricsPort = 9090;

/// Environment variable that forces staging n0 relays & Pkarr DNS when non-empty.
inline constexpr std::string_view kEnvForceStagingRelays = "IROH_FORCE_STAGING_RELAYS";

/// Official n0.computer Pkarr HTTP relay endpoints.
inline constexpr std::string_view kN0DnsPkarrRelayProd = "https://dns.iroh.link/pkarr";
inline constexpr std::string_view kN0DnsPkarrRelayStaging = "https://staging-dns.iroh.link/pkarr";

/// Production n0.computer relay hostnames (`iroh/src/defaults.rs::prod`).
namespace prod {
inline constexpr std::string_view kNaEastRelayHostname = "use1-1.relay.n0.iroh.link.";
inline constexpr std::string_view kNaWestRelayHostname = "usw1-1.relay.n0.iroh.link.";
inline constexpr std::string_view kEuRelayHostname = "euc1-1.relay.n0.iroh.link.";
inline constexpr std::string_view kApRelayHostname = "aps1-1.relay.n0.iroh.link.";

[[nodiscard]] base::RelayUrl default_na_east_relay();
[[nodiscard]] base::RelayUrl default_na_west_relay();
[[nodiscard]] base::RelayUrl default_eu_relay();
[[nodiscard]] base::RelayUrl default_ap_relay();
[[nodiscard]] std::vector<base::RelayUrl> default_relay_urls();
}  // namespace prod

/// Staging n0.computer relay hostnames (`iroh/src/defaults.rs::staging`).
namespace staging {
inline constexpr std::string_view kNaEastRelayHostname = "use1-1.staging-relay.n0.iroh.link.";
inline constexpr std::string_view kEuRelayHostname = "euc1-1.staging-relay.n0.iroh.link.";

[[nodiscard]] base::RelayUrl default_na_east_relay();
[[nodiscard]] base::RelayUrl default_eu_relay();
[[nodiscard]] std::vector<base::RelayUrl> default_relay_urls();
}  // namespace staging

/// Returns true if `IROH_FORCE_STAGING_RELAYS` environment variable is set and non-empty.
[[nodiscard]] bool force_staging_infra();

/// Returns staging relay URLs if `force_staging_infra()` is true, else production relay URLs.
[[nodiscard]] std::vector<base::RelayUrl> default_relay_urls();

/// Returns staging Pkarr relay URL if `force_staging_infra()` is true, else production Pkarr URL.
[[nodiscard]] std::string_view default_pkarr_relay_url();

}  // namespace iroh::net::defaults
