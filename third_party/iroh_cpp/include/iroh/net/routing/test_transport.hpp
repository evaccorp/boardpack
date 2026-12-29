#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/base/result.hpp"
#include "iroh/net/discovery/address_lookup.hpp"

namespace iroh::net {

/// Transport ID reserved for in-memory TestNetwork (`TRANSPORTS.md`).
inline constexpr uint64_t kTestTransportId = 0x20;

/// Default per-endpoint packet queue capacity in `TestNetwork`.
inline constexpr size_t kTestTransportQueueCapacity = 256;

/// Converts an `EndpointId` into its `TestTransport` `CustomAddr` (`0x20`, 32B pubkey).
[[nodiscard]] base::CustomAddr to_test_custom_addr(const base::EndpointId& id);

/// Parses a `TestTransport` `CustomAddr` back into an `EndpointId`.
[[nodiscard]] Result<base::EndpointId, Error> from_test_custom_addr(const base::CustomAddr& addr);

/// An in-memory datagram delivered across `TestNetwork`.
struct TestPacket {
    base::CustomAddr from;
    std::vector<uint8_t> data;
};

class TestNetwork;

/// Per-endpoint handle attached to a `TestNetwork`.
class TestTransport {
public:
    [[nodiscard]] const base::EndpointId& endpoint_id() const noexcept { return id_; }
    [[nodiscard]] base::CustomAddr local_addr() const { return to_test_custom_addr(id_); }
    [[nodiscard]] bool is_valid_send_addr(const base::CustomAddr& addr) const noexcept {
        return addr.id() == kTestTransportId;
    }

    /// Sends one datagram (or splits by `segment_size` if set) to `dst`.
    /// Silently drops packets if recipient's bounded queue is full (matching `test_transport.rs`).
    [[nodiscard]] Result<void, Error> send(const base::CustomAddr& dst,
                                           std::span<const uint8_t> contents,
                                           std::optional<uint16_t> segment_size = std::nullopt);

    /// Pops the next queued incoming packet, if any.
    [[nodiscard]] std::optional<TestPacket> try_recv();

    /// Registers an optional push callback invoked whenever a packet arrives for this endpoint.
    void set_on_packet(std::function<void(TestPacket)> cb);

    [[nodiscard]] size_t queued_count() const;

private:
    friend class TestNetwork;
    TestTransport(base::EndpointId id, std::shared_ptr<struct TestNetworkState> state);

    base::EndpointId id_;
    std::shared_ptr<struct TestNetworkState> state_;
};

/// Simulated zero-network packet bus + built-in `AddressLookup` for deterministic testing.
/// Exact port of `iroh/src/test_utils/test_transport.rs::{TestNetwork, TestTransport}`.
class TestNetwork {
public:
    explicit TestNetwork(size_t queue_capacity = kTestTransportQueueCapacity);

    /// Creates an `AddressLookup` service resolving any endpoint registered on this network.
    [[nodiscard]] std::shared_ptr<AddressLookup> address_lookup() const;

    /// Registers a new endpoint on this network (errors if `id` already registered).
    [[nodiscard]] Result<std::shared_ptr<TestTransport>, Error> create_transport(
        const base::EndpointId& id);

    /// Unregisters an endpoint (causes future sends to it to fail with "channel closed").
    void remove_transport(const base::EndpointId& id);

    [[nodiscard]] bool contains(const base::EndpointId& id) const;

private:
    std::shared_ptr<struct TestNetworkState> state_;
};

}  // namespace iroh::net
