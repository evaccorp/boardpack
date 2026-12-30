#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/base/result.hpp"
#include "iroh/dns/endpoint_info.hpp"

namespace iroh::net {

/// Error returned by an individual AddressLookup service.
struct AddressLookupError {
    std::string provenance;
    std::string message;

    bool operator==(const AddressLookupError& other) const = default;
};

/// Aggregate failure returned when an address lookup yields no results across all services.
struct AddressLookupFailed {
    std::vector<AddressLookupError> errors;

    bool operator==(const AddressLookupFailed& other) const = default;
};

/// A single resolved endpoint entry returned by an AddressLookup service.
struct AddressLookupItem {
    dns::EndpointInfo endpoint_info;
    std::string provenance;
    std::optional<uint64_t> last_updated_us;

    [[nodiscard]] const base::EndpointId& endpoint_id() const noexcept {
        return endpoint_info.endpoint_id;
    }
    [[nodiscard]] base::EndpointAddr to_endpoint_addr() const {
        return endpoint_info.to_endpoint_addr();
    }
    [[nodiscard]] std::vector<base::RelayUrl> relay_urls() const {
        return endpoint_info.relay_urls();
    }
    [[nodiscard]] std::vector<base::SocketAddr> ip_addrs() const {
        return endpoint_info.ip_addrs();
    }
};

/// Cancellable handle for an in-flight resolve() operation.
///
/// Threading contract: `ResolveHandle` and `AddressLookup` callbacks have single-threaded
/// `EventLoop` affinity. Invoke `cancel()` only from the owning `EventLoop` thread.
class ResolveHandle {
public:
    struct State {
        std::atomic<bool> cancelled{false};
        std::function<void()> on_cancel;
    };

    ResolveHandle() = default;
    explicit ResolveHandle(std::shared_ptr<State> state) : state_(std::move(state)) {}

    void cancel();
    [[nodiscard]] bool is_cancelled() const noexcept {
        return state_ && state_->cancelled.load();
    }

private:
    std::shared_ptr<State> state_;
};

/// Callbacks for streaming resolution results from an AddressLookup service.
struct ResolveCallbacks {
    /// Called zero or more times when an item is discovered.
    std::function<void(AddressLookupItem)> on_item;
    /// Called zero or more times if an underlying service errors (stream may still yield items!).
    std::function<void(AddressLookupError)> on_error;
    /// Called exactly once when this resolver finishes (unless cancelled).
    std::function<void()> on_complete;
};

/// Abstract interface for publishing and resolving iroh endpoint addressing information.
///
/// Threading contract: implementations and callbacks have single-threaded `EventLoop` affinity.
class AddressLookup {
public:
    virtual ~AddressLookup() = default;

    [[nodiscard]] virtual std::string_view provenance() const = 0;

    /// Publishes this endpoint's addressing information (no-op for resolve-only services).
    virtual void publish(const dns::EndpointData& data) = 0;

    /// Resolves addressing information for `endpoint_id`.
    /// Returns false if this service does not support resolving or has nothing to start.
    /// Otherwise returns true and delivers items/errors/completion via `callbacks`.
    virtual bool resolve(const base::EndpointId& endpoint_id,
                         ResolveCallbacks callbacks,
                         ResolveHandle* out_handle = nullptr) = 0;
};

/// Counters tracking AddressLookupServices outcomes (matching `iroh/src/address_lookup/metrics.rs`).
struct AddressLookupMetrics {
    uint64_t lookups = 0;
    uint64_t lookups_failed = 0;
    std::map<std::string, uint64_t> service_results;
    std::map<std::string, uint64_t> service_errors;
};

/// Composes multiple `AddressLookup` services concurrently (matching `AddressLookupServices`).
///
/// Key guarantees:
/// - `publish()` applies optional `AddrFilter` and fans out to every registered service.
/// - `resolve()` queries all services concurrently; an early error from one service NEVER aborts
///   slower resolvers (regression parity for iroh#4125).
class AddressLookupServices {
public:
    AddressLookupServices();
    ~AddressLookupServices();

    AddressLookupServices(const AddressLookupServices&) = delete;
    AddressLookupServices& operator=(const AddressLookupServices&) = delete;
    AddressLookupServices(AddressLookupServices&&) = delete;
    AddressLookupServices& operator=(AddressLookupServices&&) = delete;

    void add(std::shared_ptr<AddressLookup> service);
    void set_addr_filter(dns::AddrFilter filter);

    [[nodiscard]] size_t size() const noexcept { return services_.size(); }
    [[nodiscard]] bool empty() const noexcept { return services_.empty(); }

    void publish(const dns::EndpointData& data);

    /// Concurrently resolves `endpoint_id` across all registered services.
    /// `on_item` is called for each discovered item.
    /// `on_done` is called once all services finish: `Ok()` if >=1 item was found, else `Err(...)`.
    ResolveHandle resolve(
        const base::EndpointId& endpoint_id,
        std::function<void(AddressLookupItem)> on_item,
        std::function<void(Result<void, AddressLookupFailed>)> on_done);

    [[nodiscard]] const AddressLookupMetrics& metrics() const noexcept { return state_->metrics; }

private:
    struct ActiveResolve {
        ResolveHandle handle;
        // Keeps MergeState strongly alive until completion, explicit cancel, or destruction
        // even if a child AddressLookup implementation drops its ResolveCallbacks (no cycle,
        // since MergeState holds weak_ptr<SharedState> and on_cancel holds weak_ptr<MergeState>).
        std::shared_ptr<void> merge_state;
    };

    struct SharedState {
        bool alive = true;
        AddressLookupMetrics metrics;
        std::map<uint64_t, ActiveResolve> active_resolves;
        uint64_t next_resolve_id = 1;
    };

    std::shared_ptr<SharedState> state_;
    std::vector<std::shared_ptr<AddressLookup>> services_;
    std::optional<dns::AddrFilter> addr_filter_;
};

}  // namespace iroh::net
