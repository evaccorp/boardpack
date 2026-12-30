#include "iroh/net/relay_transport/relay_transport.hpp"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <utility>

namespace iroh::net::relay_transport {

// -----------------------------------------------------------------------------
// RelaySendChannel
// -----------------------------------------------------------------------------

RelaySendChannel::RelaySendChannel(size_t capacity) : capacity_(std::max<size_t>(1, capacity)) {}

ChannelSendStatus RelaySendChannel::try_send(RelaySendItem item, std::function<void()> on_wake) {
    if (closed_) {
        return ChannelSendStatus::Closed;
    }
    if (queue_.size() < capacity_) {
        queue_.push_back(std::move(item));
        return ChannelSendStatus::Sent;
    }
    if (on_wake && waiters_.size() < kMaxChannelWaiters) {
        waiters_.push_back(std::move(on_wake));
    }
    return ChannelSendStatus::Full;
}

std::optional<RelaySendItem> RelaySendChannel::recv() {
    if (queue_.empty()) {
        return std::nullopt;
    }
    RelaySendItem item = std::move(queue_.front());
    queue_.pop_front();
    wake_all();
    return item;
}

void RelaySendChannel::close() {
    if (closed_) {
        return;
    }
    // Mark closed BEFORE waking waiters so every woken sender observes Closed immediately.
    closed_ = true;
    wake_all();
}

void RelaySendChannel::wake_all() {
    if (waiters_.empty()) {
        return;
    }
    auto to_wake = std::move(waiters_);
    waiters_.clear();
    for (auto& cb : to_wake) {
        if (cb) {
            cb();
        }
    }
}

// -----------------------------------------------------------------------------
// RelayTransport
// -----------------------------------------------------------------------------

RelayTransport::RelayTransport(io::EventLoop& loop,
                               io::WebSocketClient& ws_client,
                               RelayActorConfig config)
    : my_endpoint_id_(config.secret_key.public_key()),
      my_relay_(config.my_relay),
      recv_queue_capacity_(std::max<size_t>(1, config.recv_queue_capacity)) {
    std::weak_ptr<bool> weak_alive = alive_;
    actor_ = RelayActor::create(loop, ws_client, std::move(config),
                                [this, weak_alive](RelayRecvDatagram dgram) {
                                    if (auto flag = weak_alive.lock(); flag && *flag) {
                                        (void)push_recv_datagram(std::move(dgram));
                                    }
                                });
}

RelayTransport::~RelayTransport() {
    if (alive_) {
        *alive_ = false;
    }
    recv_closed_ = true;
    recv_waker_ = nullptr;
    if (actor_ && !actor_->is_closed()) {
        actor_->close_all_active_relays();
    }
}

void RelayTransport::set_recv_waker(std::function<void()> waker) {
    recv_waker_ = std::move(waker);
}

bool RelayTransport::push_recv_datagram(RelayRecvDatagram datagram) {
    if (recv_closed_ || recv_queue_.size() >= recv_queue_capacity_) {
        if (actor_ && actor_->metrics()) {
            ++actor_->metrics()->recv_relay_dropped;
        }
        return false;
    }
    recv_queue_.push_back(std::move(datagram));
    auto waker = recv_waker_;
    if (waker) {
        waker();
    }
    return true;
}

RelayRecvDatagram* RelayTransport::peek_or_pop_recv() {
    if (pending_item_.has_value()) {
        return &(*pending_item_);
    }
    if (recv_queue_.empty()) {
        return nullptr;
    }
    pending_item_.emplace(std::move(recv_queue_.front()));
    recv_queue_.pop_front();
    return &(*pending_item_);
}

PollRecvResult RelayTransport::poll_recv(std::span<std::span<uint8_t>> bufs,
                                         std::span<RelayRecvMeta> metas,
                                         std::span<RelayRecvInfo> recv_infos) {
    assert(bufs.size() == metas.size() && "non matching bufs & metas");
    assert(bufs.size() == recv_infos.size() && "non matching bufs & recv_infos");

    size_t num_msgs = 0;

    // Bound total work to `bufs.size()` even when every item is dropped.
    // Only advance `num_msgs` when an output slot is actually populated (contiguous output).
    for (size_t attempt = 0; attempt < bufs.size(); ++attempt) {
        std::span<uint8_t> buf_out = bufs[num_msgs];
        RelayRecvMeta& meta_out = metas[num_msgs];
        RelayRecvInfo& recv_info = recv_infos[num_msgs];

        RelayRecvDatagram* dm = peek_or_pop_recv();
        if (dm == nullptr) {
            if (recv_closed_) {
                if (num_msgs > 0) {
                    return PollRecvResult::ready(num_msgs);
                }
                return PollRecvResult::closed();
            }
            if (num_msgs == 0) {
                return PollRecvResult::pending();
            }
            break;
        }

        // Empty datagrams are valid relay traffic, but cannot carry a QUIC packet.
        if (dm->datagrams.contents.empty()) {
            pending_item_.reset();
            continue;
        }

        size_t num_segments = 1;
        if (dm->datagrams.is_batch()) {
            const size_t effective_seg = std::min(
                static_cast<size_t>(*dm->datagrams.segment_size), dm->datagrams.contents.size());
            num_segments = (effective_seg > 0) ? (buf_out.size() / effective_seg) : 0;
        }
        relay::Datagrams taken = dm->datagrams.take_segments(num_segments);
        const bool empty_now = taken.contents.empty();
        const bool empty_after = dm->datagrams.contents.empty();
        base::RelayUrl src_url = dm->url;
        base::EndpointId src_id = dm->src;

        if (empty_after || empty_now) {
            pending_item_.reset();
        }
        if (empty_now) {
            // Single segment did not fit into `buf_out`; drop oversized segment.
            continue;
        }
        if (buf_out.size() < taken.contents.size()) {
            // Single unsegmented datagram larger than `buf_out`; drop.
            continue;
        }

        std::memcpy(buf_out.data(), taken.contents.data(), taken.contents.size());
        meta_out.len = taken.contents.size();
        meta_out.stride =
            taken.is_batch() ? static_cast<size_t>(*taken.segment_size) : taken.contents.size();
        meta_out.ecn = taken.ecn;
        recv_info = RelayRecvInfo{std::move(src_url), src_id};
        ++num_msgs;
    }

    if (num_msgs > 0) {
        return PollRecvResult::ready(num_msgs);
    }

    if (!pending_item_.has_value() && recv_queue_.empty()) {
        return recv_closed_ ? PollRecvResult::closed() : PollRecvResult::pending();
    }

    if (!bufs.empty()) {
        // Every slot in our drop budget dropped data, so we never polled the queue to empty.
        // Wake the caller so it polls again for any remaining queued datagrams.
        auto waker = recv_waker_;
        if (waker) {
            waker();
        }
    }
    return PollRecvResult::pending();
}

bool RelayTransport::send(const base::RelayUrl& dest_url,
                          const base::EndpointId& dest_endpoint,
                          relay::Datagrams datagrams) {
    if (recv_closed_ || !actor_) {
        return false;
    }
    return actor_->send(dest_url, dest_endpoint, std::move(datagrams));
}

bool RelayTransport::send(const base::RelayUrl& dest_url,
                          const base::EndpointId& dest_endpoint,
                          const RelayTransmit& transmit) {
    relay::Datagrams d(
        transmit.ecn, transmit.segment_size,
        std::vector<uint8_t>(transmit.contents.begin(), transmit.contents.end()));
    return send(dest_url, dest_endpoint, std::move(d));
}

void RelayTransport::set_home_relay(std::optional<base::RelayUrl> home_url) {
    if (actor_) {
        actor_->set_home_relay(std::move(home_url));
    }
}

void RelayTransport::update_relay_map(relay::RelayMap new_map) {
    if (actor_) {
        actor_->update_relay_map(std::move(new_map));
    }
}

void RelayTransport::check_connections_after_network_change(bool force_reconnect) {
    if (actor_) {
        actor_->check_connections_after_network_change(force_reconnect);
    }
}

void RelayTransport::close(std::function<void()> on_done) {
    recv_closed_ = true;
    auto actor = actor_;
    auto waker = recv_waker_;
    if (waker) {
        waker();
    }
    if (actor) {
        actor->close_all_active_relays(std::move(on_done));
    } else if (on_done) {
        on_done();
    }
}

}  // namespace iroh::net::relay_transport
