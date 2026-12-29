#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/dns/endpoint_info.hpp"
#include "iroh/net/discovery/address_lookup.hpp"

namespace iroh::net {

/// In-memory AddressLookup for out-of-band addressing info (matching `iroh::address_lookup::MemoryLookup`).
class MemoryLookup final : public AddressLookup {
public:
    static constexpr std::string_view kDefaultProvenance = "memory_lookup";

    MemoryLookup();
    explicit MemoryLookup(std::string provenance);

    [[nodiscard]] static MemoryLookup from_endpoint_info(
        const std::vector<dns::EndpointInfo>& infos);

    /// Overwrites any existing info for `info.endpoint_id`. Returns previous data if any.
    std::optional<dns::EndpointData> set_endpoint_info(dns::EndpointInfo info);
    std::optional<dns::EndpointData> set_endpoint_info(const base::EndpointAddr& addr);

    /// Merges addressing information into existing entry (or inserts a new one).
    void add_endpoint_info(dns::EndpointInfo info);
    void add_endpoint_info(const base::EndpointAddr& addr);

    [[nodiscard]] std::optional<dns::EndpointInfo> get_endpoint_info(
        const base::EndpointId& id) const;

    std::optional<dns::EndpointInfo> remove_endpoint_info(const base::EndpointId& id);

    // AddressLookup interface
    [[nodiscard]] std::string_view provenance() const override { return provenance_; }
    void publish(const dns::EndpointData& data) override;
    bool resolve(const base::EndpointId& endpoint_id,
                 ResolveCallbacks callbacks,
                 ResolveHandle* out_handle = nullptr) override;

private:
    struct StoredInfo {
        dns::EndpointData data;
        uint64_t last_updated_us = 0;
    };

    std::string provenance_;
    std::map<base::EndpointId, StoredInfo> endpoints_;
};

}  // namespace iroh::net
