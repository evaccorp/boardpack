#include "iroh/net/discovery/pkarr_lookup.hpp"

#include <algorithm>
#include <list>
#include <map>
#include <utility>
#include <vector>

#include "iroh/dns/pkarr.hpp"
#include "iroh/net/discovery/defaults.hpp"

namespace iroh::net {
namespace {

bool is_valid_pkarr_base_url(std::string_view base_url) noexcept {
    if (base_url.empty()) return false;
    for (char c : base_url) {
        unsigned char uc = static_cast<unsigned char>(c);
        if (uc <= 0x20 || uc == 0x7F || c == '?' || c == '#' || c == '\\') {
            return false;
        }
    }
    size_t scheme_end = base_url.find("://");
    if (scheme_end == std::string_view::npos || scheme_end == 0) {
        return false;
    }
    std::string_view rest = base_url.substr(scheme_end + 3);
    size_t path_start = rest.find('/');
    std::string_view authority =
        (path_start == std::string_view::npos) ? rest : rest.substr(0, path_start);
    if (authority.empty() || authority.find('@') != std::string_view::npos) {
        return false;
    }
    return true;
}

std::string splice_pkarr_url(std::string_view base_url, const base::EndpointId& id) {
    size_t suffix_pos = base_url.find_first_of("?#");
    std::string_view path_part =
        (suffix_pos == std::string_view::npos) ? base_url : base_url.substr(0, suffix_pos);
    std::string_view suffix_part =
        (suffix_pos == std::string_view::npos) ? std::string_view{} : base_url.substr(suffix_pos);
    std::string url(path_part);
    if (!url.empty() && url.back() == '/') {
        url.pop_back();
    }
    url.push_back('/');
    url += id.to_z32();
    url += suffix_part;
    return url;
}

int64_t capped_retry_delay_ms(uint64_t failed_attempts, int64_t cap_ms) noexcept {
    if (cap_ms <= 0) return 0;
    const uint64_t cap_u = static_cast<uint64_t>(cap_ms);
    if (failed_attempts > cap_u / 1000u) {
        return cap_ms;
    }
    return static_cast<int64_t>(failed_attempts * 1000u);
}

}  // namespace

// --- PkarrPublisherOptions ---

PkarrPublisherOptions PkarrPublisherOptions::n0_dns() {
    PkarrPublisherOptions opts;
    opts.pkarr_relay_url = std::string(defaults::default_pkarr_relay_url());
    return opts;
}

PkarrPublisherOptions PkarrPublisherOptions::n0_prod() {
    PkarrPublisherOptions opts;
    opts.pkarr_relay_url = std::string(defaults::kN0DnsPkarrRelayProd);
    return opts;
}

PkarrPublisherOptions PkarrPublisherOptions::n0_staging() {
    PkarrPublisherOptions opts;
    opts.pkarr_relay_url = std::string(defaults::kN0DnsPkarrRelayStaging);
    return opts;
}

// --- PkarrPublisher ---

std::string PkarrPublisher::build_pkarr_url(std::string_view base_url, const base::EndpointId& id) {
    return splice_pkarr_url(base_url, id);
}

PkarrPublisher::PkarrPublisher(base::SecretKey secret_key,
                               io::HttpClient* http_client,
                               io::EventLoop* event_loop,
                               PkarrPublisherOptions options)
    : state_(std::make_shared<InternalState>()) {
    state_->endpoint_id = secret_key.public_key();
    state_->secret_key = std::move(secret_key);
    state_->http_client = http_client;
    state_->event_loop = event_loop;
    state_->options = std::move(options);
}

PkarrPublisher::~PkarrPublisher() {
    stop();
}

void PkarrPublisher::stop() {
    if (!state_ || state_->stopped) return;
    state_->stopped = true;
    state_->secret_key = base::SecretKey{};
    state_->active_request.cancel();
    if (state_->event_loop && state_->timer_id != io::kInvalidTimerId) {
        state_->event_loop->cancel_timer(state_->timer_id);
        state_->timer_id = io::kInvalidTimerId;
    }
}

void PkarrPublisher::publish(const dns::EndpointData& data) {
    auto st = state_;
    if (!st || st->stopped) return;
    auto filter = st->options.addr_filter;
    auto filtered = data.apply_filter(filter);
    if (st->stopped) return;
    st->latest_info = dns::EndpointInfo::from_parts(st->endpoint_id, std::move(filtered));

    if (st->in_flight) {
        st->dirty_while_in_flight = true;
        return;
    }
    if (st->event_loop && st->timer_id != io::kInvalidTimerId) {
        st->event_loop->cancel_timer(st->timer_id);
        st->timer_id = io::kInvalidTimerId;
    }
    trigger_publish(st);
}

bool PkarrPublisher::resolve(const base::EndpointId& /*endpoint_id*/,
                             ResolveCallbacks /*callbacks*/,
                             ResolveHandle* /*out_handle*/) {
    return false;
}

void PkarrPublisher::schedule_timer(const std::shared_ptr<InternalState>& st, int64_t delay_ms) {
    if (st->stopped || !st->event_loop) return;
    if (st->timer_id != io::kInvalidTimerId) {
        st->event_loop->cancel_timer(st->timer_id);
    }
    st->timer_id = st->event_loop->schedule_after(delay_ms, [st]() {
        st->timer_id = io::kInvalidTimerId;
        if (!st->stopped && !st->in_flight && st->latest_info.has_value()) {
            trigger_publish(st);
        }
    });
}

void PkarrPublisher::trigger_publish(const std::shared_ptr<InternalState>& st) {
    if (st->stopped || !st->http_client || !st->latest_info.has_value()) return;

    if (!is_valid_pkarr_base_url(st->options.pkarr_relay_url)) {
        st->failed_attempts++;
        return;
    }

    auto pkt_res = st->latest_info->to_pkarr_signed_packet(st->secret_key, st->options.ttl);
    if (pkt_res.is_err()) {
        st->failed_attempts++;
        // Deterministic local build error (PacketTooLarge/DnsError): do not retry until
        // publish() updates latest_info.
        return;
    }

    io::HttpRequest req;
    req.method = io::HttpMethod::kPut;
    req.url = build_pkarr_url(st->options.pkarr_relay_url, st->endpoint_id);
    req.body = pkt_res.value().to_relay_payload();
    req.timeout_ms = st->options.http_timeout_ms;
    req.max_response_bytes = 64 * 1024;

    st->in_flight = true;
    st->dirty_while_in_flight = false;

    st->active_request = st->http_client->send(std::move(req), [st](io::HttpResponse resp) {
        st->in_flight = false;
        if (st->stopped) return;

        if (resp.ok()) {
            st->failed_attempts = 0;
            st->success_count++;
            if (st->dirty_while_in_flight) {
                trigger_publish(st);
            } else {
                schedule_timer(st, st->options.republish_interval_ms);
            }
        } else {
            st->failed_attempts++;
            if (st->dirty_while_in_flight) {
                trigger_publish(st);
            } else {
                // Linear retry backoff capped at republish_interval_ms (overflow-safe).
                schedule_timer(
                    st, capped_retry_delay_ms(st->failed_attempts,
                                              st->options.republish_interval_ms));
            }
        }
    });
}

// --- PkarrResolverOptions ---

PkarrResolverOptions PkarrResolverOptions::n0_dns() {
    PkarrResolverOptions opts;
    opts.pkarr_relay_url = std::string(defaults::default_pkarr_relay_url());
    return opts;
}

PkarrResolverOptions PkarrResolverOptions::n0_prod() {
    PkarrResolverOptions opts;
    opts.pkarr_relay_url = std::string(defaults::kN0DnsPkarrRelayProd);
    return opts;
}

PkarrResolverOptions PkarrResolverOptions::n0_staging() {
    PkarrResolverOptions opts;
    opts.pkarr_relay_url = std::string(defaults::kN0DnsPkarrRelayStaging);
    return opts;
}

// --- PkarrResolver ---

struct PkarrResolver::AntiRollbackCache {
    explicit AntiRollbackCache(size_t cap) : capacity(cap) {}

