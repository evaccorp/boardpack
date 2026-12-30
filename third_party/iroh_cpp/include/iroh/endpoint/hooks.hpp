#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"

namespace iroh::endpoint {

class Connection;

/// Outcome of `EndpointHooks::before_connect`.
enum class BeforeConnectOutcome {
    Accept,
    Reject,
};

/// Outcome of `EndpointHooks::after_handshake`.
struct AfterHandshakeOutcome {
    bool accepted = true;
    uint64_t error_code = 0;
    std::vector<uint8_t> reason;

    [[nodiscard]] static AfterHandshakeOutcome accept() {
        return AfterHandshakeOutcome{true, 0, {}};
    }

    [[nodiscard]] static AfterHandshakeOutcome reject(uint64_t error_code,
                                                      std::span<const uint8_t> reason = {}) {
        return AfterHandshakeOutcome{
            false,
            error_code,
            std::vector<uint8_t>(reason.begin(), reason.end()),
        };
    }

    [[nodiscard]] static AfterHandshakeOutcome reject(uint64_t error_code,
                                                      std::string_view reason) {
        return AfterHandshakeOutcome{
            false,
            error_code,
            std::vector<uint8_t>(reason.begin(), reason.end()),
        };
    }

    [[nodiscard]] bool is_accepted() const noexcept { return accepted; }
    [[nodiscard]] bool is_rejected() const noexcept { return !accepted; }
};

/// Intercepts connection establishment on an `Endpoint` (matching `iroh::endpoint::EndpointHooks`).
///
/// Installed hooks execute in registration order; the first `Reject` aborts processing and
/// skips subsequent hooks. Do NOT store a strong `Endpoint` inside a hook (would form a cycle).
class EndpointHooks {
public:
    virtual ~EndpointHooks() = default;

    /// Called before any packets are sent for an outbound `connect` / `connect_with_opts`.
    virtual BeforeConnectOutcome before_connect(const base::EndpointAddr& /*remote_addr*/,
                                                std::span<const uint8_t> /*alpn*/) {
        return BeforeConnectOutcome::Accept;
    }

    /// Called for both inbound and outbound connections once the TLS handshake completes.
    /// For resumed 0-RTT/0.5-RTT connections, this hook is invoked once upon PSK identity and
    /// ALPN verification before delivering the 0-RTT connection, and is not re-invoked on
    /// 1-RTT handshake completion (`EP-4`).
    /// Returning `Reject` closes the connection with the supplied `error_code` and `reason`.
    virtual AfterHandshakeOutcome after_handshake(const Connection& /*conn*/) {
        return AfterHandshakeOutcome::accept();
    }
};

/// Convenience lambda-based callbacks for installing `EndpointHooks` without subclassing.
struct EndpointHookCallbacks {
    std::function<BeforeConnectOutcome(const base::EndpointAddr&, std::span<const uint8_t>)>
        before_connect;
    std::function<AfterHandshakeOutcome(const Connection&)> after_handshake;
};

[[nodiscard]] std::shared_ptr<EndpointHooks> make_endpoint_hooks(
    EndpointHookCallbacks callbacks);

}  // namespace iroh::endpoint
