#include "iroh/net/discovery/address_lookup.hpp"

#include <utility>

namespace iroh::net {

void ResolveHandle::cancel() {
    if (!state_) return;
    bool expected = false;
    if (state_->cancelled.compare_exchange_strong(expected, true)) {
        if (state_->on_cancel) {
            auto fn = std::move(state_->on_cancel);
            fn();
        }
    }
}

void AddressLookupServices::add(std::shared_ptr<AddressLookup> service) {
    if (service) {
        services_.push_back(std::move(service));
    }
}

void AddressLookupServices::set_addr_filter(dns::AddrFilter filter) {
    addr_filter_ = std::move(filter);
}

void AddressLookupServices::publish(const dns::EndpointData& data) {
    if (addr_filter_.has_value()) {
        auto filtered = data.apply_filter(*addr_filter_);
        for (const auto& svc : services_) {
            svc->publish(filtered);
        }
    } else {
        for (const auto& svc : services_) {
            svc->publish(data);
        }
    }
}

ResolveHandle AddressLookupServices::resolve(
    const base::EndpointId& endpoint_id,
    std::function<void(AddressLookupItem)> on_item,
    std::function<void(Result<void, AddressLookupFailed>)> on_done) {
    metrics_.lookups++;

    struct MergeState {
        AddressLookupServices* owner = nullptr;
        size_t remaining = 0;
        bool got_any_item = false;
        bool finished = false;
        std::vector<AddressLookupError> errors;
        std::vector<ResolveHandle> child_handles;
        std::shared_ptr<ResolveHandle::State> handle_state;
        std::function<void(AddressLookupItem)> on_item;
        std::function<void(Result<void, AddressLookupFailed>)> on_done;
    };

    auto state = std::make_shared<MergeState>();
    state->owner = this;
    state->handle_state = std::make_shared<ResolveHandle::State>();
    state->on_item = std::move(on_item);
    state->on_done = std::move(on_done);

    state->handle_state->on_cancel = [state]() {
        state->finished = true;
        for (auto& h : state->child_handles) {
            h.cancel();
        }
    };

    auto try_finish = [](const std::shared_ptr<MergeState>& st) {
        if (st->finished || st->remaining > 0 || st->handle_state->cancelled.load()) {
            return;
        }
        st->finished = true;
        if (st->got_any_item) {
            if (st->on_done) st->on_done(Result<void, AddressLookupFailed>::ok());
        } else {
            st->owner->metrics_.lookups_failed++;
            if (st->on_done) {
                st->on_done(Result<void, AddressLookupFailed>::err(
                    AddressLookupFailed{std::move(st->errors)}));
            }
        }
    };

    // Reserve `remaining = 1` sentinel during fan-out so synchronous resolvers don't finalize early.
    state->remaining = 1;
    bool any_started = false;

    for (const auto& svc : services_) {
        if (state->handle_state->cancelled.load()) break;

        state->remaining++;
        ResolveHandle child;
        std::string prov(svc->provenance());
        auto completed_flag = std::make_shared<bool>(false);

        ResolveCallbacks cbs;
        cbs.on_item = [state, prov](AddressLookupItem item) {
            if (state->finished || state->handle_state->cancelled.load()) return;
            state->got_any_item = true;
            const std::string key = item.provenance.empty() ? prov : item.provenance;
            state->owner->metrics_.service_results[key]++;
            if (state->on_item) state->on_item(std::move(item));
        };
        cbs.on_error = [state, prov](AddressLookupError err) {
            if (state->finished || state->handle_state->cancelled.load()) return;
            const std::string key = err.provenance.empty() ? prov : err.provenance;
            state->owner->metrics_.service_errors[key]++;
            state->errors.push_back(std::move(err));
        };
        cbs.on_complete = [state, completed_flag, try_finish]() {
            if (*completed_flag) return;
            *completed_flag = true;
            if (state->remaining > 0) state->remaining--;
            try_finish(state);
        };

        bool started = svc->resolve(endpoint_id, std::move(cbs), &child);
        if (!started) {
            if (!*completed_flag) {
                *completed_flag = true;
                state->remaining--;
            }
        } else {
            any_started = true;
            state->child_handles.push_back(std::move(child));
        }
    }

    (void)any_started;
    state->remaining--;  // Release sentinel.
    try_finish(state);

    return ResolveHandle(state->handle_state);
}

}  // namespace iroh::net