    struct Entry {
        dns::Timestamp timestamp;
        std::vector<uint8_t> dns_bytes;
        std::list<base::EndpointId>::iterator lru_it;
    };

    bool check_and_update(const base::EndpointId& id, const dns::SignedPacket& pkt) {
        if (capacity == 0) {
            return true;
        }
        const dns::Timestamp ts = pkt.timestamp();
        const auto dns_span = pkt.encoded_packet();

        auto it = entries.find(id);
        if (it != entries.end()) {
            auto& entry = it->second;
            if (ts < entry.timestamp) {
                return false;
            }
            if (ts == entry.timestamp) {
                const bool same_bytes =
                    entry.dns_bytes.size() == dns_span.size() &&
                    std::equal(dns_span.begin(), dns_span.end(), entry.dns_bytes.begin());
                if (!same_bytes &&
                    !std::lexicographical_compare(entry.dns_bytes.begin(), entry.dns_bytes.end(),
                                                  dns_span.begin(), dns_span.end())) {
                    return false;
                }
                if (!same_bytes) {
                    entry.dns_bytes.assign(dns_span.begin(), dns_span.end());
                }
            } else {
                entry.timestamp = ts;
                entry.dns_bytes.assign(dns_span.begin(), dns_span.end());
            }
            lru.splice(lru.begin(), lru, entry.lru_it);
            return true;
        }

        if (entries.size() >= capacity) {
            const base::EndpointId& victim = lru.back();
            entries.erase(victim);
            lru.pop_back();
        }
        lru.push_front(id);
        struct LruRollbackGuard {
            std::list<base::EndpointId>& lru_ref;
            bool committed = false;
            ~LruRollbackGuard() {
                if (!committed) {
                    lru_ref.pop_front();
                }
            }
        } guard{lru};
        auto [ins_it, inserted] = entries.emplace(
            id, Entry{ts, std::vector<uint8_t>(dns_span.begin(), dns_span.end()), lru.begin()});
        (void)ins_it;
        if (inserted) {
            guard.committed = true;
        }
        return inserted;
    }

