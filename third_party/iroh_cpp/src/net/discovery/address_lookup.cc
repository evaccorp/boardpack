#include "iroh/net/discovery/address_lookup.hpp"

#include <utility>

namespace iroh::net {

void ResolveHandle::cancel() {
    if (!state_) return;
    bool expected = false;
    if (state_->cancelled.compare_exchange_strong(expected, true)) {
        if (state_->on_cancel) {
            auto fn = std::move(state_->on_cancel);
            state_->on_cancel = nullptr;
            fn();
        }
    }
}

AddressLookupServices::AddressLookupServices() : state_(std::make_shared<SharedState>()) {}

AddressLookupServices::~AddressLookupServices() {
    if (!state_) return;
    state_->alive = false;
    auto active = std::move(state_->active_resolves);
    state_->active_resolves.clear();
    for (auto& [id, entry] : active) {
        (void)id;
        entry.handle.cancel();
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
    auto services_snapshot = services_;
    auto filter_snapshot = addr_filter_;
    if (filter_snapshot.has_value()) {
        auto filtered = data.apply_filter(*filter_snapshot);
        for (const auto& svc : services_snapshot) {
            svc->publish(filtered);
        }
    } else {
        for (const auto& svc : services_snapshot) {
            svc->publish(data);
        }
    }
}

ResolveHandle AddressLookupServices::resolve(
    const base::EndpointId& endpoint_id,
    std::function<void(AddressLookupItem)> on_item,
    std::function<void(Result<void, AddressLookupFailed>)> on_done) {
    auto own_state = state_;
    own_state->metrics.lookups++;

    struct MergeState {
        std::weak_ptr<SharedState> owner;
        uint64_t resolve_id = 0;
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
    state->owner = own_state;
    state->resolve_id = own_state->next_resolve_id++;
    state->handle_state = std::make_shared<ResolveHandle::State>();
    state->on_item = std::move(on_item);
    state->on_done = std::move(on_done);

    // Capture weak_ptr to MergeState to prevent a MergeState <-> handle_state reference cycle.
    std::weak_ptr<MergeState> weak_state = state;
    state->handle_state->on_cancel = [weak_state]() {
        auto st = weak_state.lock();
        if (!st) return;
        st->finished = true;
        if (auto own = st->owner.lock()) {
            own->active_resolves.erase(st->resolve_id);
        }
        auto children = std::move(st->child_handles);
        st->child_handles.clear();
        st->on_item = nullptr;
        st->on_done = nullptr;
        for (auto& h : children) {
            h.cancel();
        }
    };

    auto try_finish = [](const std::shared_ptr<MergeState>& st) {
        if (st->finished || st->remaining > 0 || st->handle_state->cancelled.load()) {
            return;
        }
        st->finished = true;
        auto own = st->owner.lock();
        if (own) {
            own->active_resolves.erase(st->resolve_id);
        }
        auto done_cb = std::move(st->on_done);
        st->on_done = nullptr;
        st->on_item = nullptr;
        st->handle_state->on_cancel = nullptr;
        st->child_handles.clear();

        if (!own || !own->alive) {
            return;
        }
        if (st->got_any_item) {
            if (done_cb) done_cb(Result<void, AddressLookupFailed>::ok());
        } else {
            own->metrics.lookups_failed++;
            if (done_cb) {
                done_cb(Result<void, AddressLookupFailed>::err(
                    AddressLookupFailed{std::move(st->errors)}));
            }
        }
    };

    // Snapshot services so reentrant mutations or destruction during synchronous resolve are safe.
    auto services_snapshot = services_;

    // Pre-register in active_resolves BEFORE fan-out so ~AddressLookupServices() triggered
    // reentrantly inside a child resolve() finds and cancels this operation.
    if (own_state->alive) {
        own_state->active_resolves.emplace(
            state->resolve_id,
            ActiveResolve{ResolveHandle(state->handle_state), state});
    }

    // Reserve `remaining = 1` sentinel during fan-out so synchronous resolvers don't finalize early.
    state->remaining = 1;
    bool any_started = false;

    for (const auto& svc : services_snapshot) {
        if (!own_state->alive || state->handle_state->cancelled.load()) break;

        state->remaining++;
        ResolveHandle child;
        std::string prov(svc->provenance());
        auto completed_flag = std::make_shared<bool>(false);

        ResolveCallbacks cbs;
        cbs.on_item = [state, prov](AddressLookupItem item) {
            if (state->finished || state->handle_state->cancelled.load()) return;
            auto own = state->owner.lock();
            if (!own || !own->alive) return;
            state->got_any_item = true;
            const std::string key = item.provenance.empty() ? prov : item.provenance;
            own->metrics.service_results[key]++;
            auto item_cb = state->on_item;
            if (item_cb) item_cb(std::move(item));
        };
        cbs.on_error = [state, prov](AddressLookupError err) {
            if (state->finished || state->handle_state->cancelled.load()) return;
            auto own = state->owner.lock();
            if (!own || !own->alive) return;
            const std::string key = err.provenance.empty() ? prov : err.provenance;
            own->metrics.service_errors[key]++;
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
            if (state->finished || state->handle_state->cancelled.load() || !own_state->alive) {
                child.cancel();
            } else {
                state->child_handles.push_back(std::move(child));
            }
        }
        if (!own_state->alive || state->handle_state->cancelled.load()) {
            auto children = std::move(state->child_handles);
            state->child_handles.clear();
            for (auto& h : children) {
                h.cancel();
            }
            break;
        }
    }

    (void)any_started;
    state->remaining--;  // Release sentinel.
    try_finish(state);

    if (!own_state->alive || state->handle_state->cancelled.load()) {
        own_state->active_resolves.erase(state->resolve_id);
        auto children = std::move(state->child_handles);
        state->child_handles.clear();
        for (auto& h : children) {
            h.cancel();
        }
    } else if (state->finished) {
        own_state->active_resolves.erase(state->resolve_id);
    }

    return ResolveHandle(state->handle_state);
}

}  // namespace iroh::net
