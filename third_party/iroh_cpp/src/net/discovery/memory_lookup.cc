#include "iroh/net/discovery/memory_lookup.hpp"

#include <chrono>

namespace iroh::net {
namespace {

uint64_t now_unix_us() {
    auto dur = std::chrono::system_clock::now().time_since_epoch();
    auto count = std::chrono::duration_cast<std::chrono::microseconds>(dur).count();
    return (count < 0) ? 0u : static_cast<uint64_t>(count);
}

}  // namespace

MemoryLookup::MemoryLookup() : provenance_(kDefaultProvenance) {}

MemoryLookup::MemoryLookup(std::string provenance) : provenance_(std::move(provenance)) {}

MemoryLookup MemoryLookup::from_endpoint_info(const std::vector<dns::EndpointInfo>& infos) {
    MemoryLookup lookup;
    for (const auto& info : infos) {
        lookup.add_endpoint_info(info);
    }
    return lookup;
}

std::optional<dns::EndpointData> MemoryLookup::set_endpoint_info(dns::EndpointInfo info) {
    const uint64_t ts = now_unix_us();
    auto it = endpoints_.find(info.endpoint_id);
    if (it != endpoints_.end()) {
        auto prev = std::move(it->second.data);
        it->second = StoredInfo{std::move(info.data), ts};
        return prev;
    }
    endpoints_.emplace(info.endpoint_id, StoredInfo{std::move(info.data), ts});
    return std::nullopt;
}

std::optional<dns::EndpointData> MemoryLookup::set_endpoint_info(const base::EndpointAddr& addr) {
    return set_endpoint_info(dns::EndpointInfo::from_endpoint_addr(addr));
}

void MemoryLookup::add_endpoint_info(dns::EndpointInfo info) {
    const uint64_t ts = now_unix_us();
    auto it = endpoints_.find(info.endpoint_id);
    if (it != endpoints_.end()) {
        it->second.data.add_addrs(info.data.addrs());
        it->second.data.set_user_data(info.data.user_data());
        it->second.last_updated_us = ts;
    } else {
        endpoints_.emplace(info.endpoint_id, StoredInfo{std::move(info.data), ts});
    }
}

void MemoryLookup::add_endpoint_info(const base::EndpointAddr& addr) {
    add_endpoint_info(dns::EndpointInfo::from_endpoint_addr(addr));
}

std::optional<dns::EndpointInfo> MemoryLookup::get_endpoint_info(const base::EndpointId& id) const {
    auto it = endpoints_.find(id);
    if (it == endpoints_.end()) return std::nullopt;
    return dns::EndpointInfo::from_parts(id, it->second.data);
}

std::optional<dns::EndpointInfo> MemoryLookup::remove_endpoint_info(const base::EndpointId& id) {
    auto it = endpoints_.find(id);
    if (it == endpoints_.end()) return std::nullopt;
    auto info = dns::EndpointInfo::from_parts(id, std::move(it->second.data));
    endpoints_.erase(it);
    return info;
}

void MemoryLookup::publish(const dns::EndpointData& /*data*/) {}

bool MemoryLookup::resolve(const base::EndpointId& endpoint_id,
                           ResolveCallbacks callbacks,
                           ResolveHandle* /*out_handle*/) {
    auto it = endpoints_.find(endpoint_id);
    if (it == endpoints_.end()) {
        return false;
    }
    AddressLookupItem item{
        dns::EndpointInfo::from_parts(endpoint_id, it->second.data),
        provenance_,
        it->second.last_updated_us,
    };
    if (callbacks.on_item) callbacks.on_item(std::move(item));
    if (callbacks.on_complete) callbacks.on_complete();
    return true;
}

}  // namespace iroh::net
