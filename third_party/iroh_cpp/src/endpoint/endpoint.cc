#include "iroh/endpoint/endpoint.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <utility>

#include "iroh/net/discovery/defaults.hpp"
#include "iroh/net/discovery/pkarr_lookup.hpp"
#include "iroh/relay/protos/common.hpp"
#include "iroh/relay/protos/relay.hpp"
#include "src/endpoint/internal.hpp"

namespace iroh::endpoint {
namespace detail {

namespace {

constexpr size_t kRelayRecvBatchSize = 16;
constexpr size_t kRelayRecvBufBytes = relay::kMaxPacketSize;

relay::EcnCodepoint to_relay_ecn(quic::EcnCodepoint ecn) noexcept {
    switch (ecn) {
        case quic::EcnCodepoint::None:
            return relay::EcnCodepoint::None;
        case quic::EcnCodepoint::Ect1:
            return relay::EcnCodepoint::Ect1;
        case quic::EcnCodepoint::Ect0:
            return relay::EcnCodepoint::Ect0;
        case quic::EcnCodepoint::Ce:
            return relay::EcnCodepoint::Ce;
    }
    return relay::EcnCodepoint::None;
}

quic::EcnCodepoint to_quic_ecn(relay::EcnCodepoint ecn) noexcept {
    switch (ecn) {
        case relay::EcnCodepoint::None:
            return quic::EcnCodepoint::None;
        case relay::EcnCodepoint::Ect1:
            return quic::EcnCodepoint::Ect1;
        case relay::EcnCodepoint::Ect0:
            return quic::EcnCodepoint::Ect0;
        case relay::EcnCodepoint::Ce:
            return quic::EcnCodepoint::Ce;
    }
    return quic::EcnCodepoint::None;
}

struct InFlightAcceptGuard {
    std::weak_ptr<EndpointCore> core;
    bool active = true;

    explicit InFlightAcceptGuard(std::weak_ptr<EndpointCore> c) : core(std::move(c)) {
        if (auto locked = core.lock()) {
            locked->in_flight_accept_posts++;
        } else {
            active = false;
        }
    }
    InFlightAcceptGuard(const InFlightAcceptGuard&) = delete;
    InFlightAcceptGuard& operator=(const InFlightAcceptGuard&) = delete;
    InFlightAcceptGuard(InFlightAcceptGuard&&) = delete;
    InFlightAcceptGuard& operator=(InFlightAcceptGuard&&) = delete;

    void release() noexcept {
        if (!active) {
            return;
        }
        active = false;
        if (auto locked = core.lock(); locked && locked->in_flight_accept_posts > 0) {
            locked->in_flight_accept_posts--;
        }
    }

