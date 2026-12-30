#include "iroh/net/relay_transport/active_relay_actor.hpp"

#include <openssl/rand.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <limits>
#include <utility>

namespace iroh::net::relay_transport {
namespace {

std::optional<uint16_t> parse_http_reject_status(std::string_view error) {
    constexpr std::string_view kPrefix = "WebSocket upgrade rejected with HTTP ";
    const size_t pos = error.find(kPrefix);
    if (pos == std::string_view::npos) {
        return std::nullopt;
    }
    std::string_view rest = error.substr(pos + kPrefix.size());
    uint32_t code = 0;
    auto [ptr, ec] = std::from_chars(rest.data(), rest.data() + rest.size(), code);
    if (ec != std::errc{} || code == 0 || code > 999) {
        return std::nullopt;
    }
    return static_cast<uint16_t>(code);
}

std::array<uint8_t, 8> random_ping_bytes() {
    std::array<uint8_t, 8> out{};
    if (RAND_bytes(out.data(), static_cast<int>(out.size())) != 1) {
        static std::atomic<uint64_t> seq{1};
        const uint64_t v = seq.fetch_add(1, std::memory_order_relaxed);
        out[0] = 0x02U;  // Domain tag distinguishing ActiveRelayActor fallback.
        for (size_t i = 1; i < 8; ++i) {
            out[i] = static_cast<uint8_t>((v >> ((i - 1) * 8)) & 0xFFU);
        }
    }
    return out;
}

int64_t saturating_sub_nonneg(int64_t a, int64_t b) noexcept {
    if (a <= b) {
        return 0;
    }
    if (b < 0 && a > std::numeric_limits<int64_t>::max() + b) {
        return std::numeric_limits<int64_t>::max();
    }
    return a - b;
}

uint64_t count_datagram_segments(const relay::Datagrams& d) noexcept {
    if (!d.is_batch()) {
        return 1;
    }
    const uint64_t seg = static_cast<uint64_t>(*d.segment_size);
    const uint64_t len = static_cast<uint64_t>(d.contents.size());
    if (len == 0 || seg == 0) {
        return 1;
    }
    return ((len - 1) / seg) + 1;
}

}  // namespace

// -----------------------------------------------------------------------------
// ExponentialBackoff
// -----------------------------------------------------------------------------

ExponentialBackoff::ExponentialBackoff(int64_t min_delay_ms,
                                       int64_t max_delay_ms,
                                       std::optional<uint64_t> deterministic_seed)
    : min_delay_ms_(std::max<int64_t>(1, min_delay_ms)),
      max_delay_ms_(std::max<int64_t>(min_delay_ms_, max_delay_ms)),
      current_base_ms_(min_delay_ms_) {
    if (deterministic_seed.has_value()) {
        rng_state_ = (*deterministic_seed == 0) ? 0x9e3779b97f4a7c15ULL : *deterministic_seed;
    } else {
        uint64_t seed = 0;
        if (RAND_bytes(reinterpret_cast<uint8_t*>(&seed), sizeof(seed)) != 1 || seed == 0) {
            seed = 0x9e3779b97f4a7c15ULL;
        }
        rng_state_ = seed;
    }
}

uint64_t ExponentialBackoff::next_random_u64() {
    // xorshift64* (fast, portable, zero-lock)
    uint64_t x = rng_state_;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state_ = x;
    return x * 2685821657736338717ULL;
}

int64_t ExponentialBackoff::next_delay_ms() {
    const int64_t base = current_base_ms_;
    // Add bounded random jitter in [0, base) capped to [min_delay_ms_, max_delay_ms_].
    const uint64_t span = static_cast<uint64_t>(std::max<int64_t>(1, base));
    const int64_t jitter = static_cast<int64_t>(next_random_u64() % span);
    const int64_t sum = (base > std::numeric_limits<int64_t>::max() - jitter)
                            ? std::numeric_limits<int64_t>::max()
                            : (base + jitter);
    const int64_t delay = std::clamp(sum, min_delay_ms_, max_delay_ms_);

    if (current_base_ms_ < max_delay_ms_) {
        const int64_t doubled = (current_base_ms_ > std::numeric_limits<int64_t>::max() / 2)
                                    ? std::numeric_limits<int64_t>::max()
                                    : (current_base_ms_ * 2);
        current_base_ms_ = std::min(max_delay_ms_, doubled);
    }
    ++attempts_;
    return delay;
}

void ExponentialBackoff::reset() noexcept {
    current_base_ms_ = min_delay_ms_;
    attempts_ = 0;
}

// -----------------------------------------------------------------------------
// ActiveRelayActor
// -----------------------------------------------------------------------------

std::shared_ptr<ActiveRelayActor> ActiveRelayActor::create(io::EventLoop& loop,
                                                           io::WebSocketClient& ws_client,
                                                           ActiveRelayActorOptions opts) {
    return std::shared_ptr<ActiveRelayActor>(
        new ActiveRelayActor(loop, ws_client, std::move(opts)));
}

ActiveRelayActor::ActiveRelayActor(io::EventLoop& loop,
                                   io::WebSocketClient& ws_client,
                                   ActiveRelayActorOptions opts)
    : loop_(loop),
      ws_client_(ws_client),
      opts_(std::move(opts)),
      metrics_(opts_.metrics ? opts_.metrics : std::make_shared<RelayTransportMetrics>()),
      is_home_relay_(opts_.is_home_relay),
      backoff_(kBackoffMinDelayMs, kBackoffMaxDelayMs, opts_.backoff_seed) {}

ActiveRelayActor::~ActiveRelayActor() {
    cancel_all_timers();
    if (ws_conn_) {
        auto conn = std::move(ws_conn_);
        conn->close(1000, "destroyed");
    }
}

std::chrono::microseconds ActiveRelayActor::now_us() const noexcept {
    return std::chrono::microseconds(loop_.now_monotonic_us());
}

void ActiveRelayActor::start() {
    auto self = shared_from_this();
    if (state_ != State::Idle) {
        return;
    }
    reset_inactive_timer();
    start_dial();
}

void ActiveRelayActor::stop() {
    auto self = shared_from_this();
    stop_requested_ = true;
    if (state_ == State::Stopped || state_ == State::Closing) {
        return;
    }
    if (test_backoff_complete_cb_) {
        auto cb = std::move(test_backoff_complete_cb_);
        cb(false);
        if (state_ == State::Stopped || state_ == State::Closing) {
            return;
        }
    }
    begin_graceful_close();
}

void ActiveRelayActor::abort() {
    auto self = shared_from_this();
    stop_requested_ = true;
    if (state_ == State::Stopped) {
        return;
    }
    if (state_ == State::Connected) {
        ++metrics_->relay_conns_closed;
    }
    cancel_all_timers();
    state_ = State::Closing;
    if (test_backoff_complete_cb_) {
        auto cb = std::move(test_backoff_complete_cb_);
        cb(false);
        if (state_ == State::Stopped) {
            return;
        }
    }
    if (ws_conn_) {
        auto conn = std::move(ws_conn_);
        conn->close(1000, "aborted");
    }
    finish_stop();
}

bool ActiveRelayActor::try_send_datagram(RelaySendItem item) {
    auto self = shared_from_this();
    if (state_ == State::Stopped || state_ == State::Closing || stop_requested_) {
        return false;
    }
    if (send_queue_.size() >= kActiveRelaySendQueueCapacity) {
        metrics_->send_relay_queue_full += count_datagram_segments(item.datagrams);
        return false;
    }

    reset_inactive_timer();
    send_queue_.push_back(std::move(item));

    if (state_ == State::Connected) {
        flush_send_queue_batch();
    } else if (undeliverable_flush_timer_ == io::kInvalidTimerId) {
        schedule_undeliverable_flush();
    }
    return true;
}

bool ActiveRelayActor::has_endpoint_route(const base::EndpointId& peer) const noexcept {
    if (state_ != State::Connected) {
        return false;
    }
    if (last_packet_src_.has_value() && *last_packet_src_ == peer) {
        return true;
    }
    return endpoints_present_.find(peer) != endpoints_present_.end();
}

void ActiveRelayActor::query_endpoint_route(const base::EndpointId& peer,
                                            std::function<void(bool)> callback) {
    if (!callback) {
        return;
    }
    std::weak_ptr<ActiveRelayActor> weak = weak_from_this();
    loop_.post([weak, peer, cb = std::move(callback)]() mutable {
        bool has_route = false;
        if (auto self = weak.lock()) {
            has_route = self->has_endpoint_route(peer);
        }
        cb(has_route);
    });
}

void ActiveRelayActor::set_home_relay(bool is_home) {
    auto self = shared_from_this();
    is_home_relay_ = is_home;
    if (is_home_relay_ && state_ == State::Connected) {
        opts_.my_relay.set_status(opts_.url, RelayConnectionState::connected());
    }
    if (!is_home_relay_ && inactive_timer_ == io::kInvalidTimerId && state_ != State::Stopped &&
        state_ != State::Closing) {
        reset_inactive_timer();
    }
}

void ActiveRelayActor::check_connection(bool force_reconnect) {
    auto self = shared_from_this();
    if (state_ != State::Connected) {
        return;
    }
    if (force_reconnect) {
        handle_connection_lost(RelayConnectionFailure::other("Local IP no longer valid"),
                               /*count_as_closed=*/true);
        return;
    }
    send_ping_now();
}

void ActiveRelayActor::ping_server(std::function<void(bool)> callback) {
    auto self = shared_from_this();
    if (!callback) {
        return;
    }
    if (state_ != State::Connected || !session_ ||
        pending_test_pings_.size() >= kMaxPendingTestPings) {
        loop_.post([cb = std::move(callback)]() mutable { cb(false); });
        return;
    }
    const auto payload = random_ping_bytes();
    auto res = session_->send_frame(relay::ClientToRelayFrame::make_ping(payload));
    if (res.is_err()) {
        loop_.post([cb = std::move(callback)]() mutable { cb(false); });
        return;
    }
    const uint64_t ping_id = next_test_ping_id_++;
    const int64_t timeout_ms = std::max<int64_t>(1, opts_.ping_timeout.count());
    std::weak_ptr<ActiveRelayActor> weak = weak_from_this();
    io::TimerId timer_id = loop_.schedule_after(timeout_ms, [weak, ping_id]() {
        auto actor = weak.lock();
        if (!actor) {
            return;
        }
        std::function<void(bool)> expired_cb;
        for (auto it = actor->pending_test_pings_.begin();
             it != actor->pending_test_pings_.end(); ++it) {
            if (it->id == ping_id) {
                expired_cb = std::move(it->callback);
                actor->pending_test_pings_.erase(it);
                break;
            }
        }
        if (expired_cb) {
            expired_cb(false);
        }
    });
    pending_test_pings_.push_back(PendingTestPing{ping_id, payload, std::move(callback), timer_id});
    flush_session_outgoing();
}

void ActiveRelayActor::enter_backoff_for_test(int64_t delay_ms,
                                              std::function<void(bool)> on_backoff_complete) {
    cancel_connection_timers();
    state_ = State::Backoff;
    test_backoff_complete_cb_ = std::move(on_backoff_complete);
    if (inactive_timer_ == io::kInvalidTimerId) {
        reset_inactive_timer();
    }
    std::weak_ptr<ActiveRelayActor> weak = weak_from_this();
    backoff_timer_ = loop_.schedule_after(delay_ms, [weak]() {
        auto self = weak.lock();
        if (!self) {
            return;
        }
        self->backoff_timer_ = io::kInvalidTimerId;
        if (self->state_ != State::Backoff) {
            return;
        }
        if (self->test_backoff_complete_cb_) {
            auto cb = std::move(self->test_backoff_complete_cb_);
            cb(true);
        }
    });
}

std::optional<relay::ProtocolVersion> ActiveRelayActor::negotiated_version() const noexcept {
    if (!session_) {
        return std::nullopt;
    }
    return session_->negotiated_version();
}

void ActiveRelayActor::start_dial() {
    if (stop_requested_ || state_ == State::Stopped || state_ == State::Closing) {
        return;
    }

    cancel_connection_timers();
    ++current_attempt_id_;
    const uint64_t attempt_id = current_attempt_id_;

    established_ = false;
    rate_limited_ = false;
    clear_endpoints_present();
    state_ = State::Dialing;
    opts_.my_relay.set_status(opts_.url, RelayConnectionState::connecting());
    if (stop_requested_ || state_ != State::Dialing || attempt_id != current_attempt_id_) {
        return;
    }

    relay::RelayClientConfig session_cfg{
        .relay_url = opts_.url,
        .secret_key = opts_.secret_key,
        .min_protocol_version = opts_.min_protocol_version,
        .auth_token = opts_.auth_token,
        .use_query_auth_token = opts_.use_query_token,
        .key_cache_capacity = opts_.key_cache_capacity,
        .ping_timeout = opts_.ping_timeout,
        .auto_reply_pings = true,
    };
    session_ = std::make_unique<relay::RelayClientSession>(std::move(session_cfg));

    auto req_res = session_->build_connect_request();
    if (req_res.is_err()) {
        ++metrics_->relay_conns_failed;
        handle_connection_lost(RelayConnectionFailure::from_connect_error(req_res.error()),
                               /*count_as_closed=*/false);
        return;
    }
    const relay::ConnectRequest& req = req_res.value();

    io::WsConnectOptions ws_opts{};
    ws_opts.url = req.ws_url;
    ws_opts.subprotocols = req.offered_subprotocols;
    if (req.authorization_header.has_value()) {
        ws_opts.extra_headers.push_back(
            io::HttpHeader{"Authorization", *req.authorization_header});
    }
    if (req.client_auth_header.has_value()) {
        ws_opts.extra_headers.push_back(
            io::HttpHeader{std::string(relay::CLIENT_AUTH_HEADER), *req.client_auth_header});
    }
    ws_opts.timeout_ms = kConnectTimeoutMs;
    ws_opts.max_message_size = req.max_ws_frame_size;
    ws_opts.insecure_skip_verify = opts_.insecure_skip_verify;
    ws_opts.block_private_ips = opts_.block_private_ips;

    std::weak_ptr<ActiveRelayActor> weak = weak_from_this();
    connect_timer_ = loop_.schedule_after(kConnectTimeoutMs, [weak, attempt_id]() {
        auto self = weak.lock();
        if (!self || self->current_attempt_id_ != attempt_id || self->state_ != State::Dialing) {
            return;
        }
        self->connect_timer_ = io::kInvalidTimerId;
        ++self->metrics_->relay_conns_failed;
        self->handle_connection_lost(
            RelayConnectionFailure::other("Timeout trying to establish relay connection"),
            /*count_as_closed=*/false);
    });

    if (!send_queue_.empty() && undeliverable_flush_timer_ == io::kInvalidTimerId) {
        schedule_undeliverable_flush();
    }

    io::WsCallbacks cbs{};
    cbs.on_open = [weak, attempt_id](std::string_view proto) {
        if (auto self = weak.lock()) {
            self->handle_ws_open(attempt_id, proto);
        }
    };
    cbs.on_binary = [weak, attempt_id](std::span<const uint8_t> payload) {
        if (auto self = weak.lock()) {
            self->handle_ws_binary(attempt_id, payload);
        }
    };
    cbs.on_text = [weak, attempt_id](std::string_view text) {
        if (auto self = weak.lock()) {
            self->handle_ws_text(attempt_id, text);
        }
    };
    cbs.on_close = [weak, attempt_id](uint16_t code, std::string_view reason) {
        if (auto self = weak.lock()) {
            self->handle_ws_close(attempt_id, code, reason);
        }
    };
    cbs.on_error = [weak, attempt_id](std::string_view err) {
        if (auto self = weak.lock()) {
            self->handle_ws_error(attempt_id, err);
        }
    };

    auto conn = ws_client_.connect(std::move(ws_opts), std::move(cbs));
    if (attempt_id != current_attempt_id_ ||
        (state_ != State::Dialing && state_ != State::Connected)) {
        if (conn) {
            conn->close(1000, "superseded");
        }
        return;
    }
    ws_conn_ = std::move(conn);
    flush_session_outgoing();
    if (attempt_id == current_attempt_id_ && state_ == State::Connected) {
        flush_send_queue_batch();
    }
}

void ActiveRelayActor::handle_ws_open(uint64_t attempt_id, std::string_view selected_subprotocol) {
    if (attempt_id != current_attempt_id_ || state_ != State::Dialing || !session_) {
        return;
    }
    std::optional<std::string_view> proto =
        selected_subprotocol.empty() ? std::nullopt
                                     : std::optional<std::string_view>(selected_subprotocol);
    auto open_res = session_->on_websocket_open(proto);
    if (open_res.is_err()) {
        ++metrics_->relay_conns_failed;
        handle_connection_lost(RelayConnectionFailure::from_connect_error(open_res.error()),
                               /*count_as_closed=*/false);
        return;
    }
}

void ActiveRelayActor::handle_ws_binary(uint64_t attempt_id, std::span<const uint8_t> payload) {
    if (attempt_id != current_attempt_id_ || !session_) {
        return;
    }
    if (state_ != State::Dialing && state_ != State::Connected) {
        return;
    }

    const bool was_connected = (state_ == State::Connected);
    const uint64_t prev_matched_pongs = session_->ping_tracker().matched_pongs();
    auto res = session_->on_binary_message(payload, now_us());
    const bool pong_matched = session_ && (session_->ping_tracker().matched_pongs() > prev_matched_pongs);
    flush_session_outgoing();
    if (attempt_id != current_attempt_id_ || !session_) {
        return;
    }

    if (res.is_err()) {
        if (!was_connected) {
            ++metrics_->relay_conns_failed;
        }
        handle_connection_lost(RelayConnectionFailure::from_connect_error(res.error()),
                               /*count_as_closed=*/was_connected);
        return;
    }

    auto events = session_->drain_events();
    for (const auto& ev : events) {
        if (attempt_id != current_attempt_id_ || state_ == State::Stopped ||
            state_ == State::Closing) {
            break;
        }
        if (const auto* done = std::get_if<relay::SessionEvent::HandshakeComplete>(&ev.data)) {
            on_handshake_complete(done->protocol_version);
        } else if (const auto* rx = std::get_if<relay::SessionEvent::FrameReceived>(&ev.data)) {
            schedule_ping_interval();
            handle_relay_frame(rx->frame, pong_matched);
        } else if (const auto* closed = std::get_if<relay::SessionEvent::Closed>(&ev.data)) {
            auto failure = closed->error.has_value()
                               ? RelayConnectionFailure::from_connect_error(*closed->error)
                               : RelayConnectionFailure::other(closed->reason);
            if (!was_connected && state_ == State::Dialing) {
                ++metrics_->relay_conns_failed;
            }
            handle_connection_lost(std::move(failure),
                                   /*count_as_closed=*/state_ == State::Connected);
            break;
        }
    }
}

void ActiveRelayActor::handle_ws_text(uint64_t attempt_id, std::string_view text) {
    if (attempt_id != current_attempt_id_ || !session_) {
        return;
    }
    if (state_ != State::Dialing && state_ != State::Connected) {
        return;
    }
    const bool was_connected = (state_ == State::Connected);
    const auto err = session_->on_text_message(text);
    if (!was_connected) {
        ++metrics_->relay_conns_failed;
    }
    handle_connection_lost(RelayConnectionFailure::from_connect_error(err),
                           /*count_as_closed=*/was_connected);
}

void ActiveRelayActor::handle_ws_close(uint64_t attempt_id,
                                       uint16_t /*code*/,
                                       std::string_view reason) {
    if (attempt_id != current_attempt_id_) {
        return;
    }
    if (state_ == State::Closing) {
        finish_stop();
        return;
    }
    if (state_ != State::Dialing && state_ != State::Connected) {
        return;
    }
    const bool was_connected = (state_ == State::Connected);
    if (!was_connected) {
        ++metrics_->relay_conns_failed;
    }
    std::string msg = reason.empty() ? "Stream closed by server" : std::string(reason);
    handle_connection_lost(RelayConnectionFailure::other(std::move(msg)),
                           /*count_as_closed=*/was_connected);
}

void ActiveRelayActor::handle_ws_error(uint64_t attempt_id, std::string_view error) {
    if (attempt_id != current_attempt_id_) {
        return;
    }
    if (state_ == State::Closing) {
        finish_stop();
        return;
    }
    if (state_ != State::Dialing && state_ != State::Connected) {
        return;
    }

    const bool was_connected = (state_ == State::Connected);
    if (!was_connected) {
        ++metrics_->relay_conns_failed;
    }

    std::shared_ptr<RelayConnectionFailure> failure;
    if (!was_connected && session_) {
        if (auto http_status = parse_http_reject_status(error)) {
            const auto err = session_->on_upgrade_rejected(*http_status);
            failure = RelayConnectionFailure::from_connect_error(err);
        }
    }
    if (!failure) {
        failure = RelayConnectionFailure::other(std::string(error));
    }
    handle_connection_lost(std::move(failure), /*count_as_closed=*/was_connected);
}

void ActiveRelayActor::on_handshake_complete(relay::ProtocolVersion /*version*/) {
    if (connect_timer_ != io::kInvalidTimerId) {
        loop_.cancel_timer(connect_timer_);
        connect_timer_ = io::kInvalidTimerId;
    }
    if (undeliverable_flush_timer_ != io::kInvalidTimerId) {
        loop_.cancel_timer(undeliverable_flush_timer_);
        undeliverable_flush_timer_ = io::kInvalidTimerId;
    }

    state_ = State::Connected;
    connected_at_us_ = now_us().count();
    ++metrics_->relay_conns_success;
    opts_.my_relay.set_status(opts_.url, RelayConnectionState::connected());

    // Immediate first ping on connect, then every kPingIntervalMs (15s).
    send_ping_now();
    schedule_ping_interval();

    flush_send_queue_batch();
}

void ActiveRelayActor::record_endpoint_present(const base::EndpointId& id) {
    last_packet_src_ = id;
    auto it = endpoints_present_.find(id);
    if (it != endpoints_present_.end()) {
        endpoints_lru_.splice(endpoints_lru_.begin(), endpoints_lru_, it->second);
        return;
    }
    if (endpoints_present_.size() >= kMaxTrackedEndpointsPerRelay && !endpoints_lru_.empty()) {
        const base::EndpointId victim = endpoints_lru_.back();
        endpoints_lru_.pop_back();
        endpoints_present_.erase(victim);
        if (last_packet_src_.has_value() && *last_packet_src_ == victim) {
            last_packet_src_.reset();
        }
    }
    endpoints_lru_.push_front(id);
    struct LruRollback {
        std::list<base::EndpointId>& list;
        bool committed = false;
        ~LruRollback() {
            if (!committed) {
                list.pop_front();
            }
        }
    } rollback{endpoints_lru_};
    auto [ins_it, inserted] = endpoints_present_.emplace(id, endpoints_lru_.begin());
    (void)ins_it;
    if (inserted) {
        rollback.committed = true;
    }
}

void ActiveRelayActor::erase_endpoint_present(const base::EndpointId& id) {
    auto it = endpoints_present_.find(id);
    if (it != endpoints_present_.end()) {
        endpoints_lru_.erase(it->second);
        endpoints_present_.erase(it);
    }
    if (last_packet_src_.has_value() && *last_packet_src_ == id) {
        last_packet_src_.reset();
    }
}

void ActiveRelayActor::clear_endpoints_present() {
    endpoints_present_.clear();
    endpoints_lru_.clear();
    last_packet_src_.reset();
}

void ActiveRelayActor::handle_relay_frame(const relay::RelayToClientFrame& frame,
                                          bool pong_matched) {
    if (const auto* d = std::get_if<relay::RelayToClientFrame::DatagramsMsg>(&frame.body)) {
        // Empty datagrams cannot carry a QUIC packet; do not learn routes from them.
        if (!d->datagrams.contents.empty()) {
            record_endpoint_present(d->remote_endpoint_id);
        }
        ++metrics_->recv_relay_packets;
        auto cb = opts_.callbacks.on_recv_datagram;
        if (cb) {
            cb(RelayRecvDatagram{opts_.url, d->remote_endpoint_id, d->datagrams});
        }
    } else if (const auto* gone =
                   std::get_if<relay::RelayToClientFrame::EndpointGoneMsg>(&frame.body)) {
        erase_endpoint_present(gone->endpoint_id);
        auto cb = opts_.callbacks.on_endpoint_gone;
        if (cb) {
            cb(opts_.url, gone->endpoint_id);
        }
    } else if (std::holds_alternative<relay::RelayToClientFrame::PingMsg>(frame.body)) {
        // Auto-replied by RelayClientSession (`auto_reply_pings = true`) and already flushed.
    } else if (const auto* pong = std::get_if<relay::RelayToClientFrame::PongMsg>(&frame.body)) {
        // Only mark the connection established when Pong actually matched our tracked Ping.
        if (pong_matched) {
            established_ = true;
            if (saturating_sub_nonneg(now_us().count(), connected_at_us_) >=
                kMinEstablishedDurationMs * 1'000) {
                fast_reconnect_streak_ = 0;
            }
            if (session_ && !session_->ping_tracker().has_pending_ping() &&
                ping_timeout_timer_ != io::kInvalidTimerId) {
                loop_.cancel_timer(ping_timeout_timer_);
                ping_timeout_timer_ = io::kInvalidTimerId;
            }
        }
        // Satisfy any matching test ping waiter.
        std::vector<std::function<void(bool)>> matched;
        for (auto it = pending_test_pings_.begin(); it != pending_test_pings_.end();) {
            if (it->payload == pong->payload) {
                if (it->timeout_timer != io::kInvalidTimerId) {
                    loop_.cancel_timer(it->timeout_timer);
                }
                matched.push_back(std::move(it->callback));
                it = pending_test_pings_.erase(it);
            } else {
                ++it;
            }
        }
        for (auto& cb : matched) {
            if (cb) {
                cb(true);
            }
        }
    } else if (const auto* st = std::get_if<relay::RelayToClientFrame::StatusMsg>(&frame.body)) {
        last_status_ = st->status;
        if (st->status.is_rate_limited() && !rate_limited_) {
            rate_limited_ = true;
            ++metrics_->relay_conns_ratelimited;
        }
        auto cb = opts_.callbacks.on_status;
        if (cb) {
            cb(opts_.url, st->status);
        }
    } else if (const auto* r =
                   std::get_if<relay::RelayToClientFrame::RestartingMsg>(&frame.body)) {
        auto cb = opts_.callbacks.on_restarting;
        if (cb) {
            cb(opts_.url, r->reconnect_in, r->try_for);
        }
    } else if (const auto* h = std::get_if<relay::RelayToClientFrame::HealthMsg>(&frame.body)) {
        auto cb = opts_.callbacks.on_health;
        if (cb) {
            cb(opts_.url, h->problem);
        }
    }
}

void ActiveRelayActor::flush_session_outgoing() {
    if (!session_ || !ws_conn_) {
        return;
    }
    const uint64_t attempt_id = current_attempt_id_;
    while (auto frame = session_->pop_outgoing()) {
        if (!ws_conn_->send_binary(*frame)) {
            if (attempt_id == current_attempt_id_ &&
                (state_ == State::Dialing || state_ == State::Connected)) {
                const bool was_connected = (state_ == State::Connected);
                if (!was_connected) {
                    ++metrics_->relay_conns_failed;
                }
                handle_connection_lost(RelayConnectionFailure::other("WebSocket send failed"),
                                       /*count_as_closed=*/was_connected);
            }
            return;
        }
        if (attempt_id != current_attempt_id_ || !session_ || !ws_conn_) {
            return;
        }
    }
}

void ActiveRelayActor::flush_send_queue_batch() {
    if (state_ != State::Connected || !session_ || !ws_conn_ || send_queue_.empty()) {
        return;
    }

    const uint64_t attempt_id = current_attempt_id_;
    size_t sent_in_batch = 0;
    while (sent_in_batch < kSendDatagramBatchSize && !send_queue_.empty()) {
        RelaySendItem item = std::move(send_queue_.front());
        send_queue_.pop_front();

        const size_t payload_bytes = item.datagrams.contents.size();
        auto res = session_->send_datagrams(item.remote_endpoint, item.datagrams);
        if (res.is_ok()) {
            metrics_->send_relay_bytes += payload_bytes;
            flush_session_outgoing();
            if (attempt_id != current_attempt_id_ || state_ != State::Connected) {
                return;
            }
        }
        ++sent_in_batch;
    }

    if (!send_queue_.empty() && !send_batch_scheduled_) {
        send_batch_scheduled_ = true;
        std::weak_ptr<ActiveRelayActor> weak = weak_from_this();
        loop_.post([weak]() {
            if (auto self = weak.lock()) {
                self->send_batch_scheduled_ = false;
                self->flush_send_queue_batch();
            }
        });
    }
}

void ActiveRelayActor::send_ping_now() {
    if (state_ != State::Connected || !session_) {
        return;
    }
    if (session_->ping_tracker().has_pending_ping()) {
        return;
    }
    auto res = session_->send_ping(now_us());
    if (res.is_ok()) {
        flush_session_outgoing();
        schedule_ping_timeout();
    }
}

void ActiveRelayActor::schedule_ping_interval() {
    if (ping_interval_timer_ != io::kInvalidTimerId) {
        loop_.cancel_timer(ping_interval_timer_);
        ping_interval_timer_ = io::kInvalidTimerId;
    }
    if (state_ != State::Connected) {
        return;
    }
    const uint64_t attempt_id = current_attempt_id_;
    std::weak_ptr<ActiveRelayActor> weak = weak_from_this();
    ping_interval_timer_ = loop_.schedule_after(kPingIntervalMs, [weak, attempt_id]() {
        auto self = weak.lock();
        if (!self || self->current_attempt_id_ != attempt_id || self->state_ != State::Connected) {
            return;
        }
        self->ping_interval_timer_ = io::kInvalidTimerId;
        self->send_ping_now();
        self->schedule_ping_interval();
    });
}

void ActiveRelayActor::schedule_ping_timeout() {
    if (ping_timeout_timer_ != io::kInvalidTimerId) {
        loop_.cancel_timer(ping_timeout_timer_);
        ping_timeout_timer_ = io::kInvalidTimerId;
    }
    if (state_ != State::Connected || !session_) {
        return;
    }
    const auto deadline = session_->ping_tracker().deadline();
    if (!deadline.has_value()) {
        return;
    }
    const auto now = now_us();
    const int64_t rem_us = saturating_sub_nonneg(deadline->count(), now.count());
    const int64_t delay_ms = (rem_us == 0) ? 0 : (((rem_us - 1) / 1000) + 1);

    const uint64_t attempt_id = current_attempt_id_;
    std::weak_ptr<ActiveRelayActor> weak = weak_from_this();
    ping_timeout_timer_ = loop_.schedule_after(delay_ms, [weak, attempt_id]() {
        auto self = weak.lock();
        if (!self || self->current_attempt_id_ != attempt_id || self->state_ != State::Connected ||
            !self->session_) {
            return;
        }
        self->ping_timeout_timer_ = io::kInvalidTimerId;
        if (self->session_->check_ping_timeout(self->now_us())) {
            self->handle_connection_lost(RelayConnectionFailure::other("Ping timeout"),
                                         /*count_as_closed=*/true);
        }
    });
}

void ActiveRelayActor::reset_inactive_timer() {
    if (inactive_timer_ != io::kInvalidTimerId) {
        loop_.cancel_timer(inactive_timer_);
        inactive_timer_ = io::kInvalidTimerId;
    }
    if (state_ == State::Stopped || state_ == State::Closing) {
        return;
    }
    std::weak_ptr<ActiveRelayActor> weak = weak_from_this();
    inactive_timer_ = loop_.schedule_after(kRelayInactiveCleanupTimeMs, [weak]() {
        auto self = weak.lock();
        if (!self) {
            return;
        }
        self->inactive_timer_ = io::kInvalidTimerId;
        if (self->state_ == State::Stopped || self->state_ == State::Closing) {
            return;
        }
        if (self->is_home_relay_) {
            // Home relay never exits on inactivity.
            return;
        }
        if (self->test_backoff_complete_cb_) {
            auto cb = std::move(self->test_backoff_complete_cb_);
            cb(false);
        }
        self->begin_graceful_close();
    });
}

void ActiveRelayActor::schedule_undeliverable_flush() {
    if (undeliverable_flush_timer_ != io::kInvalidTimerId) {
        loop_.cancel_timer(undeliverable_flush_timer_);
        undeliverable_flush_timer_ = io::kInvalidTimerId;
    }
    if (state_ == State::Connected || state_ == State::Stopped || state_ == State::Closing) {
        return;
    }
    std::weak_ptr<ActiveRelayActor> weak = weak_from_this();
    undeliverable_flush_timer_ = loop_.schedule_after(kUndeliverableDatagramTimeoutMs, [weak]() {
        auto self = weak.lock();
        if (!self) {
            return;
        }
        self->undeliverable_flush_timer_ = io::kInvalidTimerId;
        if (self->state_ == State::Connected || self->state_ == State::Stopped ||
            self->state_ == State::Closing) {
            return;
        }
        if (!self->send_queue_.empty()) {
            self->send_queue_.clear();
            self->reset_inactive_timer();
        }
    });
}

void ActiveRelayActor::handle_connection_lost(std::shared_ptr<RelayConnectionFailure> failure,
                                              bool count_as_closed) {
    auto self = shared_from_this();
    if (state_ == State::Stopped || state_ == State::Closing) {
        return;
    }

    const bool was_established = established_;
    cancel_connection_timers();
    ++current_attempt_id_;  // Invalidate any late callbacks from the old WS connection.

    if (count_as_closed) {
        ++metrics_->relay_conns_closed;
    }
    if (ws_conn_) {
        auto conn = std::move(ws_conn_);
        conn->close(1000, "reconnect");
    }
    session_.reset();
    established_ = false;
    rate_limited_ = false;
    clear_endpoints_present();
    // Transition out of Connected/Dialing BEFORE firing external callbacks so watchers
    // cannot re-enter handle_connection_lost() or observe stale is_connected() == true.
    state_ = State::Backoff;
    fail_pending_test_pings();
    if (state_ == State::Stopped) {
        return;
    }

    opts_.my_relay.set_status(opts_.url, RelayConnectionState::disconnected(std::move(failure)));

    if (stop_requested_ || state_ == State::Stopped || state_ == State::Closing) {
        if (state_ != State::Stopped) {
            finish_stop();
        }
        return;
    }

    const bool long_lived =
        saturating_sub_nonneg(now_us().count(), connected_at_us_) >=
        kMinEstablishedDurationMs * 1'000;
    if (was_established && (long_lived || fast_reconnect_streak_ == 0)) {
        if (long_lived) {
            fast_reconnect_streak_ = 0;
        } else {
            ++fast_reconnect_streak_;
        }
        // Connection lasted long enough (or first drop after a matched Pong): reset backoff.
        backoff_.reset();
        state_ = State::Backoff;
        std::weak_ptr<ActiveRelayActor> weak = weak_from_this();
        loop_.post([weak]() {
            if (auto self = weak.lock()) {
                if (self->state_ == State::Backoff && !self->stop_requested_) {
                    self->start_dial();
                }
            }
        });
    } else {
        if (was_established) {
            ++fast_reconnect_streak_;
        }
        schedule_backoff(backoff_.next_delay_ms());
    }
}

void ActiveRelayActor::schedule_backoff(int64_t delay_ms) {
    state_ = State::Backoff;
    if (backoff_timer_ != io::kInvalidTimerId) {
        loop_.cancel_timer(backoff_timer_);
        backoff_timer_ = io::kInvalidTimerId;
    }
    std::weak_ptr<ActiveRelayActor> weak = weak_from_this();
    backoff_timer_ = loop_.schedule_after(delay_ms, [weak]() {
        auto self = weak.lock();
        if (!self) {
            return;
        }
        self->backoff_timer_ = io::kInvalidTimerId;
        if (self->state_ != State::Backoff || self->stop_requested_) {
            return;
        }
        self->start_dial();
    });
}

void ActiveRelayActor::begin_graceful_close() {
    auto self = shared_from_this();
    if (state_ == State::Stopped || state_ == State::Closing) {
        return;
    }
    const bool was_connected = (state_ == State::Connected);
    cancel_all_timers();
    clear_endpoints_present();

    if (was_connected) {
        // Transition state and account for the closed connection BEFORE firing callbacks.
        ++metrics_->relay_conns_closed;
        state_ = State::Closing;
        fail_pending_test_pings();
        if (state_ == State::Stopped) {
            return;
        }
        if (ws_conn_ && ws_conn_->is_open()) {
            std::weak_ptr<ActiveRelayActor> weak = weak_from_this();
            close_timer_ = loop_.schedule_after(kCloseTimeoutMs, [weak]() {
                if (auto actor = weak.lock()) {
                    actor->close_timer_ = io::kInvalidTimerId;
                    if (actor->state_ == State::Closing) {
                        actor->finish_stop();
                    }
                }
            });
            auto conn = ws_conn_;
            conn->close(1000, "closed");
            if (state_ == State::Closing && (!ws_conn_ || !ws_conn_->is_open())) {
                finish_stop();
            }
            return;
        }
    } else if (ws_conn_) {
        ++current_attempt_id_;
        auto conn = std::move(ws_conn_);
        conn->close(1000, "closed");
    }

    finish_stop();
}

void ActiveRelayActor::finish_stop() {
    if (state_ == State::Stopped) {
        return;
    }
    auto self = shared_from_this();
    state_ = State::Stopped;
    cancel_all_timers();
    ++current_attempt_id_;
    if (ws_conn_) {
        auto conn = std::move(ws_conn_);
        conn->close(1000, "stopped");
    }
    session_.reset();
    send_queue_.clear();
    clear_endpoints_present();
    fail_pending_test_pings();
    if (is_home_relay_) {
        opts_.my_relay.set_status(
            opts_.url,
            RelayConnectionState::disconnected(
                RelayConnectionFailure::other("Relay actor stopped")));
    }

    auto on_exit = opts_.callbacks.on_exit;
    if (on_exit) {
        on_exit(opts_.url);
    }
}

void ActiveRelayActor::cancel_connection_timers() {
    auto cancel = [this](io::TimerId& id) {
        if (id != io::kInvalidTimerId) {
            loop_.cancel_timer(id);
            id = io::kInvalidTimerId;
        }
    };
    cancel(connect_timer_);
    cancel(backoff_timer_);
    cancel(ping_interval_timer_);
    cancel(ping_timeout_timer_);
}

void ActiveRelayActor::cancel_all_timers() {
    cancel_connection_timers();
    auto cancel = [this](io::TimerId& id) {
        if (id != io::kInvalidTimerId) {
            loop_.cancel_timer(id);
            id = io::kInvalidTimerId;
        }
    };
    cancel(undeliverable_flush_timer_);
    cancel(inactive_timer_);
    cancel(close_timer_);
    for (auto& item : pending_test_pings_) {
        cancel(item.timeout_timer);
    }
}

void ActiveRelayActor::fail_pending_test_pings() {
    if (pending_test_pings_.empty()) {
        return;
    }
    auto pending = std::move(pending_test_pings_);
    pending_test_pings_.clear();
    for (auto& item : pending) {
        if (item.timeout_timer != io::kInvalidTimerId) {
            loop_.cancel_timer(item.timeout_timer);
            item.timeout_timer = io::kInvalidTimerId;
        }
    }
    for (auto& item : pending) {
        if (item.callback) {
            item.callback(false);
        }
    }
}

}  // namespace iroh::net::relay_transport