    size_t capacity = 1024;
    std::list<base::EndpointId> lru;
    std::map<base::EndpointId, Entry> entries;
};

std::string PkarrResolver::build_pkarr_url(std::string_view base_url, const base::EndpointId& id) {
    return splice_pkarr_url(base_url, id);
}

PkarrResolver::PkarrResolver(io::HttpClient* http_client, PkarrResolverOptions options)
    : http_client_(http_client),
      options_(std::move(options)),
      cache_(std::make_shared<AntiRollbackCache>(options_.max_cache_entries)) {}

void PkarrResolver::publish(const dns::EndpointData& /*data*/) {}

bool PkarrResolver::resolve(const base::EndpointId& endpoint_id,
                            ResolveCallbacks callbacks,
                            ResolveHandle* out_handle) {
    if (!http_client_) return false;
    if (!is_valid_pkarr_base_url(options_.pkarr_relay_url)) {
        if (callbacks.on_error) {
            callbacks.on_error(
                AddressLookupError{std::string(kProvenance), "invalid Pkarr relay base URL"});
        }
        if (callbacks.on_complete) callbacks.on_complete();
        return true;
    }

    auto handle_state = std::make_shared<ResolveHandle::State>();
    io::HttpRequest req;
    req.method = io::HttpMethod::kGet;
    req.url = build_pkarr_url(options_.pkarr_relay_url, endpoint_id);
    req.timeout_ms = options_.http_timeout_ms;
    req.max_response_bytes = dns::kMaxSignedPacketSize - 32;

    auto http_handle = std::make_shared<io::RequestHandle>();
    handle_state->on_cancel = [http_handle]() { http_handle->cancel(); };
    auto cache = cache_;

    *http_handle = http_client_->send(
        std::move(req),
        [endpoint_id, handle_state, cache,
         cbs = std::move(callbacks)](io::HttpResponse resp) mutable {
            if (handle_state->cancelled.load()) return;

            if (!resp.error.ok()) {
                if (cbs.on_error) {
                    cbs.on_error(AddressLookupError{std::string(kProvenance), resp.error.message});
                }
                if (cbs.on_complete) cbs.on_complete();
                return;
            }
            if (resp.status_code < 200 || resp.status_code >= 300) {
                if (cbs.on_error) {
                    cbs.on_error(AddressLookupError{
                        std::string(kProvenance),
                        "HTTP status " + std::to_string(resp.status_code)});
                }
                if (cbs.on_complete) cbs.on_complete();
                return;
            }

            auto pkt_res = dns::SignedPacket::from_relay_payload(endpoint_id, resp.body);
            if (pkt_res.is_err()) {
                if (cbs.on_error) {
                    cbs.on_error(
                        AddressLookupError{std::string(kProvenance), pkt_res.error().message});
                }
                if (cbs.on_complete) cbs.on_complete();
                return;
            }

            if (cache && !cache->check_and_update(endpoint_id, pkt_res.value())) {
                if (cbs.on_error) {
                    cbs.on_error(AddressLookupError{
                        std::string(kProvenance), "Pkarr packet timestamp rollback rejected"});
                }
                if (cbs.on_complete) cbs.on_complete();
                return;
            }

            auto info_res = dns::EndpointInfo::from_pkarr_signed_packet(pkt_res.value());
            if (info_res.is_err()) {
                if (cbs.on_error) {
                    cbs.on_error(
                        AddressLookupError{std::string(kProvenance), info_res.error().message});
                }
                if (cbs.on_complete) cbs.on_complete();
                return;
            }

            AddressLookupItem item{
                std::move(info_res).value(),
                std::string(kProvenance),
                pkt_res.value().timestamp().as_micros(),
            };
            if (cbs.on_item) cbs.on_item(std::move(item));
            if (cbs.on_complete) cbs.on_complete();
        });

    if (out_handle) {
        *out_handle = ResolveHandle(handle_state);
    }
    return true;
}

}  // namespace iroh::net
