#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/io/websocket.hpp"
#include "iroh/net/relay_transport/relay_status.hpp"
#include "iroh/relay/client_session.hpp"
#include "iroh/relay/http.hpp"
#include "iroh/relay/protos/common.hpp"
#include "iroh/relay/protos/relay.hpp"

namespace iroh::net::relay_transport {

/// How long a non-home relay connection stays idle (no datagrams sent) before auto-closing (60s).
inline constexpr int64_t kRelayInactiveCleanupTimeMs = 60'000;

/// Interval for periodic keep-alive pings to the relay server (15s).
inline constexpr int64_t kPingIntervalMs = 15'000;

/// Maximum number of queued datagrams flushed in one send batch.
inline constexpr size_t kSendDatagramBatchSize = 20;

/// Timeout for establishing a WebSocket + relay handshake connection (10s).
inline constexpr int64_t kConnectTimeoutMs = 10'000;

/// Interval after which queued undeliverable datagrams are flushed while disconnected (3s).
inline constexpr int64_t kUndeliverableDatagramTimeoutMs = 3'000;

/// Maximum wait for graceful WebSocket close before forcefully finishing shutdown (1s).
inline constexpr int64_t kCloseTimeoutMs = 1'000;

/// Exponential reconnect backoff bounds (10ms -> 16s with jitter, unlimited retries).
inline constexpr int64_t kBackoffMinDelayMs = 10;
inline constexpr int64_t kBackoffMaxDelayMs = 16'000;

/// Bounded per-actor outgoing datagram queue capacity (matches `iroh` `mpsc::channel(64)`).
inline constexpr size_t kActiveRelaySendQueueCapacity = 64;

/// Maximum number of distinct remote EndpointIds tracked per active relay connection (LRU cap).
inline constexpr size_t kMaxTrackedEndpointsPerRelay = 1024;

/// Maximum number of concurrent pending explicit `ping_server()` requests.
inline constexpr size_t kMaxPendingTestPings = 64;

/// Minimum connection duration before repeated fast reconnects reset backoff again (5s).
inline constexpr int64_t kMinEstablishedDurationMs = 5'000;

/// A datagram received from a relay server.
struct RelayRecvDatagram {
    base::RelayUrl url;
    base::EndpointId src;
    relay::Datagrams datagrams;
};

/// A datagram queued to send via a relay server.
struct RelaySendItem {
    base::EndpointId remote_endpoint;
    base::RelayUrl url;
    relay::Datagrams datagrams;
};

/// Exponential backoff generator with bounded jitter (`min_delay` -> `max_delay`, unlimited retries).
class ExponentialBackoff {
public:
    explicit ExponentialBackoff(int64_t min_delay_ms = kBackoffMinDelayMs,
                                int64_t max_delay_ms = kBackoffMaxDelayMs,
                                std::optional<uint64_t> deterministic_seed = std::nullopt);

    /// Returns the next retry delay in milliseconds (within `[min_delay_ms, max_delay_ms]`).
    [[nodiscard]] int64_t next_delay_ms();

    /// Resets the backoff progression back to `min_delay_ms`.
    void reset() noexcept;

    [[nodiscard]] uint32_t attempts() const noexcept { return attempts_; }

private:
    uint64_t next_random_u64();