    ~InFlightAcceptGuard() { release(); }
};

}  // namespace

EndpointCore::~EndpointCore() {
    if (loop && quic_timer != io::kInvalidTimerId) {
        loop->cancel_timer(quic_timer);
        quic_timer = io::kInvalidTimerId;
    }
    for (auto& transport : custom_transports) {
        if (transport) {
            transport->set_on_packet(nullptr);
        }
    }
    for (auto& pub : owned_pkarr_publishers) {
        if (pub) {
            pub->stop();
        }
    }
    for (auto& [id, entry] : active_lookups) {
        entry.handle.cancel();
    }
    active_lookups.clear();
    if (net_report_client) {
        if (net_report_sub_id != 0) {
            net_report_client->unwatch_report(net_report_sub_id);
            net_report_sub_id = 0;
        }
        net_report_client->stop();
    }
    if (relay_transport) {
        if (home_relay_sub_id != 0) {
            relay_transport->home_relay_watch().unsubscribe(home_relay_sub_id);
            home_relay_sub_id = 0;
        }
        relay_transport->set_recv_waker(nullptr);
    }
    if (remote_map) {
        remote_map->shutdown();
    }
}

uint64_t EndpointCore::now_ns() const noexcept {
    if (!loop) {
        return 0;
    }
    const int64_t us = loop->now_monotonic_us();
    if (us <= 0) {
        return 0ULL;
    }
    const uint64_t u_us = static_cast<uint64_t>(us);
    constexpr uint64_t kMaxUsForNs = std::numeric_limits<uint64_t>::max() / 1'000ULL;
    if (u_us > kMaxUsForNs) {
        return std::numeric_limits<uint64_t>::max();
    }
    return u_us * 1'000ULL;
}

base::EndpointAddr EndpointCore::compute_addr() const {
    base::EndpointAddr out(local_id);
    if (!relay_disabled && relay_transport) {
        if (auto status = relay_transport->home_relay_status(); status.has_value()) {
            out.with_relay_url(status->url);
        }
    }
    for (const auto& transport : custom_transports) {
        if (transport) {
            out.with_custom_addr(transport->local_addr());
        }
    }
    return out;
}

std::optional<base::TransportAddr> EndpointCore::resolve_mapped_addr(
    const base::SocketAddr& addr) const {
    const auto classified = quic::MultipathMappedAddr::from_socket_addr(addr);
    if (classified.is_relay()) {
        if (auto key = relay_addr_map.lookup(classified.as_relay()); key.has_value()) {
            return base::TransportAddr::relay(key->relay_url);
        }
        return std::nullopt;
    }
    if (classified.is_custom()) {
        if (auto ca = custom_addr_map.lookup(classified.as_custom()); ca.has_value()) {
            return base::TransportAddr::custom(*ca);
        }
        return std::nullopt;
    }
    if (classified.is_ip()) {
        return base::TransportAddr::ip(classified.as_ip());
    }
    return std::nullopt;
}

std::optional<base::SocketAddr> EndpointCore::to_mapped_socket_addr(
    const base::EndpointId& peer_id,
    const base::TransportAddr& transport_addr) {
    if (transport_addr.is_relay()) {
        if (relay_disabled) {
            return std::nullopt;
        }
        const auto mapped = relay_addr_map.get(RelayPeerKey{transport_addr.as_relay(), peer_id});
        return mapped.private_socket_addr();
    }
    if (transport_addr.is_custom()) {
        if (!find_custom_transport_for(transport_addr.as_custom())) {
            return std::nullopt;
        }
        const auto mapped = custom_addr_map.get(transport_addr.as_custom());
        return mapped.private_socket_addr();
    }
    return std::nullopt;
}

bool EndpointCore::is_usable_transport_addr(const base::TransportAddr& addr) const {
    if (addr.is_relay()) {
        return !relay_disabled;
    }
    if (addr.is_custom()) {
        return find_custom_transport_for(addr.as_custom()) != nullptr;
    }
    return false;
}

std::shared_ptr<net::TestTransport> EndpointCore::find_custom_transport_for(
    const base::CustomAddr& dst) const {
    for (const auto& transport : custom_transports) {
        if (transport && transport->is_valid_send_addr(dst)) {
            return transport;
        }
    }
    return nullptr;
}

void EndpointCore::pin_connection_relay_key(ConnectionShared& cs, const RelayPeerKey& key) {
    if (cs.pinned_relay_keys.find(key) != cs.pinned_relay_keys.end()) {
        return;
    }
    if (relay_addr_map.pin_key(key)) {
        cs.pinned_relay_keys.insert(key);
    }
}

void EndpointCore::pin_connection_custom_key(ConnectionShared& cs, const base::CustomAddr& key) {
    if (cs.pinned_custom_keys.find(key) != cs.pinned_custom_keys.end()) {
        return;
    }
    if (custom_addr_map.pin_key(key)) {
        cs.pinned_custom_keys.insert(key);
    }
}

void EndpointCore::unpin_connection_keys(ConnectionShared& cs) {
    for (const auto& key : cs.pinned_relay_keys) {
        relay_addr_map.unpin_key(key);
    }
    cs.pinned_relay_keys.clear();
    for (const auto& key : cs.pinned_custom_keys) {
        custom_addr_map.unpin_key(key);
    }
    cs.pinned_custom_keys.clear();
}

void EndpointCore::pump_tx() {
    if (!quic_endpoint || tx_pumping) {
        return;
    }
    tx_pumping = true;
    auto packets = quic_endpoint->poll_transmit(now_ns());
    tx_pumping = false;

    for (const auto& pkt : packets) {
        if (pkt.bytes.empty()) {
            continue;
        }
        const auto classified = quic::MultipathMappedAddr::from_socket_addr(pkt.remote_mapped_addr);
        if (classified.is_relay()) {
            if (relay_disabled || !relay_transport) {
                continue;
            }
            auto key = relay_addr_map.lookup(classified.as_relay());
            if (!key.has_value()) {
                continue;
            }
            auto dg = relay::Datagrams(
                to_relay_ecn(pkt.ecn), std::nullopt,
                std::vector<uint8_t>(pkt.bytes.begin(), pkt.bytes.end()));
            if (relay_transport->send(key->relay_url, key->peer_id, std::move(dg))) {
                metrics.send_datagrams++;
                metrics.send_bytes += pkt.bytes.size();
            }
        } else if (classified.is_custom()) {
            auto dst = custom_addr_map.lookup(classified.as_custom());
            if (!dst.has_value()) {
                continue;
            }
            if (auto transport = find_custom_transport_for(*dst)) {
                auto send_res = transport->send(*dst, pkt.bytes);
                if (send_res.is_ok()) {
                    metrics.send_datagrams++;
                    metrics.send_bytes += pkt.bytes.size();
                    metrics.send_custom_datagrams++;
                }
            }
        }
    }
}

void EndpointCore::reap_closed() {
    if (quic_endpoint) {
        quic_endpoint->reap_closed_connections();
        // Clean up our strong map entries for already-reaped closed connections.
        for (auto it = connections.begin(); it != connections.end();) {
            if (!it->second) {
                it = connections.erase(it);
                continue;
            }
            if (it->second->closed && !quic_endpoint->find_connection(it->first)) {
                unpin_connection_keys(*it->second);
                it = connections.erase(it);
            } else {
                ++it;
            }
        }
        // Prune already-reaped closed Incoming entries from pending_incoming.
        for (auto it = pending_incoming.begin(); it != pending_incoming.end();) {
            const auto& cs = *it;
            if (!cs || (cs->closed && !quic_endpoint->find_connection(cs->stable_id))) {
                it = pending_incoming.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (remote_map) {
        remote_map->cleanup();
    }
}

void EndpointCore::reschedule_quic_timer() {
    if (!loop || !quic_endpoint) {
        return;
    }
    reap_closed();
    if (quic_timer != io::kInvalidTimerId) {
        loop->cancel_timer(quic_timer);
        quic_timer = io::kInvalidTimerId;
    }
    if (closed) {
        return;
    }
    const uint64_t next_ns = quic_endpoint->next_expiry_ns();
    if (next_ns == std::numeric_limits<uint64_t>::max()) {
        return;
    }
    const uint64_t cur_ns = now_ns();
    // Round up to next whole millisecond clamped to [1, INT64_MAX] without overflow.
    int64_t delay_ms = 1;
    if (next_ns > cur_ns) {
        const uint64_t delta_ns = next_ns - cur_ns;
        const uint64_t ceil_ms =
            (delta_ns / 1'000'000ULL) + ((delta_ns % 1'000'000ULL) != 0 ? 1ULL : 0ULL);
        constexpr uint64_t kMaxDelayMs =
            static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
        delay_ms = static_cast<int64_t>(
            std::min<uint64_t>(std::max<uint64_t>(ceil_ms, 1ULL), kMaxDelayMs));
    }

    std::weak_ptr<EndpointCore> weak_self = shared_from_this();
    quic_timer = loop->schedule_after(delay_ms, [weak_self]() {
        auto self = weak_self.lock();
        if (!self) {
            return;
        }
        self->quic_timer = io::kInvalidTimerId;
        if (self->closed || !self->quic_endpoint) {
            return;
        }
        self->quic_endpoint->handle_expiry(self->now_ns());
        self->pump_tx();
        self->reap_closed();
        self->reschedule_quic_timer();
    });
}

void EndpointCore::schedule_drain_relay_recv() {
    if (closed || !loop || relay_drain_scheduled) {
        return;
    }
    relay_drain_scheduled = true;
    std::weak_ptr<EndpointCore> weak_self = shared_from_this();
    loop->post([weak_self]() {
        if (auto self = weak_self.lock()) {
            self->relay_drain_scheduled = false;
            self->drain_relay_recv();
        }
    });
}

void EndpointCore::drain_relay_recv() {
    auto self = shared_from_this();
    if (closed || !relay_transport || !quic_endpoint) {
        return;
    }
    if (relay_rx_storage.size() < kRelayRecvBatchSize) {
        relay_rx_storage.resize(kRelayRecvBatchSize);
        for (auto& buf : relay_rx_storage) {
            buf.resize(kRelayRecvBufBytes);
        }
    }

    std::array<std::span<uint8_t>, kRelayRecvBatchSize> bufs{};
    for (size_t i = 0; i < kRelayRecvBatchSize; ++i) {
        bufs[i] = std::span<uint8_t>(relay_rx_storage[i]);
    }
    std::array<net::relay_transport::RelayRecvMeta, kRelayRecvBatchSize> metas{};
    std::array<net::relay_transport::RelayRecvInfo, kRelayRecvBatchSize> infos{};

    bool processed_any = false;
    for (;;) {
        if (closed) {
            break;
        }
        const auto res = relay_transport->poll_recv(bufs, metas, infos);
        if (!res.is_ready() || res.count == 0) {
            break;
        }
        processed_any = true;
        const uint64_t ts_ns = now_ns();
        for (size_t i = 0; i < res.count; ++i) {
            if (closed) {
                return;
            }
            const size_t total_len = metas[i].len;
            if (total_len == 0) {
                continue;
            }
            const size_t stride =
                (metas[i].stride > 0 && metas[i].stride <= total_len) ? metas[i].stride : total_len;
            const auto& info = infos[i];
            const RelayPeerKey relay_key{info.relay_url, info.remote_endpoint};
            const quic::EcnCodepoint ecn = to_quic_ecn(metas[i].ecn);

            size_t offset = 0;
            while (offset < total_len) {
                if (closed) {
                    return;
                }
                const size_t seg_len = std::min(stride, total_len - offset);
                const auto seg = std::span<const uint8_t>(relay_rx_storage[i].data() + offset,
                                                          seg_len);
                metrics.recv_datagrams++;
                metrics.recv_bytes += seg_len;

                const bool had_mapping = relay_addr_map.contains_key(relay_key);
                if (!had_mapping) {
                    // Reject syntactically invalid / tiny garbage packets from unmapped peers
                    // before allocating entries in relay_addr_map or RemoteMap (EP-3).
                    // RFC 9000 §17.2/17.3: QUIC Fixed Bit (0x40) must be set, short headers are
                    // at least 21 bytes (1B flags + 16B CID + 1B pn + 16B tag), and QUIC v1
                    // Initial packets must be >= 1200 bytes (RFC 9000 §14.1).
                    if (seg_len < 21 || (seg[0] & 0x40U) == 0 ||
                        ((seg[0] & 0xF0U) == 0xC0U && seg_len < 1200)) {
                        offset += seg_len;
                        continue;
                    }
                }

                const auto mapped = relay_addr_map.get(relay_key);
                const auto mapped_sa = mapped.private_socket_addr();

                last_incoming_local_addr = LocalTransportAddr::relay(info.relay_url);
                last_incoming_remote_addr = base::TransportAddr::relay(info.relay_url);
                last_incoming_peer_id = info.remote_endpoint;
                last_incoming_relay_key = relay_key;
                last_incoming_custom_key.reset();
                last_incoming_validated = false;
                const auto pkt_res = quic_endpoint->handle_packet(mapped_sa, seg, ts_ns, ecn);
                last_incoming_peer_id.reset();
                last_incoming_relay_key.reset();
                last_incoming_custom_key.reset();
                if (closed) {
                    return;
                }

                switch (pkt_res.outcome) {
                    case quic::PacketHandleOutcome::Dropped:
                        if (!had_mapping && !relay_addr_map.is_pinned(relay_key)) {
                            relay_addr_map.remove_by_key(relay_key);
                        }
                        break;
                    case quic::PacketHandleOutcome::StatelessClose:
                        pump_tx();
                        if (!closed && !had_mapping && !relay_addr_map.is_pinned(relay_key)) {
                            relay_addr_map.remove_by_key(relay_key);
                        }
                        break;
                    case quic::PacketHandleOutcome::StatelessRetry:
                        pump_tx();
                        // Retain mapping: compute_retry_mac hashes mapped_sa.
                        break;
                    case quic::PacketHandleOutcome::MatchedAuthenticated:
                        if (pkt_res.conn_id.has_value()) {
                            if (auto cit = connections.find(*pkt_res.conn_id);
                                cit != connections.end() && cit->second) {
                                pin_connection_relay_key(*cit->second, relay_key);
                            }
                        }
                        pump_tx();
                        if (!closed && !had_mapping && !relay_addr_map.is_pinned(relay_key)) {
                            relay_addr_map.remove_by_key(relay_key);
                        }
                        break;
                    case quic::PacketHandleOutcome::AcceptedNewConnection:
                        // on_incoming_quic_connection pins if accepted.
                        pump_tx();
                        if (!closed && !had_mapping && !relay_addr_map.is_pinned(relay_key)) {
                            relay_addr_map.remove_by_key(relay_key);
                        }
                        break;
                }
                if (closed) {
                    return;
                }

                offset += seg_len;
            }
        }
        if (closed) {
            return;
        }
        pump_tx();
    }

    if (processed_any && !closed) {
        reschedule_quic_timer();
    }
}

void EndpointCore::handle_test_transport_packet(
    const std::shared_ptr<net::TestTransport>& transport,
    net::TestPacket pkt) {
    auto self = shared_from_this();
    if (closed || !quic_endpoint || pkt.data.empty()) {
        return;
    }
    const bool had_mapping = custom_addr_map.contains_key(pkt.from);
    if (!had_mapping) {
        if (pkt.data.size() < 21 || (pkt.data[0] & 0x40U) == 0 ||
            ((pkt.data[0] & 0xF0U) == 0xC0U && pkt.data.size() < 1200)) {
            return;
        }
    }
    const auto mapped = custom_addr_map.get(pkt.from);
    const auto mapped_sa = mapped.private_socket_addr();

    metrics.recv_datagrams++;
    metrics.recv_bytes += pkt.data.size();
    metrics.recv_custom_datagrams++;

    last_incoming_local_addr = LocalTransportAddr::custom(transport->local_addr());
    last_incoming_remote_addr = base::TransportAddr::custom(pkt.from);
    if (auto peer_res = net::from_test_custom_addr(pkt.from); peer_res.is_ok()) {
        last_incoming_peer_id = peer_res.value();
    } else {
        last_incoming_peer_id.reset();
    }
    last_incoming_relay_key.reset();
    last_incoming_custom_key = pkt.from;
    last_incoming_validated = false;
    const auto pkt_res = quic_endpoint->handle_packet(mapped_sa, pkt.data, now_ns());
    last_incoming_peer_id.reset();
    last_incoming_relay_key.reset();
    last_incoming_custom_key.reset();
    if (closed) {
        return;
    }

    switch (pkt_res.outcome) {
        case quic::PacketHandleOutcome::Dropped:
            if (!had_mapping && !custom_addr_map.is_pinned(pkt.from)) {
                custom_addr_map.remove_by_key(pkt.from);
            }
            break;
        case quic::PacketHandleOutcome::StatelessClose:
            pump_tx();
            if (!closed && !had_mapping && !custom_addr_map.is_pinned(pkt.from)) {
                custom_addr_map.remove_by_key(pkt.from);
            }
            break;
        case quic::PacketHandleOutcome::StatelessRetry:
            pump_tx();
            // Retain mapping: compute_retry_mac hashes mapped_sa.
            break;
        case quic::PacketHandleOutcome::MatchedAuthenticated:
            if (pkt_res.conn_id.has_value()) {
                if (auto cit = connections.find(*pkt_res.conn_id);
                    cit != connections.end() && cit->second) {
                    pin_connection_custom_key(*cit->second, pkt.from);
                }
            }
            pump_tx();
            if (!closed && !had_mapping && !custom_addr_map.is_pinned(pkt.from)) {
                custom_addr_map.remove_by_key(pkt.from);
            }
            break;
        case quic::PacketHandleOutcome::AcceptedNewConnection:
            pump_tx();
            if (!closed && !had_mapping && !custom_addr_map.is_pinned(pkt.from)) {
                custom_addr_map.remove_by_key(pkt.from);
            }
            break;
    }
    if (closed) {
        return;
    }
    reschedule_quic_timer();
}

void EndpointCore::on_incoming_quic_connection(quic::QuicConnection* qc) {
    if (!qc || closed) {
        return;
    }

    if (accept_waiters.empty()) {
        // Prune closed/reaped entries before enforcing kMaxPendingIncoming cap.
        for (auto it = pending_incoming.begin(); it != pending_incoming.end();) {
            if (!*it || (*it)->closed) {
                it = pending_incoming.erase(it);
            } else {
                ++it;
            }
        }
        if (pending_incoming.size() >= kMaxPendingIncoming) {
            qc->set_on_closed(nullptr);
            qc->close(0, "pending incoming queue full");
            return;
        }
    }

    auto shared = std::make_shared<ConnectionShared>();
    shared->core = shared_from_this();
    shared->stable_id = qc->stable_id();
    shared->is_server = true;
    shared->local_addr = last_incoming_local_addr;
    shared->remote_addr = last_incoming_remote_addr;
    shared->transport_claimed_peer_id = last_incoming_peer_id;
    shared->remote_addr_validated = last_incoming_validated;
    if (quic_endpoint) {
        shared->init_write_queue_limits(quic_endpoint->config());
    }
    shared->refresh_cached_info(qc);
    shared->attach_quic_callbacks(qc);

    connections[qc->stable_id()] = shared;
    if (last_incoming_relay_key.has_value()) {
        pin_connection_relay_key(*shared, *last_incoming_relay_key);
    } else if (last_incoming_custom_key.has_value()) {
        pin_connection_custom_key(*shared, *last_incoming_custom_key);
    }
    metrics.connections_accepted++;

    if (!accept_waiters.empty()) {
        Incoming incoming(shared);
        auto cb = std::move(accept_waiters.front());
        accept_waiters.pop_front();
        if (loop) {
            auto guard = std::make_shared<InFlightAcceptGuard>(weak_from_this());
            loop->post([cb = std::move(cb), inc = std::move(incoming),
                        guard = std::move(guard)]() mutable {
                guard->release();
                if (cb) {
                    cb(std::move(inc));
                }
            });
        } else if (cb) {
            cb(std::move(incoming));
        }
    } else {
        pending_incoming.push_back(std::move(shared));
    }
}

void EndpointCore::on_home_relay_status_changed(
    const std::optional<net::relay_transport::RelayStatus>& status) {
    auto self = shared_from_this();
    if (closed) {
        return;
    }

    if (status.has_value() && status->is_connected()) {
        was_ever_online = true;
        auto waiters = std::move(online_waiters);
        online_waiters.clear();
        for (auto& fn : waiters) {
            if (fn) {
                fn();
            }
        }
    }

    // Snapshot home relay status watchers.
    std::vector<std::pair<uint64_t,
                          std::function<void(const std::optional<net::relay_transport::RelayStatus>&)>>>
        snapshot;
    snapshot.reserve(home_relay_watchers.size());
    for (const auto& [id, fn] : home_relay_watchers) {
        if (fn) {
            snapshot.emplace_back(id, fn);
        }
    }
    for (auto& [id, fn] : snapshot) {
        if (closed || home_relay_watchers.find(id) == home_relay_watchers.end()) {
            continue;
        }
        fn(status);
    }

    maybe_publish_addr();
}

void EndpointCore::on_net_report_updated(const net::net_report::Report& report) {
    auto self = shared_from_this();
    if (closed) {
        return;
    }
    last_net_report = report;

    if (!relay_disabled && relay_transport) {
        if (report.preferred_relay.has_value() && relay_map.contains(*report.preferred_relay)) {
            relay_transport->set_home_relay(*report.preferred_relay);
        } else {
            relay_transport->set_home_relay(std::nullopt);
        }
    }

    std::vector<std::pair<uint64_t, std::function<void(const net::net_report::Report&)>>> snapshot;
    snapshot.reserve(net_report_watchers.size());
    for (const auto& [id, fn] : net_report_watchers) {
        if (fn) {
            snapshot.emplace_back(id, fn);
        }
    }
    for (auto& [id, fn] : snapshot) {
        if (closed || net_report_watchers.find(id) == net_report_watchers.end()) {
            continue;
        }
        fn(report);
    }
}

void EndpointCore::maybe_publish_addr() {
    auto self = shared_from_this();
    if (closed) {
        return;
    }
    const base::EndpointAddr cur = compute_addr();
    if (last_published_addr.has_value() && *last_published_addr == cur) {
        return;
    }
    last_published_addr = cur;

    // Publish to AddressLookup services (e.g., PkarrPublisher).
    if (!address_lookup.empty()) {
        dns::EndpointData data(
            std::vector<base::TransportAddr>(cur.addrs.begin(), cur.addrs.end()));
        data.set_user_data(user_data);
        address_lookup.publish(data);
    }

    // Notify addr watchers safely.
    std::vector<std::pair<uint64_t, std::function<void(const base::EndpointAddr&)>>> snapshot;
    snapshot.reserve(addr_watchers.size());
    for (const auto& [id, fn] : addr_watchers) {
        if (fn) {
            snapshot.emplace_back(id, fn);
        }
    }
    for (auto& [id, fn] : snapshot) {
        if (closed || addr_watchers.find(id) == addr_watchers.end()) {
            continue;
        }
        fn(cur);
    }
}

void EndpointCore::start_quic_connect(
    const base::EndpointAddr& resolved_addr,
    std::vector<std::vector<uint8_t>> all_alpns,
    bool allow_0rtt,
    std::optional<quic::QuicTransportConfig> transport_config_override,
    std::function<void(Result<Connection, ConnectError>)> cb) {
    auto fail_async = [this](std::function<void(Result<Connection, ConnectError>)> fn,
                             ConnectError err) {
        if (!fn) {
            return;
        }
        if (loop) {
            loop->post([fn = std::move(fn), err = std::move(err)]() mutable {
                fn(Result<Connection, ConnectError>::err(std::move(err)));
            });
        } else {
            fn(Result<Connection, ConnectError>::err(std::move(err)));
        }
    };

    if (closed || !quic_endpoint) {
        fail_async(std::move(cb), ConnectError{
                                      ConnectErrorKind::EndpointClosed,
                                      "Endpoint is closed",
                                      std::nullopt,
                                  });
        return;
    }

    // Build path candidates from usable TransportAddrs and select the best via BiasedRttPathSelector.
    std::vector<net::PathCandidate> candidates;
    for (const auto& taddr : resolved_addr.addrs) {
        if (!is_usable_transport_addr(taddr)) {
            continue;
        }
        net::FourTuple ft = net::FourTuple::from_remote(taddr);
        std::optional<int64_t> rtt_us;
        if (taddr.is_relay()) {
            if (last_net_report.has_value()) {
                rtt_us = last_net_report->relay_latency.get(taddr.as_relay());
            }
            if (!rtt_us.has_value()) {
                rtt_us = 50'000;
            }
        } else if (taddr.is_custom()) {
            if (auto tr = find_custom_transport_for(taddr.as_custom())) {
                ft.local = base::TransportAddr::custom(tr->local_addr());
            }
            rtt_us = 1'000;
        }
        candidates.push_back(net::PathCandidate{std::move(ft), rtt_us});
    }

    if (candidates.empty()) {
        fail_async(std::move(cb),
                   ConnectError{
                       ConnectErrorKind::NoAddresses,
                       "No usable transport addresses available for remote endpoint",
                       std::nullopt,
                   });
        return;
    }

    const auto selected = path_selector.select(std::nullopt, candidates);
    const base::TransportAddr chosen_addr =
        selected.has_value() ? selected->remote : candidates.front().path.remote;

    bool had_mapping = false;
    std::optional<RelayPeerKey> chosen_relay_key;
    std::optional<base::CustomAddr> chosen_custom_key;
    if (chosen_addr.is_relay()) {
        chosen_relay_key = RelayPeerKey{chosen_addr.as_relay(), resolved_addr.id};
        had_mapping = relay_addr_map.contains_key(*chosen_relay_key);
    } else if (chosen_addr.is_custom()) {
        chosen_custom_key = chosen_addr.as_custom();
        had_mapping = custom_addr_map.contains_key(*chosen_custom_key);
    }

    const auto mapped_sa = to_mapped_socket_addr(resolved_addr.id, chosen_addr);
    if (!mapped_sa.has_value()) {
        fail_async(std::move(cb), ConnectError{
                                      ConnectErrorKind::NoAddresses,
                                      "Failed to map selected transport address",
                                      std::nullopt,
                                  });
        return;
    }

    const quic::QuicTransportConfig eff_cfg =
        transport_config_override.has_value() ? *transport_config_override
                                              : quic_endpoint->config();

    auto conn_res = quic_endpoint->connect(
        resolved_addr.id, *mapped_sa, all_alpns, now_ns(), allow_0rtt,
        std::move(transport_config_override));
    if (conn_res.is_err()) {
        if (chosen_relay_key.has_value() && !had_mapping &&
            !relay_addr_map.is_pinned(*chosen_relay_key)) {
            relay_addr_map.remove_by_key(*chosen_relay_key);
        } else if (chosen_custom_key.has_value() && !had_mapping &&
                   !custom_addr_map.is_pinned(*chosen_custom_key)) {
            custom_addr_map.remove_by_key(*chosen_custom_key);
        }
        if (remote_map) {
            remote_map->abandoned_path(resolved_addr.id, chosen_addr);
        }
        fail_async(std::move(cb), ConnectError{
                                      ConnectErrorKind::QuicError,
                                      conn_res.error().message,
                                      std::nullopt,
                                  });
        return;
    }

    quic::QuicConnection* qc = conn_res.value();
    auto shared = std::make_shared<ConnectionShared>();
    shared->core = shared_from_this();
    shared->stable_id = qc->stable_id();
    shared->is_server = false;
    shared->remote_id = resolved_addr.id;
    shared->remote_addr = chosen_addr;
    if (chosen_addr.is_relay()) {
        shared->local_addr = LocalTransportAddr::relay(chosen_addr.as_relay());
    } else if (chosen_addr.is_custom()) {
        if (auto tr = find_custom_transport_for(chosen_addr.as_custom())) {
            shared->local_addr = LocalTransportAddr::custom(tr->local_addr());
        }
    }
    shared->init_write_queue_limits(eff_cfg);
    shared->refresh_cached_info(qc);
    shared->attach_quic_callbacks(qc);
    if (cb) {
        shared->handshake_waiters.push_back(std::move(cb));
    }

    connections[qc->stable_id()] = shared;
    if (chosen_relay_key.has_value()) {
        pin_connection_relay_key(*shared, *chosen_relay_key);
    } else if (chosen_custom_key.has_value()) {
        pin_connection_custom_key(*shared, *chosen_custom_key);
    }
    metrics.connections_opened++;

    pump_tx();
    reschedule_quic_timer();
}

void EndpointCore::start_close(std::function<void()> on_done) {
    // Pin EndpointCore across synchronous close callbacks so dropping the last Endpoint handle
    // inside a user callback cannot destroy `this` mid-shutdown (EP-2).
    auto self_pin = shared_from_this();
    if (close_completed) {
        if (on_done) {
            if (loop) {
                loop->post(std::move(on_done));
            } else {
                on_done();
            }
        }
        return;
    }

    if (on_done) {
        close_waiters.push_back(std::move(on_done));
    }

    if (closed) {
        // Close already in progress; waiter queued.
        return;
    }
    closed = true;

    // 1. Fail all pending accept() waiters with std::nullopt.
    pending_incoming.clear();
    {
        auto waiters = std::move(accept_waiters);
        accept_waiters.clear();
        for (auto& fn : waiters) {
            if (fn) {
                if (loop) {
                    loop->post([fn = std::move(fn)]() mutable { fn(std::nullopt); });
                } else {
                    fn(std::nullopt);
                }
            }
        }
    }

    // 2. Cancel pending address lookups and notify waiting connect() callers with EndpointClosed.
    {
        auto lookups = std::move(active_lookups);
        active_lookups.clear();
        for (auto& [id, entry] : lookups) {
            entry.handle.cancel();
            if (entry.on_endpoint_closed) {
                auto fn = std::move(entry.on_endpoint_closed);
                fn();
            }
        }
    }

    // 3. Close any remaining active QUIC connections and flush APPLICATION_CLOSE packets!
    {
        std::vector<std::shared_ptr<ConnectionShared>> conns_snapshot;
        conns_snapshot.reserve(connections.size());
        for (const auto& [cid, cs] : connections) {
            if (cs && !cs->closed) {
                conns_snapshot.push_back(cs);
            }
        }
        for (auto& cs : conns_snapshot) {
            Connection(cs).close(0, "");
        }
    }
    if (quic_endpoint) {
        quic_endpoint->close_all(0, "");
        pump_tx();
    }

    // 4. Stop timers, NetReport, PkarrPublishers, RemoteMap, and detach TestTransport callbacks.
    if (loop && quic_timer != io::kInvalidTimerId) {
        loop->cancel_timer(quic_timer);
        quic_timer = io::kInvalidTimerId;
    }
    for (auto& transport : custom_transports) {
        if (transport) {
            transport->set_on_packet(nullptr);
        }
    }
    for (auto& pub : owned_pkarr_publishers) {
        if (pub) {
            pub->stop();
        }
    }
    if (net_report_client) {
        if (net_report_sub_id != 0) {
            net_report_client->unwatch_report(net_report_sub_id);
            net_report_sub_id = 0;
        }
        net_report_client->stop();
    }
    if (remote_map) {
        remote_map->shutdown();
    }
    addr_watchers.clear();
    net_report_watchers.clear();
    home_relay_watchers.clear();
    // Note: intentionally do NOT wake online_waiters (test_endpoint_online_close requires
    // online() to stay pending if closed before ever coming online).
    online_waiters.clear();

    // 5. Defer RelayTransport::close() by one EventLoop post turn so already-enqueued
    //    APPLICATION_CLOSE frames flush cleanly over the WebSocket before teardown!
    auto finish_all = [self = shared_from_this()]() {
        self->close_completed = true;
        auto waiters = std::move(self->close_waiters);
        self->close_waiters.clear();
        for (auto& fn : waiters) {
            if (fn) {
                fn();
            }
        }
    };

    if (relay_transport) {
        if (home_relay_sub_id != 0) {
            relay_transport->home_relay_watch().unsubscribe(home_relay_sub_id);
            home_relay_sub_id = 0;
        }
        relay_transport->set_recv_waker(nullptr);
        if (loop) {
            loop->post([self = shared_from_this(), finish_all]() mutable {
                if (self->loop) {
                    self->loop->post([self, finish_all = std::move(finish_all)]() mutable {
                        if (self->relay_transport) {
                            self->relay_transport->close(std::move(finish_all));
                        } else {
                            finish_all();
                        }
                    });
                } else if (self->relay_transport) {
                    self->relay_transport->close(std::move(finish_all));
                } else {
                    finish_all();
                }
            });
        } else {
            relay_transport->close(std::move(finish_all));
        }
    } else {
        if (loop) {
            loop->post(std::move(finish_all));
        } else {
            finish_all();
        }
    }
}

}  // namespace detail

// --- EndpointBuilder ---

EndpointBuilder::EndpointBuilder(Preset preset) : preset_(preset) {}

EndpointBuilder& EndpointBuilder::secret_key(base::SecretKey key) {
    secret_key_ = std::move(key);
    return *this;
}

EndpointBuilder& EndpointBuilder::alpns(std::vector<std::vector<uint8_t>> alpns) {
    alpns_ = std::move(alpns);
    return *this;
}

EndpointBuilder& EndpointBuilder::relay_mode(RelayMode mode) {
    relay_mode_ = std::move(mode);
    return *this;
}

EndpointBuilder& EndpointBuilder::min_relay_protocol_version(relay::ProtocolVersion version) {
    min_relay_protocol_version_ = version;
    return *this;
}

EndpointBuilder& EndpointBuilder::address_lookup(std::shared_ptr<net::AddressLookup> service) {
    if (service) {
        address_lookups_.push_back(std::move(service));
    }
    return *this;
}

EndpointBuilder& EndpointBuilder::addr_filter(dns::AddrFilter filter) {
    addr_filter_ = std::move(filter);
    return *this;
}

EndpointBuilder& EndpointBuilder::user_data_for_address_lookup(
    std::optional<dns::UserData> user_data) {
    user_data_ = std::move(user_data);
    return *this;
}

EndpointBuilder& EndpointBuilder::transport_config(quic::QuicTransportConfig config) {
    transport_config_ = std::move(config);
    return *this;
}

EndpointBuilder& EndpointBuilder::path_selector(net::BiasedRttPathSelector selector) {
    path_selector_ = std::move(selector);
    return *this;
}

EndpointBuilder& EndpointBuilder::hooks(std::shared_ptr<EndpointHooks> hook) {
    if (hook) {
        hooks_.push_back(std::move(hook));
    }
    return *this;
}

EndpointBuilder& EndpointBuilder::hooks(EndpointHookCallbacks callbacks) {
    hooks_.push_back(make_endpoint_hooks(std::move(callbacks)));
    return *this;
}

EndpointBuilder& EndpointBuilder::net_report_config(net::net_report::NetReportConfig config) {
    net_report_config_ = config;
    return *this;
}

EndpointBuilder& EndpointBuilder::add_custom_transport(
    std::shared_ptr<net::TestTransport> transport) {
    if (transport) {
        custom_transports_.push_back(std::move(transport));
    }
    return *this;
}

EndpointBuilder& EndpointBuilder::use_query_token(bool enable) {
    use_query_token_ = enable;
    return *this;
}

EndpointBuilder& EndpointBuilder::insecure_skip_verify(bool enable) {
    insecure_skip_verify_ = enable;
    return *this;
}

EndpointBuilder& EndpointBuilder::incoming_filter(quic::IncomingFilter filter) {
    incoming_filter_ = std::move(filter);
    return *this;
}

Result<Endpoint, Error> EndpointBuilder::bind(io::EventLoop& loop,
                                              io::HttpClient& http_client,
                                              io::WebSocketClient& ws_client) {
    auto cfg_valid = transport_config_.validate();
    if (cfg_valid.is_err()) {
        return Result<Endpoint, Error>::err(cfg_valid.error());
    }

    auto core = std::make_shared<detail::EndpointCore>();
    core->loop = &loop;
    core->http_client = &http_client;
    core->ws_client = &ws_client;
    core->secret_key = secret_key_.has_value() ? *secret_key_ : base::SecretKey::generate();
    core->local_id = core->secret_key.public_key();
    core->user_data = user_data_;
    core->path_selector = path_selector_;
    core->hooks = hooks_;
    core->user_incoming_filter = incoming_filter_;
    core->custom_transports = custom_transports_;

    // Resolve RelayMode from explicit override or Preset.
    RelayMode effective_relay_mode = RelayMode::disabled();
    if (relay_mode_.has_value()) {
        effective_relay_mode = *relay_mode_;
    } else if (preset_ == Preset::N0) {
        effective_relay_mode = default_relay_mode();
    } else {
        effective_relay_mode = RelayMode::disabled();
    }
    core->relay_disabled = effective_relay_mode.is_disabled();
    core->relay_map = effective_relay_mode.relay_map();

    // Wire AddressLookupServices (preset Pkarr + user-provided services).
    if (addr_filter_.has_value()) {
        core->address_lookup.set_addr_filter(*addr_filter_);
    }
    if (preset_ == Preset::N0 || preset_ == Preset::N0DisableRelay) {
        net::PkarrPublisherOptions pub_opts;
        net::PkarrResolverOptions res_opts;
        if (effective_relay_mode.kind() == RelayModeKind::Staging) {
            pub_opts = net::PkarrPublisherOptions::n0_staging();
            res_opts = net::PkarrResolverOptions::n0_staging();
        } else if (effective_relay_mode.kind() == RelayModeKind::Default) {
            pub_opts = net::PkarrPublisherOptions::n0_prod();
            res_opts = net::PkarrResolverOptions::n0_prod();
        } else {
            pub_opts = net::PkarrPublisherOptions::n0_dns();
            res_opts = net::PkarrResolverOptions::n0_dns();
        }
        if (preset_ == Preset::N0DisableRelay) {
            pub_opts.addr_filter = dns::AddrFilter::unfiltered();
        }
        auto publisher = std::make_shared<net::PkarrPublisher>(
            core->secret_key, &http_client, &loop, std::move(pub_opts));
        core->owned_pkarr_publishers.push_back(publisher);
        core->address_lookup.add(std::move(publisher));

        auto resolver = std::make_shared<net::PkarrResolver>(&http_client, std::move(res_opts));
        core->address_lookup.add(std::move(resolver));
    }
    for (const auto& svc : address_lookups_) {
        core->address_lookup.add(svc);
    }

    // Create QuicEndpoint.
    core->has_server_alpns = !alpns_.empty();
    auto quic_res = quic::QuicEndpoint::create(core->secret_key, alpns_, transport_config_);
    if (quic_res.is_err()) {
        return Result<Endpoint, Error>::err(quic_res.error());
    }
    core->quic_endpoint = std::move(quic_res.value());

    std::weak_ptr<detail::EndpointCore> weak_core = core;
    core->quic_endpoint->set_incoming_filter(
        [weak_core](const quic::IncomingInitialInfo& info) -> quic::IncomingAction {
            auto c = weak_core.lock();
            if (!c || c->closed) {
                return quic::IncomingAction::Ignore;
            }
            c->last_incoming_validated = info.remote_addr_validated;
            if (c->user_incoming_filter) {
                auto fn = c->user_incoming_filter;
                const auto action = fn(info);
                if (c->closed) {
                    return quic::IncomingAction::Ignore;
                }
                return action;
            }
            // Refuse unsolicited incoming Initials on client-only endpoints (no configured
            // server ALPNs and no active accept() waiters) before allocating QUIC state (EP-3).
            if (!c->has_server_alpns && c->accept_waiters.empty()) {
                return quic::IncomingAction::Reject;
            }
            return quic::IncomingAction::Accept;
        });
    core->quic_endpoint->set_on_incoming_connection([weak_core](quic::QuicConnection* qc) {
        if (auto c = weak_core.lock()) {
            c->on_incoming_quic_connection(qc);
        }
    });

    // Create RemoteMap.
    core->remote_map = std::make_unique<net::RemoteMap>(&loop, &core->address_lookup, core->path_selector);

    // Create RelayTransport (always created unless Disabled so insert_relay works dynamically!).
    net::relay_transport::RelayActorConfig relay_cfg{};
    relay_cfg.secret_key = core->secret_key;
    relay_cfg.min_protocol_version = min_relay_protocol_version_;
    relay_cfg.relay_map = core->relay_map;
    relay_cfg.use_query_token = use_query_token_;
    relay_cfg.insecure_skip_verify = insecure_skip_verify_;
    relay_cfg.metrics = std::make_shared<net::relay_transport::RelayTransportMetrics>();
    core->metrics.relay_metrics = relay_cfg.metrics;

    core->relay_transport =
        std::make_unique<net::relay_transport::RelayTransport>(loop, ws_client, std::move(relay_cfg));

    core->relay_transport->set_recv_waker([weak_core]() {
        if (auto c = weak_core.lock()) {
            c->schedule_drain_relay_recv();
        }
    });
    core->home_relay_sub_id = core->relay_transport->home_relay_watch().subscribe(
        [weak_core](const std::optional<net::relay_transport::RelayStatus>& status) {
            if (auto c = weak_core.lock()) {
                c->on_home_relay_status_changed(status);
            }
        });

    // Create NetReportClient and wire preferred relay selection.
    core->net_report_client = std::make_unique<net::net_report::NetReportClient>(
        &loop, &http_client, core->relay_map.urls(), net_report_config_);
    core->net_report_sub_id = core->net_report_client->watch_report(
        [weak_core](const net::net_report::Report& report) {
            if (auto c = weak_core.lock()) {
                c->on_net_report_updated(report);
            }
        });

    // Wire custom TestTransport packet callbacks asynchronously through EventLoop.
    for (auto& transport : core->custom_transports) {
        if (!transport) {
            continue;
        }
        transport->set_on_packet([weak_core, transport](net::TestPacket pkt) {
            auto c = weak_core.lock();
            if (!c || c->closed || !c->loop) {
                return;
            }
            c->loop->post([weak_core, transport, pkt = std::move(pkt)]() mutable {
                if (auto locked = weak_core.lock()) {
                    locked->handle_test_transport_packet(transport, std::move(pkt));
                }
            });
        });
    }

    // Kick off initial net_report if relay mode is enabled with relays configured.
    if (!core->relay_disabled && !core->relay_map.is_empty()) {
        (void)core->net_report_client->get_report(/*is_major=*/true, nullptr);
    }

    // Publish initial custom addrs if any.
    if (!core->custom_transports.empty()) {
        core->maybe_publish_addr();
    }

    return Result<Endpoint, Error>::ok(Endpoint(std::move(core)));
}

// --- Endpoint ---

Endpoint::Endpoint(std::shared_ptr<detail::EndpointCore> core) : core_(std::move(core)) {}

const base::EndpointId& Endpoint::id() const noexcept {
    static const base::EndpointId kEmpty{};
    return core_ ? core_->local_id : kEmpty;
}

const base::SecretKey& Endpoint::secret_key() const noexcept {
    static const base::SecretKey kEmpty{};
    return core_ ? core_->secret_key : kEmpty;
}

base::EndpointAddr Endpoint::addr() const {
    if (!core_) {
        return base::EndpointAddr{};
    }
    return core_->compute_addr();
}

uint64_t Endpoint::watch_addr(std::function<void(const base::EndpointAddr&)> cb) const {
    if (!core_ || core_->closed || !cb) {
        return 0;
    }
    const uint64_t wid = core_->next_watcher_id++;
    core_->addr_watchers.emplace(wid, std::move(cb));
    return wid;
}

void Endpoint::unwatch_addr(uint64_t watcher_id) const {
    if (!core_) {
        return;
    }
    core_->addr_watchers.erase(watcher_id);
}

bool Endpoint::is_online() const {
    if (!core_ || !core_->relay_transport) {
        return false;
    }
    return core_->relay_transport->is_online();
}

void Endpoint::online(std::function<void()> cb) const {
    if (!cb || !core_) {
        return;
    }
    // Resolve immediately if currently online OR if previously online prior to close()
    // (matching test_endpoint_online_add_relay).
    if (is_online() || core_->was_ever_online) {
        if (core_->loop) {
            core_->loop->post(std::move(cb));
        } else {
            cb();
        }
        return;
    }
    // If closed before ever coming online, remain pending (matching test_endpoint_online_close).
    if (core_->closed) {
        return;
    }
    core_->online_waiters.push_back(std::move(cb));
}

std::optional<net::relay_transport::RelayStatus> Endpoint::home_relay_status() const {
    if (!core_ || !core_->relay_transport) {
        return std::nullopt;
    }
    return core_->relay_transport->home_relay_status();
}

uint64_t Endpoint::watch_home_relay_status(
    std::function<void(const std::optional<net::relay_transport::RelayStatus>&)> cb) const {
    if (!core_ || core_->closed || !cb) {
        return 0;
    }
    const uint64_t wid = core_->next_watcher_id++;
    core_->home_relay_watchers.emplace(wid, std::move(cb));
    return wid;
}

void Endpoint::unwatch_home_relay_status(uint64_t watcher_id) const {
    if (!core_) {
        return;
    }
    core_->home_relay_watchers.erase(watcher_id);
}

std::optional<relay::RelayConfig> Endpoint::insert_relay(base::RelayUrl url,
                                                         relay::RelayConfig config) {
    if (!core_ || core_->closed) {
        return std::nullopt;
    }
    core_->relay_disabled = false;
    auto prev = core_->relay_map.insert(std::move(url), std::move(config));
    if (core_->relay_transport) {
        core_->relay_transport->update_relay_map(core_->relay_map);
    }
    if (core_->net_report_client) {
        core_->net_report_client->set_relays(core_->relay_map.urls());
        (void)core_->net_report_client->get_report(/*is_major=*/true, nullptr);
    }
    return prev;
}

std::optional<relay::RelayConfig> Endpoint::remove_relay(const base::RelayUrl& url) {
    if (!core_ || core_->closed) {
        return std::nullopt;
    }
    auto removed = core_->relay_map.remove(url);
    if (!removed.has_value()) {
        return std::nullopt;
    }
    if (core_->relay_transport) {
        core_->relay_transport->update_relay_map(core_->relay_map);
        if (auto cur = core_->relay_transport->home_relay_status();
            cur.has_value() && cur->url == url) {
            core_->relay_transport->set_home_relay(std::nullopt);
        }
        // Explicitly close the removed relay's active actor so peers fail over cleanly.
        if (auto actor = core_->relay_transport->actor()) {
            if (auto active = actor->get_active_relay(url)) {
                active->stop();
            }
        }
    }
    if (core_->net_report_client) {
        core_->net_report_client->set_relays(core_->relay_map.urls());
        if (!core_->relay_map.is_empty()) {
            (void)core_->net_report_client->get_report(/*is_major=*/true, nullptr);
        }
    }
    return removed;
}

void Endpoint::set_relay_map(relay::RelayMap new_map) {
    if (!core_ || core_->closed) {
        return;
    }
    core_->relay_disabled = false;
    core_->relay_map = std::move(new_map);
    if (core_->relay_transport) {
        core_->relay_transport->update_relay_map(core_->relay_map);
        if (auto cur = core_->relay_transport->home_relay_status();
            cur.has_value() && !core_->relay_map.contains(cur->url)) {
            core_->relay_transport->set_home_relay(std::nullopt);
        }
        if (auto actor = core_->relay_transport->actor()) {
            for (const auto& active_url : actor->active_relay_urls()) {
                if (!core_->relay_map.contains(active_url)) {
                    if (auto active = actor->get_active_relay(active_url)) {
                        active->stop();
                    }
                }
            }
        }
    }
    if (core_->net_report_client) {
        core_->net_report_client->set_relays(core_->relay_map.urls());
        if (!core_->relay_map.is_empty()) {
            (void)core_->net_report_client->get_report(/*is_major=*/true, nullptr);
        }
    }
}

relay::RelayMap Endpoint::relay_map() const {
    return core_ ? core_->relay_map : relay::RelayMap::empty();
}

void Endpoint::connect(const base::EndpointAddr& addr,
                       std::span<const uint8_t> alpn,
                       std::function<void(Result<Connection, ConnectError>)> cb) {
    connect_with_opts(addr, alpn, ConnectOptions{}, std::move(cb));
}

void Endpoint::connect(const base::EndpointAddr& addr,
                       std::string_view alpn,
                       std::function<void(Result<Connection, ConnectError>)> cb) {
    connect_with_opts(
        addr,
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(alpn.data()), alpn.size()),
        ConnectOptions{},
        std::move(cb));
}

void Endpoint::connect(const base::EndpointId& peer_id,
                       std::span<const uint8_t> alpn,
                       std::function<void(Result<Connection, ConnectError>)> cb) {
    connect_with_opts(base::EndpointAddr(peer_id), alpn, ConnectOptions{}, std::move(cb));
}

void Endpoint::connect(const base::EndpointId& peer_id,
                       std::string_view alpn,
                       std::function<void(Result<Connection, ConnectError>)> cb) {
    connect_with_opts(
        base::EndpointAddr(peer_id),
        std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(alpn.data()), alpn.size()),
        ConnectOptions{},
        std::move(cb));
}

void Endpoint::connect_with_opts(const base::EndpointId& peer_id,
                                 std::span<const uint8_t> alpn,
                                 ConnectOptions opts,
                                 std::function<void(Result<Connection, ConnectError>)> cb) {
    connect_with_opts(base::EndpointAddr(peer_id), alpn, std::move(opts), std::move(cb));
}

void Endpoint::connect_with_opts(const base::EndpointAddr& addr,
                                 std::span<const uint8_t> alpn,
                                 ConnectOptions opts,
                                 std::function<void(Result<Connection, ConnectError>)> cb) {
    // Pin EndpointCore locally so dropping the last Endpoint handle inside before_connect or
    // synchronous address_lookup callbacks cannot leave `this->core_` dangling (EP-2).
    auto core = core_;
    auto fail_async = [core](std::function<void(Result<Connection, ConnectError>)> fn,
                             ConnectError err) {
        if (!fn) {
            return;
        }
        if (core && core->loop) {
            core->loop->post([fn = std::move(fn), err = std::move(err)]() mutable {
                fn(Result<Connection, ConnectError>::err(std::move(err)));
            });
        } else {
            fn(Result<Connection, ConnectError>::err(std::move(err)));
        }
    };

    if (!core || core->closed) {
        fail_async(std::move(cb), ConnectError{
                                      ConnectErrorKind::EndpointClosed,
                                      "Endpoint is closed",
                                      std::nullopt,
                                  });
        return;
    }

    // Reject self-connection (matching test_connect_self prefix "Connecting to ourself").
    if (addr.id == core->local_id) {
        fail_async(std::move(cb), ConnectError{
                                      ConnectErrorKind::SelfConnect,
                                      "Connecting to ourself is not supported",
                                      std::nullopt,
                                  });
        return;
    }

    // Validate ALPNs (matching test_connect_empty_alpn).
    if (alpn.empty() || alpn.size() > 255) {
        fail_async(std::move(cb), ConnectError{
                                      ConnectErrorKind::InvalidAlpn,
                                      "ALPN must be non-empty and at most 255 bytes",
                                      std::nullopt,
                                  });
        return;
    }
    constexpr size_t kMaxAlpnWireBytes = 65535;
    size_t total_wire = 1 + alpn.size();
    std::vector<std::vector<uint8_t>> all_alpns;
    all_alpns.reserve(1 + opts.additional_alpns.size());
    all_alpns.emplace_back(alpn.begin(), alpn.end());
    for (const auto& extra : opts.additional_alpns) {
        if (extra.empty() || extra.size() > 255) {
            fail_async(std::move(cb),
                       ConnectError{
                           ConnectErrorKind::InvalidAlpn,
                           "Additional ALPN must be non-empty and at most 255 bytes",
                           std::nullopt,
                       });
            return;
        }
        if (kMaxAlpnWireBytes - total_wire < 1 + extra.size()) {
            fail_async(std::move(cb),
                       ConnectError{
                           ConnectErrorKind::InvalidAlpn,
                           "ALPN ProtocolNameList exceeds RFC 7301 65535-byte limit",
                           std::nullopt,
                       });
            return;
        }
        total_wire += 1 + extra.size();
        all_alpns.push_back(extra);
    }

    if (opts.transport_config.has_value()) {
        auto cfg_valid = opts.transport_config->validate();
        if (cfg_valid.is_err()) {
            fail_async(std::move(cb), ConnectError{
                                          ConnectErrorKind::QuicError,
                                          cfg_valid.error().message,
                                          std::nullopt,
                                      });
            return;
        }
    }

    // Run EndpointHooks::before_connect in registration order across all offered ALPNs (EP-5).
    auto hooks_copy = core->hooks;
    for (const auto& hook : hooks_copy) {
        if (!hook) {
            continue;
        }
        for (const auto& offered_alpn : all_alpns) {
            if (hook->before_connect(addr, offered_alpn) == BeforeConnectOutcome::Reject) {
                core->metrics.connections_rejected_by_hook++;
                fail_async(std::move(cb), ConnectError{
                                              ConnectErrorKind::HookRejected,
                                              "Connection rejected by before_connect hook",
                                              std::nullopt,
                                          });
                return;
            }
            if (core->closed) {
                fail_async(std::move(cb), ConnectError{
                                              ConnectErrorKind::EndpointClosed,
                                              "Endpoint is closed",
                                              std::nullopt,
                                          });
                return;
            }
        }
    }

    const bool eff_allow_0rtt =
        opts.allow_0rtt && (!opts.transport_config.has_value() || opts.transport_config->enable_0rtt);

    // Check whether caller already supplied usable addresses (or cached in RemoteMap).
    base::EndpointAddr working_addr = addr;
    bool has_usable = false;
    for (const auto& taddr : working_addr.addrs) {
        if (core->is_usable_transport_addr(taddr)) {
            has_usable = true;
            break;
        }
    }
    std::vector<base::TransportAddr> fallback_inactive_addrs;
    if (!has_usable && core->remote_map) {
        if (auto info = core->remote_map->remote_info_sync(working_addr.id); info.has_value()) {
            for (const auto& ta : info->addrs) {
                if (ta.usage == net::TransportAddrUsage::Unusable) {
                    continue;
                }
                if (!core->is_usable_transport_addr(ta.addr)) {
                    continue;
                }
                if (ta.usage == net::TransportAddrUsage::Active) {
                    working_addr.addrs.insert(ta.addr);
                    has_usable = true;
                } else if (ta.usage == net::TransportAddrUsage::Inactive) {
                    fallback_inactive_addrs.push_back(ta.addr);
                }
            }
        }
    }

    if (has_usable) {
        core->start_quic_connect(working_addr, std::move(all_alpns), eff_allow_0rtt,
                                 std::move(opts.transport_config), std::move(cb));
        return;
    }

    if (core->address_lookup.empty()) {
        if (!fallback_inactive_addrs.empty()) {
            for (const auto& ta : fallback_inactive_addrs) {
                working_addr.addrs.insert(ta);
            }
            core->start_quic_connect(working_addr, std::move(all_alpns), eff_allow_0rtt,
                                     std::move(opts.transport_config), std::move(cb));
            return;
        }
        fail_async(std::move(cb),
                   ConnectError{
                       ConnectErrorKind::NoAddresses,
                       "No usable addresses and no address lookup services configured",
                       std::nullopt,
                   });
        return;
    }

    struct ResolveState {
        base::EndpointAddr addr;
        std::vector<base::TransportAddr> fallback_inactive_addrs;
        std::vector<std::vector<uint8_t>> alpns;
        bool allow_0rtt = true;
        std::optional<quic::QuicTransportConfig> transport_config;
        std::function<void(Result<Connection, ConnectError>)> cb;
        bool done = false;
    };

    auto rstate = std::make_shared<ResolveState>();
    rstate->addr = std::move(working_addr);
    rstate->fallback_inactive_addrs = std::move(fallback_inactive_addrs);
    rstate->alpns = std::move(all_alpns);
    rstate->allow_0rtt = eff_allow_0rtt;
    rstate->transport_config = std::move(opts.transport_config);
    rstate->cb = std::move(cb);

    const uint64_t lookup_id = core->next_lookup_id++;
    std::weak_ptr<detail::EndpointCore> weak_core = core;

    auto handle = core->address_lookup.resolve(
        rstate->addr.id,
        [rstate](net::AddressLookupItem item) {
            const auto discovered = item.to_endpoint_addr();
            for (const auto& ta : discovered.addrs) {
                rstate->addr.addrs.insert(ta);
            }
        },
        [weak_core, lookup_id, rstate](Result<void, net::AddressLookupFailed> res) {
            if (rstate->done) {
                return;
            }
            rstate->done = true;
            auto locked = weak_core.lock();
            if (!locked) {
                return;
            }
            locked->active_lookups.erase(lookup_id);

            auto deliver_err = [&locked](std::function<void(Result<Connection, ConnectError>)> fn,
                                         ConnectError err) {
                if (!fn) {
                    return;
                }
                if (locked->loop) {
                    locked->loop->post([fn = std::move(fn), err = std::move(err)]() mutable {
                        fn(Result<Connection, ConnectError>::err(std::move(err)));
                    });
                } else {
                    fn(Result<Connection, ConnectError>::err(std::move(err)));
                }
            };

            if (locked->closed) {
                deliver_err(std::move(rstate->cb), ConnectError{
                                                       ConnectErrorKind::EndpointClosed,
                                                       "Endpoint is closed",
                                                       std::nullopt,
                                                   });
                return;
            }

            bool found_usable = false;
            for (const auto& ta : rstate->addr.addrs) {
                if (locked->is_usable_transport_addr(ta)) {
                    found_usable = true;
                    break;
                }
            }
            if (!found_usable && !rstate->fallback_inactive_addrs.empty()) {
                for (const auto& ta : rstate->fallback_inactive_addrs) {
                    rstate->addr.addrs.insert(ta);
                }
                found_usable = true;
            }
            if (!found_usable) {
                std::string msg = "Address lookup returned no usable addresses";
                if (res.is_err() && !res.error().errors.empty()) {
                    msg = res.error().errors.front().message;
                }
                deliver_err(std::move(rstate->cb), ConnectError{
                                                       ConnectErrorKind::AddressLookupFailed,
                                                       std::move(msg),
                                                       std::nullopt,
                                                   });
                return;
            }

            locked->start_quic_connect(rstate->addr, std::move(rstate->alpns), rstate->allow_0rtt,
                                       std::move(rstate->transport_config), std::move(rstate->cb));
        });

    if (!rstate->done && !core->closed) {
        core->active_lookups[lookup_id] = detail::EndpointCore::ActiveLookup{
            std::move(handle),
            [weak_core, rstate]() {
                if (rstate->done) {
                    return;
                }
                rstate->done = true;
                auto cb_local = std::move(rstate->cb);
                if (!cb_local) {
                    return;
                }
                ConnectError err{
                    ConnectErrorKind::EndpointClosed,
                    "Endpoint is closed",
                    std::nullopt,
                };
                if (auto locked = weak_core.lock(); locked && locked->loop) {
                    locked->loop->post(
                        [cb_local = std::move(cb_local), err = std::move(err)]() mutable {
                            cb_local(Result<Connection, ConnectError>::err(std::move(err)));
                        });
                } else {
                    cb_local(Result<Connection, ConnectError>::err(std::move(err)));
                }
            },
        };
    } else if (!rstate->done && core->closed) {
        handle.cancel();
        rstate->done = true;
        fail_async(std::move(rstate->cb), ConnectError{
                                              ConnectErrorKind::EndpointClosed,
                                              "Endpoint is closed",
                                              std::nullopt,
                                          });
    }
}

void Endpoint::accept(std::function<void(std::optional<Incoming>)> cb) {
    if (!cb) {
        return;
    }
    if (!core_ || core_->closed) {
        if (core_ && core_->loop) {
            core_->loop->post([cb = std::move(cb)]() mutable { cb(std::nullopt); });
        } else {
            cb(std::nullopt);
        }
        return;
    }
    while (!core_->pending_incoming.empty()) {
        auto shared = std::move(core_->pending_incoming.front());
        core_->pending_incoming.pop_front();
        if (!shared) {
            continue;
        }
        Incoming inc(std::move(shared));
        if (core_->loop) {
            auto guard = std::make_shared<detail::InFlightAcceptGuard>(core_);
            core_->loop->post(
                [cb = std::move(cb), inc = std::move(inc), guard = std::move(guard)]() mutable {
                    guard->release();
                    cb(std::move(inc));
                });
        } else {
            cb(std::move(inc));
        }
        return;
    }
    core_->accept_waiters.push_back(std::move(cb));
}

size_t Endpoint::pending_incoming_count() const noexcept {
    if (!core_) {
        return 0;
    }
    size_t count = core_->in_flight_accept_posts;
    for (const auto& cs : core_->pending_incoming) {
        if (cs && !cs->closed) {
            ++count;
        }
    }
    return count;
}

void Endpoint::set_incoming_filter(quic::IncomingFilter filter) {
    if (!core_ || core_->closed) {
        return;
    }
    core_->user_incoming_filter = std::move(filter);
}

Result<void, Error> Endpoint::set_alpns(std::vector<std::vector<uint8_t>> alpns) {
    if (!core_ || core_->closed || !core_->quic_endpoint) {
        // Silent no-op when closed (matching test_closed_endpoint_behaviour).
        return Result<void, Error>::ok();
    }
    auto res = core_->quic_endpoint->tls_context().set_server_alpns(alpns);
    if (res.is_ok()) {
        core_->has_server_alpns = !alpns.empty();
    }
    return res;
}

std::optional<net::net_report::Report> Endpoint::net_report() const {
    if (!core_ || core_->closed) {
        return std::nullopt;
    }
    return core_->last_net_report;
}

uint64_t Endpoint::watch_net_report(
    std::function<void(const net::net_report::Report&)> cb) const {
    if (!core_ || core_->closed || !cb) {
        return 0;
    }
    const uint64_t wid = core_->next_watcher_id++;
    core_->net_report_watchers.emplace(wid, std::move(cb));
    return wid;
}

void Endpoint::unwatch_net_report(uint64_t watcher_id) const {
    if (!core_) {
        return;
    }
    core_->net_report_watchers.erase(watcher_id);
}

void Endpoint::trigger_net_report(bool is_major) {
    if (!core_ || core_->closed || !core_->net_report_client || core_->relay_disabled) {
        return;
    }
    (void)core_->net_report_client->get_report(is_major, nullptr);
}

std::optional<net::RemoteInfo> Endpoint::remote_info(const base::EndpointId& peer_id) const {
    if (!core_ || core_->closed || !core_->remote_map) {
        return std::nullopt;
    }
    return core_->remote_map->remote_info_sync(peer_id);
}

void Endpoint::set_user_data_for_address_lookup(std::optional<dns::UserData> user_data) {
    auto core = core_;
    if (!core || core->closed) {
        return;
    }
    if (core->user_data == user_data) {
        return;
    }
    core->user_data = std::move(user_data);
    core->last_published_addr.reset();
    core->maybe_publish_addr();
}

void Endpoint::network_change() {
    if (!core_ || core_->closed) {
        return;
    }
    if (!core_->relay_disabled && core_->relay_transport) {
        core_->relay_transport->check_connections_after_network_change(/*force_reconnect=*/false);
    }
    trigger_net_report(/*is_major=*/true);
}

EndpointMetrics Endpoint::metrics() const {
    if (!core_) {
        return EndpointMetrics{};
    }
    EndpointMetrics snap = core_->metrics;
    snap.address_lookup_metrics = core_->address_lookup.metrics();
    return snap;
}

net::AddressLookupServices* Endpoint::address_lookup() {
    if (!core_ || core_->closed) {
        return nullptr;
    }
    return &core_->address_lookup;
}

void Endpoint::close(std::function<void()> on_done) {
    auto core = core_;
    if (!core) {
        if (on_done) {
            on_done();
        }
        return;
    }
    core->start_close(std::move(on_done));
}

bool Endpoint::is_closed() const noexcept {
    return !core_ || core_->closed;
}

void Endpoint::on_closed(std::function<void()> cb) const {
    if (!cb) {
        return;
    }
    if (!core_ || core_->close_completed) {
        if (core_ && core_->loop) {
            core_->loop->post(std::move(cb));
        } else {
            cb();
        }
        return;
    }
    core_->close_waiters.push_back(std::move(cb));
}

}  // namespace iroh::endpoint
