#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/io/websocket.hpp"
#include "iroh/net/relay_transport/relay_actor.hpp"
#include "iroh/net/relay_transport/relay_status.hpp"
#include "iroh/relay/protos/common.hpp"
#include "iroh/relay/protos/relay.hpp"

namespace iroh::net::relay_transport {

/// Outgoing datagram transmit description (mirrors `noq_udp::Transmit`).
struct RelayTransmit {
    relay::EcnCodepoint ecn = relay::EcnCodepoint::None;
    std::optional<uint16_t> segment_size = std::nullopt;
    std::span<const uint8_t> contents{};
};

/// Metadata for one filled receive slot from `RelayTransport::poll_recv`.
struct RelayRecvMeta {
    size_t len = 0;
    size_t stride = 0;
    relay::EcnCodepoint ecn = relay::EcnCodepoint::None;
};

/// Source address of a received relay datagram.
struct RelayRecvInfo {
    base::RelayUrl relay_url{};
    base::EndpointId remote_endpoint{};

    bool operator==(const RelayRecvInfo& other) const = default;
};

/// Result of `RelayTransport::poll_recv`.
struct PollRecvResult {
    enum class Status {
        Ready,
        Pending,
        Closed,
    };

    Status status = Status::Pending;
    size_t count = 0;

    [[nodiscard]] static constexpr PollRecvResult ready(size_t n) noexcept {
        return PollRecvResult{Status::Ready, n};
    }
    [[nodiscard]] static constexpr PollRecvResult pending() noexcept {
        return PollRecvResult{Status::Pending, 0};
    }
    [[nodiscard]] static constexpr PollRecvResult closed() noexcept {
        return PollRecvResult{Status::Closed, 0};
    }

    [[nodiscard]] constexpr bool is_ready() const noexcept { return status == Status::Ready; }
    [[nodiscard]] constexpr bool is_pending() const noexcept { return status == Status::Pending; }
    [[nodiscard]] constexpr bool is_closed() const noexcept { return status == Status::Closed; }
};

/// Result of attempting to send on a bounded `RelaySendChannel`.
enum class ChannelSendStatus {
    Sent,
    Full,
    Closed,
};

/// Maximum number of waiting sender callbacks retained by `RelaySendChannel`.
inline constexpr size_t kMaxChannelWaiters = 1024;

/// Bounded send queue with waiter-notification semantics matching Rust `RelaySender` / `RelaySendReceiver`.
///
/// Multiple senders may call `try_send(item, on_wake)`. When full, `on_wake` is stored without
/// reserving a slot; when a receiver pops an item or closes the channel, all registered waiters
/// are woken. If another sender claims the freed slot first, a woken sender observes `Full` and
/// waits again. Closing marks closed before waking so waiting senders immediately observe `Closed`.
class RelaySendChannel {
public:
    explicit RelaySendChannel(size_t capacity = 256);

    /// Attempts to enqueue `item`. If full, registers `on_wake` (if non-empty) to be invoked
    /// when space opens or the channel closes.
    [[nodiscard]] ChannelSendStatus try_send(RelaySendItem item,
                                             std::function<void()> on_wake = nullptr);

    /// Pops the next queued item and wakes any registered waiting senders.
    [[nodiscard]] std::optional<RelaySendItem> recv();

    /// Closes the channel and wakes all registered waiting senders so they observe `Closed`.
    void close();

    [[nodiscard]] bool is_closed() const noexcept { return closed_; }
    [[nodiscard]] size_t len() const noexcept { return queue_.size(); }
    [[nodiscard]] size_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] bool is_empty() const noexcept { return queue_.empty(); }

private:
    void wake_all();

    size_t capacity_ = 256;
    bool closed_ = false;
    std::deque<RelaySendItem> queue_;
    std::vector<std::function<void()>> waiters_;
};

/// High-level relay transport combining `RelayActor` with a bounded contiguous-output recv queue
/// and re-batching `poll_recv` (matches `iroh::socket::transports::relay::RelayTransport`).
class RelayTransport {
public:
    RelayTransport(io::EventLoop& loop,
                   io::WebSocketClient& ws_client,
                   RelayActorConfig config);
    ~RelayTransport();

    RelayTransport(const RelayTransport&) = delete;
    RelayTransport& operator=(const RelayTransport&) = delete;

    /// Registers a wake callback invoked when new datagrams arrive OR when `poll_recv`
    /// exhausts its drop budget while more queued datagrams may remain.
    void set_recv_waker(std::function<void()> waker);

    /// Polls received datagrams into `bufs`/`metas`/`recv_infos` (must have equal lengths).
    ///
    /// - Re-batches segmented datagrams via `Datagrams::take_segments` to fit each buffer.
    /// - Drops empty datagrams and datagrams larger than the buffer without leaving holes:
    ///   outputs are ALWAYS contiguous in `[0..count)`.
    /// - Bounds drops per call to `bufs.size()`. If every slot in the budget dropped data
    ///   (`count == 0` without polling the queue to empty), invokes the recv waker so the
    ///   caller polls again; an empty queue NEVER self-wakes.
    [[nodiscard]] PollRecvResult poll_recv(std::span<std::span<uint8_t>> bufs,
                                           std::span<RelayRecvMeta> metas,
                                           std::span<RelayRecvInfo> recv_infos);

    /// Sends datagrams over `dest_url` to `dest_endpoint` (non-blocking).
    bool send(const base::RelayUrl& dest_url,
              const base::EndpointId& dest_endpoint,
              relay::Datagrams datagrams);

    /// Overload taking a `RelayTransmit` view.
    bool send(const base::RelayUrl& dest_url,
              const base::EndpointId& dest_endpoint,
              const RelayTransmit& transmit);

    /// Pushes a datagram directly into the receive queue (returns false if full or closed).
    bool push_recv_datagram(RelayRecvDatagram datagram);

    /// Updates or demotes the home relay.
    void set_home_relay(std::optional<base::RelayUrl> home_url);

    /// Updates the configured `RelayMap`.
    void update_relay_map(relay::RelayMap new_map);

    /// Checks connections after a network change.
    void check_connections_after_network_change(bool force_reconnect = false);

    /// Closes the receive queue and stops all active relay connections.
    void close(std::function<void()> on_done = nullptr);

    // Observers
    [[nodiscard]] const base::EndpointId& local_endpoint_id() const noexcept {
        return my_endpoint_id_;
    }
    [[nodiscard]] const HomeRelayWatch& home_relay_watch() const noexcept { return my_relay_; }
    [[nodiscard]] std::optional<RelayStatus> home_relay_status() const { return my_relay_.get(); }
    [[nodiscard]] bool is_online() const { return my_relay_.is_online(); }
    [[nodiscard]] const std::shared_ptr<RelayActor>& actor() const noexcept { return actor_; }
    [[nodiscard]] const std::shared_ptr<RelayTransportMetrics>& metrics() const noexcept {
        return actor_->metrics();
    }
    [[nodiscard]] size_t recv_queue_len() const noexcept { return recv_queue_.size(); }
    [[nodiscard]] bool is_closed() const noexcept { return recv_closed_; }

private:
    RelayRecvDatagram* peek_or_pop_recv();

    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);
    base::EndpointId my_endpoint_id_;
    HomeRelayWatch my_relay_;
    size_t recv_queue_capacity_ = 512;
    bool recv_closed_ = false;
    std::deque<RelayRecvDatagram> recv_queue_;
    std::optional<RelayRecvDatagram> pending_item_;
    std::function<void()> recv_waker_;
    std::shared_ptr<RelayActor> actor_;
};

}  // namespace iroh::net::relay_transport