    int64_t min_delay_ms_ = kBackoffMinDelayMs;
    int64_t max_delay_ms_ = kBackoffMaxDelayMs;
    int64_t current_base_ms_ = kBackoffMinDelayMs;
    uint32_t attempts_ = 0;
    uint64_t rng_state_ = 0;
};

/// Callbacks for observing relay control/data events from `ActiveRelayActor`.
struct ActiveRelayCallbacks {
    std::function<void(RelayRecvDatagram)> on_recv_datagram = {};
    std::function<void(const base::RelayUrl&, const base::EndpointId&)> on_endpoint_gone = {};
    std::function<void(const base::RelayUrl&, relay::StatusCode)> on_status = {};
    std::function<void(const base::RelayUrl&, std::chrono::milliseconds, std::chrono::milliseconds)>
        on_restarting = {};
    std::function<void(const base::RelayUrl&, std::string_view)> on_health = {};
    std::function<void(const base::RelayUrl&)> on_exit = {};
};

/// Construction options for `ActiveRelayActor`.
struct ActiveRelayActorOptions {
    base::RelayUrl url{};
    base::SecretKey secret_key{};
    relay::ProtocolVersion min_protocol_version = relay::kOldestProtocolVersion;
    std::optional<std::string> auth_token = std::nullopt;
    /// True on WASM/browser (`?token=`), false on native (`Authorization: Bearer`).
#ifdef __EMSCRIPTEN__
    bool use_query_token = true;
#else
    bool use_query_token = false;
#endif
    bool insecure_skip_verify = false;
    bool block_private_ips = false;
    size_t key_cache_capacity = relay::kDefaultClientKeyCacheCapacity;
    std::chrono::milliseconds ping_timeout = relay::kPingTimeout;
    bool is_home_relay = false;
    HomeRelayWatch my_relay{};
    std::shared_ptr<RelayTransportMetrics> metrics = nullptr;
    ActiveRelayCallbacks callbacks{};
    /// Optional seed for deterministic backoff jitter in tests.
    std::optional<uint64_t> backoff_seed = std::nullopt;
};

/// Manages a single live relay server connection cooperatively on `iroh::io::EventLoop`.
///
/// Bridges sans-I/O `iroh::relay::RelayClientSession` to `iroh::io::WebSocketClient`:
/// - Auto-reconnects with exponential backoff (`10ms..16s` + jitter), resetting backoff after
///   the connection is established (at least one `Pong` received).
/// - Shuts down automatically after `kRelayInactiveCleanupTimeMs` (60s) of send inactivity
///   unless designated as the home relay.
/// - Answers priority route queries (`has_endpoint_route` / `query_endpoint_route`) immediately
///   without blocking even during reconnect backoff or graceful close.
class ActiveRelayActor : public std::enable_shared_from_this<ActiveRelayActor> {
public:
    enum class State {
        Idle,
        Dialing,
        Connected,
        Backoff,
        Closing,
        Stopped,
    };

    [[nodiscard]] static std::shared_ptr<ActiveRelayActor> create(
        io::EventLoop& loop,
        io::WebSocketClient& ws_client,
        ActiveRelayActorOptions opts);

    ~ActiveRelayActor();

    ActiveRelayActor(const ActiveRelayActor&) = delete;
    ActiveRelayActor& operator=(const ActiveRelayActor&) = delete;

    /// Begins dialing the relay server and arms the inactivity timer.
    void start();

    /// Gracefully stops the actor (closing any active WS bounded by `kCloseTimeoutMs`).
    void stop();

    /// Immediately aborts the actor without waiting for close timeout (used for cancellation tests).
    void abort();

    /// Non-blocking datagram enqueue. Drops and increments `send_relay_queue_full` if the
    /// 64-slot queue is full; resets the inactivity timer when enqueued.
    bool try_send_datagram(RelaySendItem item);

    /// Priority control message: returns whether this relay currently has a route to `peer`.
    /// Non-blocking and always returns `false` while Dialing, Backoff, Closing, or Stopped.
    [[nodiscard]] bool has_endpoint_route(const base::EndpointId& peer) const noexcept;

    /// Asynchronous priority inbox variant (answers immediately via `loop.post`, even during
    /// reconnect backoff or graceful close).
    void query_endpoint_route(const base::EndpointId& peer, std::function<void(bool)> callback);

    /// Updates whether this relay is the current home relay.
    void set_home_relay(bool is_home);

    /// Checks connection health after a network change:
    /// - If connected and `!force_reconnect`, triggers an immediate ping with RTT-based timeout.
    /// - If connected and `force_reconnect`, drops and reconnects immediately.
    /// - Ignored if not currently connected.
    void check_connection(bool force_reconnect = false);

    /// Sends an explicit ping and invokes `callback(true)` on matching pong or `callback(false)`
    /// if disconnected/closed.
    void ping_server(std::function<void(bool)> callback);

    /// Test helper: places actor directly into a backoff wait for `delay_ms` (exercising
    /// priority inbox responsiveness during backoff).
    void enter_backoff_for_test(int64_t delay_ms, std::function<void(bool)> on_backoff_complete);

