#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "iroh/base/key.hpp"
#include "iroh/dns/endpoint_info.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/io/http_client.hpp"
#include "iroh/net/discovery/address_lookup.hpp"

namespace iroh::net {

/// Default TTL in seconds for Pkarr DNS TXT records.
inline constexpr uint32_t kDefaultPkarrTtl = 30;

/// Default republish interval in milliseconds (5 minutes).
inline constexpr int64_t kDefaultPkarrRepublishIntervalMs = 5 * 60 * 1000;

struct PkarrPublisherOptions {
    std::string pkarr_relay_url;
    uint32_t ttl = kDefaultPkarrTtl;
    int64_t republish_interval_ms = kDefaultPkarrRepublishIntervalMs;
    dns::AddrFilter addr_filter = dns::AddrFilter::relay_only();
    int64_t http_timeout_ms = 10'000;

    [[nodiscard]] static PkarrPublisherOptions n0_dns();
    [[nodiscard]] static PkarrPublisherOptions n0_prod();
    [[nodiscard]] static PkarrPublisherOptions n0_staging();
};

/// Publishes signed Pkarr packets via HTTP PUT `<pkarr_relay>/<z32(id)>`.
/// Matches `iroh/src/address_lookup/pkarr.rs::PkarrPublisher`:
/// - Filters addresses with `addr_filter` (defaults to `AddrFilter::relay_only()`).
/// - Republishes every 5 minutes on success.
/// - Linear backoff retry after `failed_attempts` seconds (1s, 2s, 3s, ...) on failure.
class PkarrPublisher final : public AddressLookup {
public:
    static constexpr std::string_view kProvenance = "pkarr";

    PkarrPublisher(base::SecretKey secret_key,
                   io::HttpClient* http_client,
                   io::EventLoop* event_loop,
                   PkarrPublisherOptions options = PkarrPublisherOptions::n0_dns());
    ~PkarrPublisher() override;

    PkarrPublisher(const PkarrPublisher&) = delete;
    PkarrPublisher& operator=(const PkarrPublisher&) = delete;

    [[nodiscard]] std::string_view provenance() const override { return kProvenance; }
    void publish(const dns::EndpointData& data) override;
    bool resolve(const base::EndpointId& endpoint_id,
                 ResolveCallbacks callbacks,
                 ResolveHandle* out_handle = nullptr) override;

    /// Cancels any pending timers and in-flight HTTP PUT requests.
    void stop();

    [[nodiscard]] uint64_t successful_publishes() const noexcept { return state_->success_count; }
    [[nodiscard]] uint64_t failed_attempts() const noexcept { return state_->failed_attempts; }

private:
    struct InternalState {
        base::SecretKey secret_key;
        base::EndpointId endpoint_id;
        io::HttpClient* http_client = nullptr;
        io::EventLoop* event_loop = nullptr;
        PkarrPublisherOptions options;

        std::optional<dns::EndpointInfo> latest_info;
        bool in_flight = false;
        bool dirty_while_in_flight = false;
        bool stopped = false;
        uint64_t failed_attempts = 0;
        uint64_t success_count = 0;
        io::TimerId timer_id = io::kInvalidTimerId;
        io::RequestHandle active_request;
    };

    static void trigger_publish(const std::shared_ptr<InternalState>& st);
    static void schedule_timer(const std::shared_ptr<InternalState>& st, int64_t delay_ms);
    static std::string build_pkarr_url(std::string_view base_url, const base::EndpointId& id);

    std::shared_ptr<InternalState> state_;
};

struct PkarrResolverOptions {
    std::string pkarr_relay_url;
    int64_t http_timeout_ms = 10'000;
    /// Maximum number of endpoints tracked in the anti-rollback LRU cache (0 disables cache).
    size_t max_cache_entries = 1024;

    [[nodiscard]] static PkarrResolverOptions n0_dns();
    [[nodiscard]] static PkarrResolverOptions n0_prod();
    [[nodiscard]] static PkarrResolverOptions n0_staging();
};

/// Resolves signed Pkarr packets via HTTP GET `<pkarr_relay>/<z32(id)>` and verifies Ed25519 sig.
class PkarrResolver final : public AddressLookup {
public:
    static constexpr std::string_view kProvenance = "pkarr";

    PkarrResolver(io::HttpClient* http_client,
                  PkarrResolverOptions options = PkarrResolverOptions::n0_dns());

    [[nodiscard]] std::string_view provenance() const override { return kProvenance; }
    void publish(const dns::EndpointData& data) override;
    bool resolve(const base::EndpointId& endpoint_id,
                 ResolveCallbacks callbacks,
                 ResolveHandle* out_handle = nullptr) override;

    [[nodiscard]] static std::string build_pkarr_url(std::string_view base_url,
                                                     const base::EndpointId& id);

private:
    struct AntiRollbackCache;

    io::HttpClient* http_client_ = nullptr;
    PkarrResolverOptions options_;
    std::shared_ptr<AntiRollbackCache> cache_;
};

}  // namespace iroh::net
