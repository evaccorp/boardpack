#include "iroh/endpoint/config.hpp"
#include "iroh/endpoint/hooks.hpp"

#include <utility>

#include "iroh/net/discovery/defaults.hpp"

namespace iroh::endpoint {

RelayMode RelayMode::custom_urls(std::vector<base::RelayUrl> urls) {
    return RelayMode(RelayModeKind::Custom,
                     relay::RelayMap::from_urls(std::span<const base::RelayUrl>(urls)));
}

relay::RelayMap RelayMode::relay_map() const {
    switch (kind_) {
        case RelayModeKind::Disabled:
            return relay::RelayMap::empty();
        case RelayModeKind::Default: {
            const auto urls = net::defaults::prod::default_relay_urls();
            return relay::RelayMap::from_urls(std::span<const base::RelayUrl>(urls));
        }
        case RelayModeKind::Staging: {
            const auto urls = net::defaults::staging::default_relay_urls();
            return relay::RelayMap::from_urls(std::span<const base::RelayUrl>(urls));
        }
        case RelayModeKind::Custom:
            return custom_map_;
    }
    return relay::RelayMap::empty();
}

RelayMode default_relay_mode() {
    if (net::defaults::force_staging_infra()) {
        return RelayMode::staging();
    }
    return RelayMode::default_mode();
}

namespace {

class CallbackEndpointHooks final : public EndpointHooks {
public:
    explicit CallbackEndpointHooks(EndpointHookCallbacks cbs) : cbs_(std::move(cbs)) {}

    BeforeConnectOutcome before_connect(const base::EndpointAddr& remote_addr,
                                        std::span<const uint8_t> alpn) override {
        if (cbs_.before_connect) {
            return cbs_.before_connect(remote_addr, alpn);
        }
        return BeforeConnectOutcome::Accept;
    }

    AfterHandshakeOutcome after_handshake(const Connection& conn) override {
        if (cbs_.after_handshake) {
            return cbs_.after_handshake(conn);
        }
        return AfterHandshakeOutcome::accept();
    }

private:
    EndpointHookCallbacks cbs_;
};

}  // namespace

std::shared_ptr<EndpointHooks> make_endpoint_hooks(EndpointHookCallbacks callbacks) {
    return std::make_shared<CallbackEndpointHooks>(std::move(callbacks));
}

}  // namespace iroh::endpoint
