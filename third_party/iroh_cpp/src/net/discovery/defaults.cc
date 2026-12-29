#include "iroh/net/discovery/defaults.hpp"

#include <cstdlib>
#include <string>

namespace iroh::net::defaults {
namespace {

base::RelayUrl parse_default_https(std::string_view hostname) {
    auto res = base::RelayUrl::parse("https://" + std::string(hostname));
    assert(res.is_ok());
    return std::move(res).value();
}

}  // namespace

namespace prod {

base::RelayUrl default_na_east_relay() {
    return parse_default_https(kNaEastRelayHostname);
}

base::RelayUrl default_na_west_relay() {
    return parse_default_https(kNaWestRelayHostname);
}

base::RelayUrl default_eu_relay() {
    return parse_default_https(kEuRelayHostname);
}

base::RelayUrl default_ap_relay() {
    return parse_default_https(kApRelayHostname);
}

std::vector<base::RelayUrl> default_relay_urls() {
    return {
        default_na_east_relay(),
        default_na_west_relay(),
        default_eu_relay(),
        default_ap_relay(),
    };
}

}  // namespace prod

namespace staging {

base::RelayUrl default_na_east_relay() {
    return parse_default_https(kNaEastRelayHostname);
}

base::RelayUrl default_eu_relay() {
    return parse_default_https(kEuRelayHostname);
}

std::vector<base::RelayUrl> default_relay_urls() {
    return {
        default_na_east_relay(),
        default_eu_relay(),
    };
}

}  // namespace staging

bool force_staging_infra() {
#if defined(_WIN32)
    char* buf = nullptr;
    size_t len = 0;
    if (_dupenv_s(&buf, &len, "IROH_FORCE_STAGING_RELAYS") != 0 || buf == nullptr) {
        return false;
    }
    bool non_empty = buf[0] != '\0';
    std::free(buf);
    return non_empty;
#else
    const char* val = std::getenv("IROH_FORCE_STAGING_RELAYS");
    return val != nullptr && val[0] != '\0';
#endif
}

std::vector<base::RelayUrl> default_relay_urls() {
    return force_staging_infra() ? staging::default_relay_urls() : prod::default_relay_urls();
}

std::string_view default_pkarr_relay_url() {
    return force_staging_infra() ? kN0DnsPkarrRelayStaging : kN0DnsPkarrRelayProd;
}

}  // namespace iroh::net::defaults