    // Observers
    [[nodiscard]] State state() const noexcept { return state_; }
    [[nodiscard]] bool is_connected() const noexcept { return state_ == State::Connected; }
    [[nodiscard]] bool is_stopped() const noexcept { return state_ == State::Stopped; }
    [[nodiscard]] bool is_home_relay() const noexcept { return is_home_relay_; }
    [[nodiscard]] bool is_established() const noexcept { return established_; }
    [[nodiscard]] const base::RelayUrl& url() const noexcept { return opts_.url; }
    [[nodiscard]] size_t queued_send_count() const noexcept { return send_queue_.size(); }
    [[nodiscard]] size_t tracked_endpoint_count() const noexcept {
        return endpoints_present_.size();
    }
    [[nodiscard]] std::optional<relay::ProtocolVersion> negotiated_version() const noexcept;
    [[nodiscard]] std::optional<relay::StatusCode> last_status() const noexcept {
        return last_status_;
    }

private:
    ActiveRelayActor(io::EventLoop& loop,
                     io::WebSocketClient& ws_client,
                     ActiveRelayActorOptions opts);

    [[nodiscard]] std::chrono::microseconds now_us() const noexcept;

    void start_dial();
    void handle_ws_open(uint64_t attempt_id, std::string_view selected_subprotocol);
    void handle_ws_binary(uint64_t attempt_id, std::span<const uint8_t> payload);
    void handle_ws_text(uint64_t attempt_id, std::string_view text);
    void handle_ws_close(uint64_t attempt_id, uint16_t code, std::string_view reason);
    void handle_ws_error(uint64_t attempt_id, std::string_view error);

    void on_handshake_complete(relay::ProtocolVersion version);
    void handle_relay_frame(const relay::RelayToClientFrame& frame, bool pong_matched);
    void record_endpoint_present(const base::EndpointId& id);
    void erase_endpoint_present(const base::EndpointId& id);
    void clear_endpoints_present();
    void flush_session_outgoing();
    void flush_send_queue_batch();

    void send_ping_now();
    void schedule_ping_interval();
    void schedule_ping_timeout();
    void reset_inactive_timer();
    void schedule_undeliverable_flush();

    void handle_connection_lost(std::shared_ptr<RelayConnectionFailure> failure,
                                bool count_as_closed);
    void schedule_backoff(int64_t delay_ms);
    void begin_graceful_close();
    void finish_stop();
    void cancel_all_timers();
    void cancel_connection_timers();
    void fail_pending_test_pings();

    io::EventLoop& loop_;
    io::WebSocketClient& ws_client_;
    ActiveRelayActorOptions opts_;
    std::shared_ptr<RelayTransportMetrics> metrics_;

    State state_ = State::Idle;
    bool is_home_relay_ = false;
    bool stop_requested_ = false;
    bool established_ = false;
    bool rate_limited_ = false;
    bool send_batch_scheduled_ = false;
    uint64_t current_attempt_id_ = 0;
    int64_t connected_at_us_ = 0;
    uint32_t fast_reconnect_streak_ = 0;

    ExponentialBackoff backoff_;
    std::unique_ptr<relay::RelayClientSession> session_;
    std::shared_ptr<io::WebSocketConnection> ws_conn_;

    std::deque<RelaySendItem> send_queue_;
    std::list<base::EndpointId> endpoints_lru_;
    std::map<base::EndpointId, std::list<base::EndpointId>::iterator> endpoints_present_;
    std::optional<base::EndpointId> last_packet_src_;
    std::optional<relay::StatusCode> last_status_;

    struct PendingTestPing {
        uint64_t id = 0;
        std::array<uint8_t, 8> payload{};
        std::function<void(bool)> callback;
        io::TimerId timeout_timer = io::kInvalidTimerId;
    };
    uint64_t next_test_ping_id_ = 1;
    std::vector<PendingTestPing> pending_test_pings_;
    std::function<void(bool)> test_backoff_complete_cb_;

    io::TimerId connect_timer_ = io::kInvalidTimerId;
    io::TimerId undeliverable_flush_timer_ = io::kInvalidTimerId;
    io::TimerId backoff_timer_ = io::kInvalidTimerId;
    io::TimerId inactive_timer_ = io::kInvalidTimerId;
    io::TimerId ping_interval_timer_ = io::kInvalidTimerId;
    io::TimerId ping_timeout_timer_ = io::kInvalidTimerId;
    io::TimerId close_timer_ = io::kInvalidTimerId;
};

}  // namespace iroh::net::relay_transport
