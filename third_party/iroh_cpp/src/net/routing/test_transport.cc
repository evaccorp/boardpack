#include "iroh/net/routing/test_transport.hpp"

#include <algorithm>
#include <utility>

namespace iroh::net {

struct TestNetworkState {
    struct Channel {
        std::deque<TestPacket> queue;
        std::function<void(TestPacket)> on_packet;
    };

    size_t queue_capacity = kTestTransportQueueCapacity;
    std::map<base::EndpointId, Channel> channels;
};

namespace {

class TestAddressLookup final : public AddressLookup {
public:
    explicit TestAddressLookup(std::shared_ptr<TestNetworkState> state)
        : state_(std::move(state)) {}

    std::string_view provenance() const override { return "test discovery"; }

    void publish(const dns::EndpointData& /*data*/) override {}

    bool resolve(const base::EndpointId& endpoint_id,
                 ResolveCallbacks callbacks,
                 ResolveHandle* /*out_handle*/) override {
        if (state_->channels.find(endpoint_id) == state_->channels.end()) {
            return false;
        }
        dns::EndpointData data({base::TransportAddr::custom(to_test_custom_addr(endpoint_id))});
        AddressLookupItem item{
            dns::EndpointInfo::from_parts(endpoint_id, std::move(data)),
            "test discovery",
            std::nullopt,
        };
        if (callbacks.on_item) callbacks.on_item(std::move(item));
        if (callbacks.on_complete) callbacks.on_complete();
        return true;
    }

private:
    std::shared_ptr<TestNetworkState> state_;
};

}  // namespace

base::CustomAddr to_test_custom_addr(const base::EndpointId& id) {
    return base::CustomAddr::from_parts(kTestTransportId, id.as_bytes());
}

Result<base::EndpointId, Error> from_test_custom_addr(const base::CustomAddr& addr) {
    if (addr.id() != kTestTransportId) {
        return Err(Error{"unexpected transport id"});
    }
    auto pk = base::EndpointId::try_from(addr.data());
    if (pk.is_err()) {
        return Err(Error{pk.error().message});
    }
    return pk.value();
}

// --- TestTransport ---

TestTransport::TestTransport(base::EndpointId id, std::shared_ptr<TestNetworkState> state)
    : id_(id), state_(std::move(state)) {}

Result<void, Error> TestTransport::send(const base::CustomAddr& dst,
                                        std::span<const uint8_t> contents,
                                        std::optional<uint16_t> segment_size) {
    auto st = state_;
    if (!st) {
        return Err(Error{"Unknown endpoint"});
    }
    auto to_id_res = from_test_custom_addr(dst);
    if (to_id_res.is_err()) return Err(std::move(to_id_res).error());
    const base::EndpointId to_id = to_id_res.value();

    if (st->channels.find(to_id) == st->channels.end()) {
        return Err(Error{"Unknown endpoint"});
    }

    const base::CustomAddr from = to_test_custom_addr(id_);
    const size_t seg = (segment_size.has_value() && *segment_size > 0)
                           ? static_cast<size_t>(*segment_size)
                           : std::max<size_t>(1, contents.size());

    size_t offset = 0;
    do {
        // Re-lookup on every segment so reentrant remove_transport() in on_packet cannot
        // leave a dangling map iterator.
        auto it = st->channels.find(to_id);
        if (it == st->channels.end()) {
            return Err(Error{"Unknown endpoint"});
        }
        size_t len = std::min(seg, contents.size() - offset);
        TestPacket pkt{
            from,
            std::vector<uint8_t>(contents.begin() + static_cast<std::ptrdiff_t>(offset),
                                 contents.begin() + static_cast<std::ptrdiff_t>(offset + len)),
        };
        if (it->second.on_packet) {
            auto cb = it->second.on_packet;
            cb(std::move(pkt));
        } else if (it->second.queue.size() < st->queue_capacity) {
            it->second.queue.push_back(std::move(pkt));
        }
        offset += len;
    } while (offset < contents.size());

    return Result<void, Error>::ok();
}

std::optional<TestPacket> TestTransport::try_recv() {
    auto it = state_->channels.find(id_);
    if (it == state_->channels.end() || it->second.queue.empty()) {
        return std::nullopt;
    }
    auto pkt = std::move(it->second.queue.front());
    it->second.queue.pop_front();
    return pkt;
}

void TestTransport::set_on_packet(std::function<void(TestPacket)> cb) {
    auto it = state_->channels.find(id_);
    if (it != state_->channels.end()) {
        it->second.on_packet = std::move(cb);
    }
}

size_t TestTransport::queued_count() const {
    auto it = state_->channels.find(id_);
    if (it == state_->channels.end()) return 0;
    return it->second.queue.size();
}

// --- TestNetwork ---

TestNetwork::TestNetwork(size_t queue_capacity) : state_(std::make_shared<TestNetworkState>()) {
    state_->queue_capacity = queue_capacity;
}

std::shared_ptr<AddressLookup> TestNetwork::address_lookup() const {
    return std::make_shared<TestAddressLookup>(state_);
}

Result<std::shared_ptr<TestTransport>, Error> TestNetwork::create_transport(
    const base::EndpointId& id) {
    if (state_->channels.find(id) != state_->channels.end()) {
        return Err(Error{"endpoint ID already exists in network"});
    }
    state_->channels.emplace(id, TestNetworkState::Channel{});
    return std::shared_ptr<TestTransport>(new TestTransport(id, state_));
}

void TestNetwork::remove_transport(const base::EndpointId& id) {
    state_->channels.erase(id);
}

bool TestNetwork::contains(const base::EndpointId& id) const {
    return state_->channels.find(id) != state_->channels.end();
}

}  // namespace iroh::net
