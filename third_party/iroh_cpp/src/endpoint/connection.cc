#include "iroh/endpoint/connection.hpp"

#include <algorithm>
#include <utility>

#include "src/endpoint/internal.hpp"

namespace iroh::endpoint {
namespace detail {

namespace {

constexpr size_t kMaxCachedStoppedStreams = 256;
constexpr size_t kMaxInitialReadExactReserve = 65536;

quic::StreamError make_closed_stream_error(const ConnectionShared& shared) {
    return quic::StreamError{
        quic::StreamErrorKind::ConnectionClosed,
        shared.close_reason.error_code,
        shared.close_reason.reason.empty() ? "Connection closed" : shared.close_reason.reason,
    };
}

bool is_quic_conn_closing_or_closed(const quic::QuicConnection* qc) {
    if (!qc) {
        return true;
    }
    const auto st = qc->state();
    return st == quic::ConnectionState::Closing || st == quic::ConnectionState::Draining ||
           st == quic::ConnectionState::Closed;
}

}  // namespace

quic::QuicConnection* ConnectionShared::find_quic_conn(
    std::shared_ptr<EndpointCore>& out_core) const {
    out_core = core.lock();
    if (!out_core || !out_core->quic_endpoint) {
        return nullptr;
    }
    return out_core->quic_endpoint->find_connection(stable_id);
}

void ConnectionShared::refresh_cached_info(quic::QuicConnection* qc) {
    if (!qc) {
        return;
    }
    if (auto rid = qc->remote_id(); rid.has_value()) {
        remote_id = rid;
    }
    if (auto a = qc->alpn(); !a.empty()) {
        alpn = std::move(a);
    }
    if (auto g = qc->negotiated_group(); !g.empty()) {
        negotiated_group = std::move(g);
    }
    if (auto v = qc->tls_version(); !v.empty()) {
        tls_version = std::move(v);
    }
    if (auto c = qc->cipher_name(); !c.empty()) {
        cipher_name = std::move(c);
    }
    is_0rtt_attempted = qc->is_0rtt_attempted();
    is_0rtt_accepted = qc->is_0rtt_accepted();
}

void ConnectionShared::init_write_queue_limits(const quic::QuicTransportConfig& cfg) {
    max_pending_write_ops_per_stream = cfg.max_pending_write_ops_per_stream;
    max_pending_write_bytes_per_stream = cfg.effective_max_pending_write_bytes_per_stream();
    max_pending_write_bytes_per_connection = cfg.effective_max_pending_write_bytes_per_connection();
}

void ConnectionShared::release_pending_write_bytes(StreamWaiterState& st, size_t n) noexcept {
    st.pending_write_bytes = (st.pending_write_bytes >= n) ? (st.pending_write_bytes - n) : 0;
    total_pending_write_bytes =
        (total_pending_write_bytes >= n) ? (total_pending_write_bytes - n) : 0;
}

bool ConnectionShared::verify_claimed_peer_id(const std::shared_ptr<EndpointCore>& c,
                                              quic::QuicConnection* live_qc) {
    auto self = shared_from_this();
    if (closed) {
        return false;
    }
    if (is_server && transport_claimed_peer_id.has_value() && remote_id.has_value() &&
        *transport_claimed_peer_id != *remote_id) {
        if (c) {
            c->metrics.connections_closed++;
        }
        closed = true;
        close_reason = quic::CloseReason{
            quic::CloseKind::LocallyClosed,
            0,
            0,
            "Authenticated peer ID does not match claimed transport sender ID",
            true,
        };
        if (live_qc) {
            live_qc->set_on_closed(nullptr);
            live_qc->close(0, close_reason.reason);
        }
        abandon_remote_path_if_last(c);
        if (c) {
            c->pump_tx();
            c->reschedule_quic_timer();
        }
        deliver_close_notifications();
        return false;
    }
    return true;
}

void ConnectionShared::record_remote_path(const std::shared_ptr<EndpointCore>& c) {
    if (!remote_path_recorded && c && c->remote_map && remote_id.has_value() &&
        remote_addr.has_value()) {
        c->remote_map->insert_open_path(
            *remote_id, *remote_addr,
            is_server ? net::PathSource::connection() : net::PathSource::app());
        remote_path_recorded = true;
    }
}

void ConnectionShared::abandon_remote_path_if_last(const std::shared_ptr<EndpointCore>& c) {
    if (!c || !c->remote_map || !remote_id.has_value() || !remote_addr.has_value()) {
        return;
    }
    for (const auto& [cid, other] : c->connections) {
        if (other && other.get() != this && !other->closed &&
            other->remote_id == remote_id && other->remote_addr == remote_addr) {
            return;
        }
    }
    c->remote_map->abandoned_path(*remote_id, *remote_addr);
}

void ConnectionShared::attach_quic_callbacks(quic::QuicConnection* qc) {
    if (!qc) {
        return;
    }
    std::weak_ptr<ConnectionShared> weak_self = shared_from_this();

    qc->set_on_0rtt_ready([weak_self]() {
        if (auto self = weak_self.lock()) {
            if (auto c = self->core.lock(); c && c->loop) {
                c->loop->post([weak_self]() {
                    if (auto s = weak_self.lock()) {
                        s->on_0rtt_ready();
                    }
                });
            } else {
                self->on_0rtt_ready();
            }
        }
    });

    qc->set_on_handshake_completed([weak_self]() {
        if (auto self = weak_self.lock()) {
            self->on_handshake_completed();
        }
    });

    qc->set_on_closed([weak_self](const quic::CloseReason& reason) {
        if (auto self = weak_self.lock()) {
            self->on_closed(reason);
        }
    });

    qc->set_on_readable([weak_self](quic::StreamId sid) {
        if (auto self = weak_self.lock()) {
            self->post_pump_reads(sid);
        }
    });

    qc->set_on_writable([weak_self](quic::StreamId sid) {
        if (auto self = weak_self.lock()) {
            self->post_pump_writes(sid);
        }
    });

    qc->set_on_stream_opened([weak_self](quic::StreamId /*sid*/, bool is_bidi) {
        if (auto self = weak_self.lock()) {
            if (auto c = self->core.lock(); c && c->loop) {
                c->loop->post([weak_self, is_bidi]() {
                    if (auto s = weak_self.lock()) {
                        if (is_bidi) {
                            s->pump_accept_bi();
                        } else {
                            s->pump_accept_uni();
                        }
                    }
                });
            }
        }
    });

    qc->set_on_stream_reset([weak_self](quic::StreamId sid, uint64_t /*code*/) {
        if (auto self = weak_self.lock()) {
            self->post_pump_reads(sid);
        }
    });

    qc->set_on_stream_stopped([weak_self](quic::StreamId sid, uint64_t code) {
        if (auto self = weak_self.lock()) {
            auto& st = self->streams[sid];
            const bool newly_stopped = !st.peer_stop_code.has_value();
            st.peer_stop_code = code;
            st.stopped_notified = true;
            if (newly_stopped) {
                self->stopped_stream_order.push_back(sid);
                while (self->stopped_stream_order.size() > kMaxCachedStoppedStreams) {
                    const quic::StreamId oldest = self->stopped_stream_order.front();
                    self->stopped_stream_order.pop_front();
                    auto oit = self->streams.find(oldest);
                    if (oit != self->streams.end() &&
                        oit->second.reads.empty() && oit->second.writes.empty() &&
                        oit->second.stopped_waiters.empty() &&
                        !oit->second.pumping_reads && !oit->second.pumping_writes) {
                        self->streams.erase(oit);
                    }
                }
            }
            auto waiters = std::move(st.stopped_waiters);
            st.stopped_waiters.clear();
            if (auto c = self->core.lock(); c && c->loop && !waiters.empty()) {
                c->loop->post([waiters = std::move(waiters), code]() mutable {
                    for (auto& fn : waiters) {
                        if (fn) {
                            fn(code);
                        }
                    }
                });
            }
            self->post_pump_writes(sid);
        }
    });

    qc->set_on_datagram([weak_self](std::span<const uint8_t> /*data*/) {
        if (auto self = weak_self.lock()) {
            if (auto c = self->core.lock(); c && c->loop) {
                c->loop->post([weak_self]() {
                    if (auto s = weak_self.lock()) {
                        s->pump_datagrams();
                    }
                });
            }
        }
    });
}

bool ConnectionShared::run_after_handshake_hooks(const std::shared_ptr<EndpointCore>& c,
                                                 quic::QuicConnection* live_qc) {
    auto self = shared_from_this();
    if (hook_rejected || closed) {
        return false;
    }
    if (after_handshake_hooks_passed) {
        return true;
    }
    if (c && !c->hooks.empty()) {
        Connection view(self);
        auto hooks_copy = c->hooks;
        for (const auto& hook : hooks_copy) {
            if (!hook) {
                continue;
            }
            AfterHandshakeOutcome outcome = hook->after_handshake(view);
            if (outcome.is_rejected()) {
                c->metrics.connections_rejected_by_hook++;
                if (!self->closed) {
                    c->metrics.connections_closed++;
                }
                self->hook_rejected = true;
                self->hook_reject_message =
                    outcome.reason.empty()
                        ? "Connection rejected by after_handshake hook"
                        : std::string(outcome.reason.begin(), outcome.reason.end());
                const uint64_t clamped_code = std::min(outcome.error_code, quic::kMaxQuicVarInt);
                self->closed = true;
                self->close_reason = quic::CloseReason{
                    quic::CloseKind::LocallyClosed,
                    clamped_code,
                    0,
                    self->hook_reject_message,
                    true,
                };
                if (live_qc) {
                    // Detach on_closed so qc->close() does not fire user callbacks before
                    // pump_tx() transmits APPLICATION_CLOSE.
                    live_qc->set_on_closed(nullptr);
                    live_qc->close(clamped_code, self->close_reason.reason);
                }
                self->abandon_remote_path_if_last(c);
                c->pump_tx();
                c->reschedule_quic_timer();
                self->deliver_close_notifications();
                return false;
            }
            // Re-check closed in case the hook closed the connection or endpoint directly.
            if (self->closed || self->hook_rejected) {
                return false;
            }
        }
    }
    after_handshake_hooks_passed = true;
    return true;
}

void ConnectionShared::on_0rtt_ready() {
    auto self = shared_from_this();
    if (closed || established) {
        return;
    }
    std::shared_ptr<EndpointCore> c;
    quic::QuicConnection* live_qc = find_quic_conn(c);
    refresh_cached_info(live_qc);

    if (!live_qc || live_qc->state() != quic::ConnectionState::ZeroRtt ||
        !live_qc->is_session_resumed() || !live_qc->remote_id().has_value()) {
        return;
    }
    if (!verify_claimed_peer_id(c, live_qc)) {
        return;
    }
    if (zero_rtt_waiters.empty()) {
        return;
    }
    if (!run_after_handshake_hooks(c, live_qc)) {
        return;
    }
    if (closed || hook_rejected) {
        return;
    }
    record_remote_path(c);

    auto z_waiters = std::move(zero_rtt_waiters);
    zero_rtt_waiters.clear();
    Connection conn(self);
    for (auto& fn : z_waiters) {
        if (fn) {
            fn(Result<Connection, ConnectError>::ok(conn));
        }
    }
}

void ConnectionShared::on_handshake_completed() {
    auto self_pin = shared_from_this();
    if (handshake_completed_seen || established || closed) {
        return;
    }
    handshake_completed_seen = true;
    std::shared_ptr<EndpointCore> locked_core;
    quic::QuicConnection* qc = find_quic_conn(locked_core);
    refresh_cached_info(qc);

    // Defer after_handshake hooks and handshake_waiters onto the EventLoop so callers never
    // re-enter ngtcp2 from inside ngtcp2_conn_read_pkt() and immediate close() emits a proper
    // 1-RTT APPLICATION_CLOSE (RFC 9000 §10.2.3) after server HANDSHAKE_DONE is sent.
    auto run_post_handshake = [self = std::move(self_pin)]() {
        if (self->closed || self->established) {
            return;
        }
        std::shared_ptr<EndpointCore> c;
        quic::QuicConnection* live_qc = self->find_quic_conn(c);
        self->refresh_cached_info(live_qc);

        if (!self->verify_claimed_peer_id(c, live_qc)) {
            return;
        }
        if (!self->run_after_handshake_hooks(c, live_qc)) {
            return;
        }
        if (self->closed || self->hook_rejected) {
            return;
        }
        self->record_remote_path(c);

        self->established = true;
        auto h_waiters = std::move(self->handshake_waiters);
        self->handshake_waiters.clear();
        auto z_waiters = std::move(self->zero_rtt_waiters);
        self->zero_rtt_waiters.clear();

        Connection conn(self);
        for (auto& fn : h_waiters) {
            if (fn) {
                fn(Result<Connection, ConnectError>::ok(conn));
            }
        }
        for (auto& fn : z_waiters) {
            if (fn) {
                fn(Result<Connection, ConnectError>::ok(conn));
            }
        }
    };

    if (locked_core && locked_core->loop) {
        locked_core->loop->post(std::move(run_post_handshake));
    } else {
        run_post_handshake();
    }
}

void ConnectionShared::on_closed(const quic::CloseReason& reason) {
    auto self = shared_from_this();
    std::shared_ptr<EndpointCore> locked_core;
    quic::QuicConnection* qc = find_quic_conn(locked_core);
    refresh_cached_info(qc);

    const bool was_closed = closed;
    closed = true;
    // Preserve LocallyClosed reason if we initiated the close locally.
    if (!was_closed || close_reason.kind == quic::CloseKind::None) {
        close_reason = reason;
    }
    if (!was_closed && locked_core) {
        locked_core->metrics.connections_closed++;
        abandon_remote_path_if_last(locked_core);
    }

    // Defer user callback fanout onto the EventLoop so callbacks never re-enter
    // ngtcp2_conn_read_pkt / poll_transmit / handle_expiry or mutate stream deques mid-pump.
    if (locked_core && locked_core->loop) {
        locked_core->loop->post([self = std::move(self)]() {
            self->deliver_close_notifications();
        });
    } else {
        deliver_close_notifications();
    }
}

void ConnectionShared::deliver_close_notifications() {
    auto self = shared_from_this();

    auto h_waiters = std::move(handshake_waiters);
    handshake_waiters.clear();
    auto z_waiters = std::move(zero_rtt_waiters);
    zero_rtt_waiters.clear();

    if (!h_waiters.empty() || !z_waiters.empty()) {
        ConnectError err{
            hook_rejected ? ConnectErrorKind::HookRejected : ConnectErrorKind::ConnectionFailed,
            hook_rejected
                ? hook_reject_message
                : (close_reason.reason.empty() ? "Connection closed before handshake completed"
                                               : close_reason.reason),
            close_reason,
        };
        for (auto& fn : h_waiters) {
            if (fn) {
                fn(Result<Connection, ConnectError>::err(err));
            }
        }
        for (auto& fn : z_waiters) {
            if (fn) {
                fn(Result<Connection, ConnectError>::err(err));
            }
        }
    }

    fail_all_pending_on_close();
}

void ConnectionShared::maybe_erase_stream_state(quic::StreamId id) {
    auto it = streams.find(id);
    if (it == streams.end()) {
        return;
    }
    const auto& st = it->second;
    if (st.pumping_reads || st.pumping_writes || !st.reads.empty() || !st.writes.empty() ||
        !st.stopped_waiters.empty()) {
        return;
    }
    if (!st.peer_stop_code.has_value()) {
        streams.erase(it);
    }
}

void ConnectionShared::fail_all_pending_on_close() {
    auto self = shared_from_this();
    const auto stream_err = make_closed_stream_error(*this);

    // Notify accept_bi / accept_uni waiters.
    {
        auto waiters = std::move(accept_bi_waiters);
        accept_bi_waiters.clear();
        for (auto& fn : waiters) {
            if (fn) {
                fn(Result<std::pair<SendStream, RecvStream>, quic::StreamError>::err(stream_err));
            }
        }
    }
    {
        auto waiters = std::move(accept_uni_waiters);
        accept_uni_waiters.clear();
        for (auto& fn : waiters) {
            if (fn) {
                fn(Result<RecvStream, quic::StreamError>::err(stream_err));
            }
        }
    }
    // Notify datagram waiters.
    {
        auto waiters = std::move(datagram_waiters);
        datagram_waiters.clear();
        const quic::DatagramError dg_err{
            quic::DatagramErrorKind::ConnectionClosed,
            "Connection closed",
        };
        for (auto& fn : waiters) {
            if (fn) {
                fn(Result<std::vector<uint8_t>, quic::DatagramError>::err(dg_err));
            }
        }
    }
    // Notify per-stream readers, writers, and stopped waiters.
    std::vector<quic::StreamId> stream_ids;
    stream_ids.reserve(streams.size());
    for (const auto& [sid, _] : streams) {
        stream_ids.push_back(sid);
    }
    for (quic::StreamId sid : stream_ids) {
        // First let any buffered bytes/FIN drain cleanly before failing with ConnectionClosed.
        pump_stream_reads(sid);
        auto it = streams.find(sid);
        if (it == streams.end()) {
            continue;
        }
        auto writes = std::move(it->second.writes);
        it->second.writes.clear();
        release_pending_write_bytes(it->second, it->second.pending_write_bytes);
        auto stopped = std::move(it->second.stopped_waiters);
        it->second.stopped_waiters.clear();
        const std::optional<uint64_t> stop_code = it->second.peer_stop_code;

        for (auto& w : writes) {
            if (w.cb) {
                w.cb(Result<void, quic::StreamError>::err(stream_err));
            }
        }
        for (auto& fn : stopped) {
            if (fn) {
                fn(stop_code);
            }
        }
        maybe_erase_stream_state(sid);
    }

    // Notify connection closed waiters.
    auto c_waiters = std::move(close_waiters);
    close_waiters.clear();
    const quic::CloseReason reason_copy = close_reason;
    for (auto& fn : c_waiters) {
        if (fn) {
            fn(reason_copy);
        }
    }
}

void ConnectionShared::post_pump_reads(quic::StreamId id) {
    std::weak_ptr<ConnectionShared> weak_self = shared_from_this();
    if (auto c = core.lock(); c && c->loop) {
        c->loop->post([weak_self, id]() {
            if (auto s = weak_self.lock()) {
                s->pump_stream_reads(id);
            }
        });
    } else {
        pump_stream_reads(id);
    }
}

void ConnectionShared::post_pump_writes(quic::StreamId id) {
    std::weak_ptr<ConnectionShared> weak_self = shared_from_this();
    if (auto c = core.lock(); c && c->loop) {
        c->loop->post([weak_self, id]() {
            if (auto s = weak_self.lock()) {
                s->pump_stream_writes(id);
            }
        });
    } else {
        pump_stream_writes(id);
    }
}

void ConnectionShared::pump_stream_reads(quic::StreamId id) {
    auto self = shared_from_this();
    {
        auto it = streams.find(id);
        if (it == streams.end() || it->second.reads.empty()) {
            maybe_erase_stream_state(id);
            return;
        }
        if (it->second.pumping_reads) {
            it->second.reads_dirty = true;
            return;
        }
        it->second.pumping_reads = true;
    }

    struct ReadPumpGuard {
        ConnectionShared* self;
        quic::StreamId sid;
        ~ReadPumpGuard() {
            auto it = self->streams.find(sid);
            if (it != self->streams.end()) {
                it->second.pumping_reads = false;
                const bool dirty = it->second.reads_dirty;
                it->second.reads_dirty = false;
                if (dirty && !it->second.reads.empty()) {
                    self->post_pump_reads(sid);
                } else {
                    self->maybe_erase_stream_state(sid);
                }
            }
        }
    } guard{this, id};

    for (;;) {
        auto it = streams.find(id);
        if (it == streams.end() || it->second.reads.empty()) {
            return;
        }

        std::shared_ptr<EndpointCore> locked_core;
        quic::QuicConnection* qc = find_quic_conn(locked_core);

        if (!qc) {
            auto completed = std::move(it->second.reads.front());
            it->second.reads.pop_front();
            const auto err = make_closed_stream_error(*this);
            if (completed.mode == PendingReadOp::Mode::Once) {
                if (completed.cb_once) {
                    completed.cb_once(Result<quic::StreamReadResult, quic::StreamError>::err(err));
                }
            } else {
                if (completed.cb_vec) {
                    completed.cb_vec(Result<std::vector<uint8_t>, quic::StreamError>::err(err));
                }
            }
            continue;
        }

        size_t chunk_max = 65536;
        {
            const PendingReadOp& front = it->second.reads.front();
            if (front.mode == PendingReadOp::Mode::Once) {
                chunk_max = front.limit;
            } else if (front.mode == PendingReadOp::Mode::Exact) {
                if (front.accumulated.size() >= front.limit) {
                    auto completed = std::move(it->second.reads.front());
                    it->second.reads.pop_front();
                    if (completed.cb_vec) {
                        completed.cb_vec(
                            Result<std::vector<uint8_t>, quic::StreamError>::ok(
                                std::move(completed.accumulated)));
                    }
                    continue;
                }
                chunk_max = front.limit - front.accumulated.size();
            } else {
                // Mode::ToEnd: read up to remaining + 1 byte without overflowing when limit == SIZE_MAX.
                const size_t rem =
                    front.limit >= front.accumulated.size()
                        ? (front.limit - front.accumulated.size())
                        : 0;
                chunk_max = (rem >= 65536) ? 65536 : (rem + 1);
            }
        }

        auto res = qc->stream_read(id, chunk_max);
        if (locked_core) {
            locked_core->pump_tx();
            locked_core->reschedule_quic_timer();
        }

        // Re-lookup stream/queue after pump_tx() so no reference into reads is ever held across TX.
        it = streams.find(id);
        if (it == streams.end() || it->second.reads.empty()) {
            return;
        }

        if (res.is_err()) {
            auto completed = std::move(it->second.reads.front());
            it->second.reads.pop_front();
            if (completed.mode == PendingReadOp::Mode::Once) {
                if (completed.cb_once) {
                    completed.cb_once(
                        Result<quic::StreamReadResult, quic::StreamError>::err(res.error()));
                }
            } else {
                if (completed.cb_vec) {
                    completed.cb_vec(
                        Result<std::vector<uint8_t>, quic::StreamError>::err(res.error()));
                }
            }
            continue;
        }

        auto chunk = std::move(res.value());
        std::shared_ptr<EndpointCore> post_core;
        quic::QuicConnection* post_qc = find_quic_conn(post_core);
        const bool conn_dead = closed || is_quic_conn_closing_or_closed(post_qc);

        if (chunk.data.empty() && !chunk.fin) {
            if (it->second.reads.front().mode == PendingReadOp::Mode::Once &&
                it->second.reads.front().limit == 0) {
                auto completed = std::move(it->second.reads.front());
                it->second.reads.pop_front();
                if (completed.cb_once) {
                    completed.cb_once(
                        Result<quic::StreamReadResult, quic::StreamError>::ok(std::move(chunk)));
                }
                continue;
            }
            if (conn_dead) {
                auto completed = std::move(it->second.reads.front());
                it->second.reads.pop_front();
                const auto err = make_closed_stream_error(*this);
                if (completed.mode == PendingReadOp::Mode::Once) {
                    if (completed.cb_once) {
                        completed.cb_once(
                            Result<quic::StreamReadResult, quic::StreamError>::err(err));
                    }
                } else {
                    if (completed.cb_vec) {
                        completed.cb_vec(
                            Result<std::vector<uint8_t>, quic::StreamError>::err(err));
                    }
                }
                continue;
            }
            // Wait for more bytes via on_readable / on_stream_reset / on_closed.
            return;
        }

        PendingReadOp& op = it->second.reads.front();
        if (op.mode == PendingReadOp::Mode::Once) {
            auto completed = std::move(op);
            it->second.reads.pop_front();
            if (completed.cb_once) {
                completed.cb_once(
                    Result<quic::StreamReadResult, quic::StreamError>::ok(std::move(chunk)));
            }
            continue;
        }

        if (!chunk.data.empty()) {
            op.accumulated.insert(op.accumulated.end(), chunk.data.begin(), chunk.data.end());
        }

        if (op.mode == PendingReadOp::Mode::Exact) {
            if (op.accumulated.size() >= op.limit) {
                auto completed = std::move(op);
                it->second.reads.pop_front();
                if (completed.cb_vec) {
                    completed.cb_vec(
                        Result<std::vector<uint8_t>, quic::StreamError>::ok(
                            std::move(completed.accumulated)));
                }
                continue;
            }
            if (chunk.fin) {
                auto completed = std::move(op);
                it->second.reads.pop_front();
                if (completed.cb_vec) {
                    completed.cb_vec(Result<std::vector<uint8_t>, quic::StreamError>::err(
                        quic::StreamError{
                            quic::StreamErrorKind::Finished,
                            0,
                            "Unexpected EOF before read_exact completed",
                        }));
                }
                continue;
            }
            // Loop to drain any additional buffered bytes.
            continue;
        }

        // Mode::ToEnd
        if (op.accumulated.size() > op.limit) {
            auto completed = std::move(op);
            it->second.reads.pop_front();
            if (completed.cb_vec) {
                completed.cb_vec(Result<std::vector<uint8_t>, quic::StreamError>::err(
                    quic::StreamError{
                        quic::StreamErrorKind::Internal,
                        0,
                        "Stream data exceeded read_to_end max_len",
                    }));
            }
            continue;
        }
        if (chunk.fin) {
            auto completed = std::move(op);
            it->second.reads.pop_front();
            if (completed.cb_vec) {
                completed.cb_vec(
                    Result<std::vector<uint8_t>, quic::StreamError>::ok(
                        std::move(completed.accumulated)));
            }
            continue;
        }
    }
}

void ConnectionShared::pump_stream_writes(quic::StreamId id) {
    auto self = shared_from_this();
    {
        auto it = streams.find(id);
        if (it == streams.end() || it->second.writes.empty()) {
            maybe_erase_stream_state(id);
            return;
        }
        if (it->second.pumping_writes) {
            it->second.writes_dirty = true;
            return;
        }
        it->second.pumping_writes = true;
    }

    struct WritePumpGuard {
        ConnectionShared* self;
        quic::StreamId sid;
        ~WritePumpGuard() {
            auto it = self->streams.find(sid);
            if (it != self->streams.end()) {
                it->second.pumping_writes = false;
                const bool dirty = it->second.writes_dirty;
                it->second.writes_dirty = false;
                if (dirty && !it->second.writes.empty()) {
                    self->post_pump_writes(sid);
                } else {
                    self->maybe_erase_stream_state(sid);
                }
            }
        }
    } guard{this, id};

    for (;;) {
        auto it = streams.find(id);
        if (it == streams.end() || it->second.writes.empty()) {
            return;
        }

        std::shared_ptr<EndpointCore> locked_core;
        quic::QuicConnection* qc = find_quic_conn(locked_core);

        if (!qc || closed || is_quic_conn_closing_or_closed(qc)) {
            auto completed = std::move(it->second.writes.front());
            it->second.writes.pop_front();
            release_pending_write_bytes(it->second, completed.data.size());
            if (completed.cb) {
                completed.cb(Result<void, quic::StreamError>::err(
                    make_closed_stream_error(*this)));
            }
            continue;
        }

        if (it->second.writes.front().offset >= it->second.writes.front().data.size()) {
            auto completed = std::move(it->second.writes.front());
            it->second.writes.pop_front();
            release_pending_write_bytes(it->second, completed.data.size());
            if (completed.cb) {
                completed.cb(Result<void, quic::StreamError>::ok());
            }
            continue;
        }

        const auto remaining = std::span<const uint8_t>(it->second.writes.front().data)
                                   .subspan(it->second.writes.front().offset);
        auto res = qc->stream_write(id, remaining);
        if (locked_core) {
            locked_core->pump_tx();
            locked_core->reschedule_quic_timer();
        }

        // Re-lookup stream/queue after pump_tx() so no reference into writes is held across TX.
        it = streams.find(id);
        if (it == streams.end() || it->second.writes.empty()) {
            return;
        }

        if (res.is_err()) {
            auto completed = std::move(it->second.writes.front());
            it->second.writes.pop_front();
            release_pending_write_bytes(it->second, completed.data.size());
            if (completed.cb) {
                completed.cb(Result<void, quic::StreamError>::err(res.error()));
            }
            continue;
        }

        const size_t written = res.value();
        if (written == 0) {
            // Flow-control backpressure: wait for on_writable(id).
            return;
        }

        PendingWriteOp& op = it->second.writes.front();
        op.offset += written;
        if (op.offset >= op.data.size()) {
            auto completed = std::move(op);
            it->second.writes.pop_front();
            release_pending_write_bytes(it->second, completed.data.size());
            if (completed.cb) {
                completed.cb(Result<void, quic::StreamError>::ok());
            }
        }
    }
}

void ConnectionShared::pump_accept_bi() {
    auto self = shared_from_this();
    while (!accept_bi_waiters.empty()) {
        std::shared_ptr<EndpointCore> locked_core;
        quic::QuicConnection* qc = find_quic_conn(locked_core);
        if (!qc || closed || is_quic_conn_closing_or_closed(qc)) {
            auto fn = std::move(accept_bi_waiters.front());
            accept_bi_waiters.pop_front();
            if (fn) {
                fn(Result<std::pair<SendStream, RecvStream>, quic::StreamError>::err(
                    make_closed_stream_error(*this)));
            }
            continue;
        }
        auto sid = qc->accept_bi();
        if (!sid.has_value()) {
            return;
        }
        auto fn = std::move(accept_bi_waiters.front());
        accept_bi_waiters.pop_front();
        if (fn) {
            fn(Result<std::pair<SendStream, RecvStream>, quic::StreamError>::ok(
                std::make_pair(SendStream(self, *sid),
                               RecvStream(self, *sid))));
        }
    }
}

void ConnectionShared::pump_accept_uni() {
    auto self = shared_from_this();
    while (!accept_uni_waiters.empty()) {
        std::shared_ptr<EndpointCore> locked_core;
        quic::QuicConnection* qc = find_quic_conn(locked_core);
        if (!qc || closed || is_quic_conn_closing_or_closed(qc)) {
            auto fn = std::move(accept_uni_waiters.front());
            accept_uni_waiters.pop_front();
            if (fn) {
                fn(Result<RecvStream, quic::StreamError>::err(make_closed_stream_error(*this)));
            }
            continue;
        }
        auto sid = qc->accept_uni();
        if (!sid.has_value()) {
            return;
        }
        auto fn = std::move(accept_uni_waiters.front());
        accept_uni_waiters.pop_front();
        if (fn) {
            fn(Result<RecvStream, quic::StreamError>::ok(RecvStream(self, *sid)));
        }
    }
}

void ConnectionShared::pump_datagrams() {
    auto self = shared_from_this();
    while (!datagram_waiters.empty()) {
        std::shared_ptr<EndpointCore> locked_core;
        quic::QuicConnection* qc = find_quic_conn(locked_core);
        if (qc) {
            if (auto dg = qc->pop_datagram(); dg.has_value()) {
                auto fn = std::move(datagram_waiters.front());
                datagram_waiters.pop_front();
                if (fn) {
                    fn(Result<std::vector<uint8_t>, quic::DatagramError>::ok(std::move(*dg)));
                }
                continue;
            }
        }
        if (!qc || closed || is_quic_conn_closing_or_closed(qc)) {
            auto fn = std::move(datagram_waiters.front());
            datagram_waiters.pop_front();
            if (fn) {
                fn(Result<std::vector<uint8_t>, quic::DatagramError>::err(quic::DatagramError{
                    quic::DatagramErrorKind::ConnectionClosed,
                    "Connection closed",
                }));
            }
            continue;
        }
        return;
    }
}

}  // namespace detail

// --- SendStream ---

SendStream::SendStream(std::shared_ptr<detail::ConnectionShared> conn, quic::StreamId id)
    : conn_(std::move(conn)), id_(id) {}

Result<size_t, quic::StreamError> SendStream::write(std::span<const uint8_t> data) {
    if (!conn_ || id_ < 0) {
        return Result<size_t, quic::StreamError>::err(
            quic::StreamError{quic::StreamErrorKind::NotFound, 0, "Invalid stream"});
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    quic::QuicConnection* qc = conn_->find_quic_conn(locked_core);
    if (!qc || conn_->closed) {
        return Result<size_t, quic::StreamError>::err(
            quic::StreamError{quic::StreamErrorKind::ConnectionClosed, 0, "Connection closed"});
    }
    auto res = qc->stream_write(id_, data);
    if (locked_core) {
        locked_core->pump_tx();
        locked_core->reschedule_quic_timer();
    }
    return res;
}

void SendStream::write_all(std::vector<uint8_t> data,
                           std::function<void(Result<void, quic::StreamError>)> cb) {
    auto conn = conn_;
    const quic::StreamId sid = id_;
    auto fail_async = [&conn](std::function<void(Result<void, quic::StreamError>)> fn,
                              quic::StreamError err) {
        if (!fn) {
            return;
        }
        if (conn) {
            if (auto c = conn->core.lock(); c && c->loop) {
                c->loop->post([fn = std::move(fn), err = std::move(err)]() mutable {
                    fn(Result<void, quic::StreamError>::err(std::move(err)));
                });
                return;
            }
        }
        fn(Result<void, quic::StreamError>::err(std::move(err)));
    };

    if (!valid()) {
        fail_async(std::move(cb),
                   quic::StreamError{quic::StreamErrorKind::NotFound, 0, "Invalid stream"});
        return;
    }
    if (conn->closed) {
        fail_async(std::move(cb), detail::make_closed_stream_error(*conn));
        return;
    }

    auto it = conn->streams.find(sid);
    const size_t cur_ops = (it != conn->streams.end()) ? it->second.writes.size() : 0;
    const size_t cur_stream_bytes =
        (it != conn->streams.end()) ? it->second.pending_write_bytes : 0;
    const size_t add_bytes = data.size();

    if (cur_ops >= conn->max_pending_write_ops_per_stream) {
        fail_async(std::move(cb),
                   quic::StreamError{
                       quic::StreamErrorKind::WriteQueueFull,
                       0,
                       "Pending write queue op limit reached for stream",
                   });
        return;
    }
    if (add_bytes > conn->max_pending_write_bytes_per_stream ||
        cur_stream_bytes > conn->max_pending_write_bytes_per_stream - add_bytes) {
        fail_async(std::move(cb),
                   quic::StreamError{
                       quic::StreamErrorKind::WriteQueueFull,
                       0,
                       "Pending write queue byte limit reached for stream",
                   });
        return;
    }
    if (add_bytes > conn->max_pending_write_bytes_per_connection ||
        conn->total_pending_write_bytes >
            conn->max_pending_write_bytes_per_connection - add_bytes) {
        fail_async(std::move(cb),
                   quic::StreamError{
                       quic::StreamErrorKind::WriteQueueFull,
                       0,
                       "Pending write queue byte limit reached for connection",
                   });
        return;
    }

    auto& st = (it != conn->streams.end()) ? it->second : conn->streams[sid];
    st.pending_write_bytes += add_bytes;
    conn->total_pending_write_bytes += add_bytes;
    st.writes.push_back(detail::PendingWriteOp{
        std::move(data),
        0,
        std::move(cb),
    });
    conn->post_pump_writes(sid);
}

void SendStream::write_all(std::string_view data,
                           std::function<void(Result<void, quic::StreamError>)> cb) {
    std::vector<uint8_t> bytes(data.begin(), data.end());
    write_all(std::move(bytes), std::move(cb));
}

Result<void, quic::StreamError> SendStream::finish() {
    if (!conn_ || id_ < 0) {
        return Result<void, quic::StreamError>::err(
            quic::StreamError{quic::StreamErrorKind::NotFound, 0, "Invalid stream"});
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    quic::QuicConnection* qc = conn_->find_quic_conn(locked_core);
    if (!qc || conn_->closed) {
        return Result<void, quic::StreamError>::err(
            quic::StreamError{quic::StreamErrorKind::ConnectionClosed, 0, "Connection closed"});
    }
    auto res = qc->stream_finish(id_);
    if (locked_core) {
        locked_core->pump_tx();
        locked_core->reschedule_quic_timer();
    }
    return res;
}

Result<void, quic::StreamError> SendStream::reset(uint64_t app_error_code) {
    if (!conn_ || id_ < 0) {
        return Result<void, quic::StreamError>::err(
            quic::StreamError{quic::StreamErrorKind::NotFound, 0, "Invalid stream"});
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    quic::QuicConnection* qc = conn_->find_quic_conn(locked_core);
    if (!qc || conn_->closed) {
        return Result<void, quic::StreamError>::err(
            quic::StreamError{quic::StreamErrorKind::ConnectionClosed, 0, "Connection closed"});
    }
    auto res = qc->stream_reset(id_, app_error_code);
    if (locked_core) {
        locked_core->pump_tx();
        locked_core->reschedule_quic_timer();
    }
    conn_->post_pump_writes(id_);
    return res;
}

void SendStream::on_stopped(std::function<void(std::optional<uint64_t>)> cb) {
    if (!cb) {
        return;
    }
    auto conn = conn_;
    const quic::StreamId sid = id_;
    if (!conn || sid < 0) {
        cb(std::nullopt);
        return;
    }
    auto it = conn->streams.find(sid);
    const std::optional<uint64_t> existing_code =
        (it != conn->streams.end()) ? it->second.peer_stop_code : std::nullopt;
    if (existing_code.has_value() || conn->closed) {
        if (auto c = conn->core.lock(); c && c->loop) {
            c->loop->post([cb = std::move(cb), existing_code]() mutable { cb(existing_code); });
        } else {
            cb(existing_code);
        }
        return;
    }
    conn->streams[sid].stopped_waiters.push_back(std::move(cb));
}

// --- RecvStream ---

RecvStream::RecvStream(std::shared_ptr<detail::ConnectionShared> conn, quic::StreamId id)
    : conn_(std::move(conn)), id_(id) {}

void RecvStream::read(size_t max_bytes,
                      std::function<void(Result<quic::StreamReadResult, quic::StreamError>)> cb) {
    auto conn = conn_;
    const quic::StreamId sid = id_;
    if (!conn || sid < 0) {
        if (cb) {
            cb(Result<quic::StreamReadResult, quic::StreamError>::err(
                quic::StreamError{quic::StreamErrorKind::NotFound, 0, "Invalid stream"}));
        }
        return;
    }
    detail::PendingReadOp op;
    op.mode = detail::PendingReadOp::Mode::Once;
    op.limit = max_bytes;
    op.cb_once = std::move(cb);
    conn->streams[sid].reads.push_back(std::move(op));
    conn->post_pump_reads(sid);
}

void RecvStream::read_exact(size_t num_bytes,
                            std::function<void(Result<std::vector<uint8_t>, quic::StreamError>)> cb) {
    auto conn = conn_;
    const quic::StreamId sid = id_;
    if (!conn || sid < 0) {
        if (cb) {
            cb(Result<std::vector<uint8_t>, quic::StreamError>::err(
                quic::StreamError{quic::StreamErrorKind::NotFound, 0, "Invalid stream"}));
        }
        return;
    }
    detail::PendingReadOp op;
    op.mode = detail::PendingReadOp::Mode::Exact;
    op.limit = num_bytes;
    // Cap upfront allocation to prevent OOM amplification before payload bytes arrive (EP-6).
    op.accumulated.reserve(std::min<size_t>(num_bytes, detail::kMaxInitialReadExactReserve));
    op.cb_vec = std::move(cb);
    conn->streams[sid].reads.push_back(std::move(op));
    conn->post_pump_reads(sid);
}

void RecvStream::read_to_end(size_t max_len,
                             std::function<void(Result<std::vector<uint8_t>, quic::StreamError>)> cb) {
    auto conn = conn_;
    const quic::StreamId sid = id_;
    if (!conn || sid < 0) {
        if (cb) {
            cb(Result<std::vector<uint8_t>, quic::StreamError>::err(
                quic::StreamError{quic::StreamErrorKind::NotFound, 0, "Invalid stream"}));
        }
        return;
    }
    detail::PendingReadOp op;
    op.mode = detail::PendingReadOp::Mode::ToEnd;
    op.limit = max_len;
    op.cb_vec = std::move(cb);
    conn->streams[sid].reads.push_back(std::move(op));
    conn->post_pump_reads(sid);
}

Result<void, quic::StreamError> RecvStream::stop(uint64_t app_error_code) {
    if (!conn_ || id_ < 0) {
        return Result<void, quic::StreamError>::err(
            quic::StreamError{quic::StreamErrorKind::NotFound, 0, "Invalid stream"});
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    quic::QuicConnection* qc = conn_->find_quic_conn(locked_core);
    if (!qc || conn_->closed) {
        return Result<void, quic::StreamError>::err(
            quic::StreamError{quic::StreamErrorKind::ConnectionClosed, 0, "Connection closed"});
    }
    auto res = qc->stream_stop_sending(id_, app_error_code);
    if (locked_core) {
        locked_core->pump_tx();
        locked_core->reschedule_quic_timer();
    }
    conn_->post_pump_reads(id_);
    return res;
}

// --- Connection ---

Connection::Connection(std::shared_ptr<detail::ConnectionShared> shared)
    : shared_(std::move(shared)) {}

quic::ConnectionId Connection::stable_id() const noexcept {
    return shared_ ? shared_->stable_id : 0;
}

base::EndpointId Connection::remote_id() const {
    auto rid = try_remote_id();
    return rid.value_or(base::EndpointId{});
}

std::optional<base::EndpointId> Connection::try_remote_id() const noexcept {
    if (!shared_) {
        return std::nullopt;
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    if (auto* qc = shared_->find_quic_conn(locked_core)) {
        if (auto rid = qc->remote_id(); rid.has_value()) {
            return rid;
        }
    }
    return shared_->remote_id;
}

std::vector<uint8_t> Connection::alpn() const {
    if (!shared_) {
        return {};
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    if (auto* qc = shared_->find_quic_conn(locked_core)) {
        if (auto a = qc->alpn(); !a.empty()) {
            return a;
        }
    }
    return shared_->alpn;
}

std::string Connection::negotiated_group() const {
    if (!shared_) {
        return {};
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    if (auto* qc = shared_->find_quic_conn(locked_core)) {
        if (auto g = qc->negotiated_group(); !g.empty()) {
            return g;
        }
    }
    return shared_->negotiated_group;
}

std::string Connection::tls_version() const {
    if (!shared_) {
        return {};
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    if (auto* qc = shared_->find_quic_conn(locked_core)) {
        if (auto v = qc->tls_version(); !v.empty()) {
            return v;
        }
    }
    return shared_->tls_version;
}

std::string Connection::cipher_name() const {
    if (!shared_) {
        return {};
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    if (auto* qc = shared_->find_quic_conn(locked_core)) {
        if (auto c = qc->cipher_name(); !c.empty()) {
            return c;
        }
    }
    return shared_->cipher_name;
}

bool Connection::is_0rtt_attempted() const noexcept {
    if (!shared_) {
        return false;
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    if (auto* qc = shared_->find_quic_conn(locked_core)) {
        return qc->is_0rtt_attempted();
    }
    return shared_->is_0rtt_attempted;
}

bool Connection::is_0rtt_accepted() const noexcept {
    if (!shared_) {
        return false;
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    if (auto* qc = shared_->find_quic_conn(locked_core)) {
        return qc->is_0rtt_accepted();
    }
    return shared_->is_0rtt_accepted;
}

bool Connection::is_established() const noexcept {
    return shared_ && shared_->established && !is_closed();
}

bool Connection::is_closed() const noexcept {
    if (!shared_) {
        return true;
    }
    if (shared_->closed) {
        return true;
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    auto* qc = shared_->find_quic_conn(locked_core);
    return !qc || qc->is_closed();
}

quic::CloseReason Connection::close_reason() const {
    if (!shared_) {
        return quic::CloseReason{};
    }
    if (shared_->close_reason.is_closed()) {
        return shared_->close_reason;
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    if (auto* qc = shared_->find_quic_conn(locked_core)) {
        return qc->close_reason();
    }
    return shared_->close_reason;
}

uint64_t Connection::rtt_us() const noexcept {
    if (!shared_) {
        return 0;
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    if (auto* qc = shared_->find_quic_conn(locked_core)) {
        return qc->rtt_us();
    }
    return 0;
}

quic::ConnectionStats Connection::stats() const noexcept {
    if (!shared_) {
        return quic::ConnectionStats{};
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    if (auto* qc = shared_->find_quic_conn(locked_core)) {
        return qc->stats();
    }
    return quic::ConnectionStats{};
}

std::vector<quic::PathInfo> Connection::paths() const {
    if (!shared_) {
        return {};
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    auto* qc = shared_->find_quic_conn(locked_core);
    if (!qc) {
        return {};
    }
    auto list = qc->paths();
    for (auto& info : list) {
        if (!info.transport_addr.has_value() && locked_core) {
            info.transport_addr = locked_core->resolve_mapped_addr(info.remote_addr);
        }
        if (!info.transport_addr.has_value() && shared_->remote_addr.has_value()) {
            info.transport_addr = shared_->remote_addr;
        }
    }
    return list;
}

quic::PathWatcher Connection::watch_paths() const {
    if (!shared_) {
        return quic::PathWatcher{};
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    if (auto* qc = shared_->find_quic_conn(locked_core)) {
        return qc->watch_paths();
    }
    return quic::PathWatcher{};
}

Result<std::vector<uint8_t>, Error> Connection::export_keying_material(
    std::string_view label,
    std::span<const uint8_t> context,
    size_t out_len) const {
    if (!shared_) {
        return Result<std::vector<uint8_t>, Error>::err(Error("Invalid connection"));
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    auto* qc = shared_->find_quic_conn(locked_core);
    if (!qc) {
        return Result<std::vector<uint8_t>, Error>::err(Error("Connection closed"));
    }
    return qc->export_keying_material(label, context, out_len);
}

Result<std::pair<SendStream, RecvStream>, quic::StreamError> Connection::open_bi() {
    if (!shared_) {
        return Result<std::pair<SendStream, RecvStream>, quic::StreamError>::err(
            quic::StreamError{quic::StreamErrorKind::ConnectionClosed, 0, "Invalid connection"});
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    auto* qc = shared_->find_quic_conn(locked_core);
    if (!qc || shared_->closed) {
        return Result<std::pair<SendStream, RecvStream>, quic::StreamError>::err(
            quic::StreamError{
                quic::StreamErrorKind::ConnectionClosed,
                shared_->close_reason.error_code,
                shared_->close_reason.reason.empty() ? "Connection closed"
                                                     : shared_->close_reason.reason,
            });
    }
    auto res = qc->open_bi();
    if (res.is_err()) {
        return Result<std::pair<SendStream, RecvStream>, quic::StreamError>::err(res.error());
    }
    if (locked_core) {
        locked_core->pump_tx();
        locked_core->reschedule_quic_timer();
    }
    return Result<std::pair<SendStream, RecvStream>, quic::StreamError>::ok(
        std::make_pair(SendStream(shared_, res.value()), RecvStream(shared_, res.value())));
}

void Connection::accept_bi(
    std::function<void(Result<std::pair<SendStream, RecvStream>, quic::StreamError>)> cb) {
    if (!cb) {
        return;
    }
    auto shared = shared_;
    if (!shared) {
        cb(Result<std::pair<SendStream, RecvStream>, quic::StreamError>::err(
            quic::StreamError{quic::StreamErrorKind::ConnectionClosed, 0, "Invalid connection"}));
        return;
    }
    shared->accept_bi_waiters.push_back(std::move(cb));
    std::weak_ptr<detail::ConnectionShared> weak_self = shared;
    if (auto c = shared->core.lock(); c && c->loop) {
        c->loop->post([weak_self]() {
            if (auto s = weak_self.lock()) {
                s->pump_accept_bi();
            }
        });
    } else {
        shared->pump_accept_bi();
    }
}

Result<SendStream, quic::StreamError> Connection::open_uni() {
    if (!shared_) {
        return Result<SendStream, quic::StreamError>::err(
            quic::StreamError{quic::StreamErrorKind::ConnectionClosed, 0, "Invalid connection"});
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    auto* qc = shared_->find_quic_conn(locked_core);
    if (!qc || shared_->closed) {
        return Result<SendStream, quic::StreamError>::err(quic::StreamError{
            quic::StreamErrorKind::ConnectionClosed,
            shared_->close_reason.error_code,
            shared_->close_reason.reason.empty() ? "Connection closed"
                                                 : shared_->close_reason.reason,
        });
    }
    auto res = qc->open_uni();
    if (res.is_err()) {
        return Result<SendStream, quic::StreamError>::err(res.error());
    }
    if (locked_core) {
        locked_core->pump_tx();
        locked_core->reschedule_quic_timer();
    }
    return Result<SendStream, quic::StreamError>::ok(SendStream(shared_, res.value()));
}

void Connection::accept_uni(std::function<void(Result<RecvStream, quic::StreamError>)> cb) {
    if (!cb) {
        return;
    }
    auto shared = shared_;
    if (!shared) {
        cb(Result<RecvStream, quic::StreamError>::err(
            quic::StreamError{quic::StreamErrorKind::ConnectionClosed, 0, "Invalid connection"}));
        return;
    }
    shared->accept_uni_waiters.push_back(std::move(cb));
    std::weak_ptr<detail::ConnectionShared> weak_self = shared;
    if (auto c = shared->core.lock(); c && c->loop) {
        c->loop->post([weak_self]() {
            if (auto s = weak_self.lock()) {
                s->pump_accept_uni();
            }
        });
    } else {
        shared->pump_accept_uni();
    }
}

Result<void, quic::DatagramError> Connection::send_datagram(std::span<const uint8_t> data) {
    if (!shared_) {
        return Result<void, quic::DatagramError>::err(
            quic::DatagramError{quic::DatagramErrorKind::ConnectionClosed, "Invalid connection"});
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    auto* qc = shared_->find_quic_conn(locked_core);
    if (!qc || shared_->closed) {
        return Result<void, quic::DatagramError>::err(
            quic::DatagramError{quic::DatagramErrorKind::ConnectionClosed, "Connection closed"});
    }
    auto res = qc->send_datagram(data);
    if (res.is_ok() && locked_core) {
        locked_core->pump_tx();
        locked_core->reschedule_quic_timer();
    }
    return res;
}

void Connection::read_datagram(
    std::function<void(Result<std::vector<uint8_t>, quic::DatagramError>)> cb) {
    if (!cb) {
        return;
    }
    auto shared = shared_;
    if (!shared) {
        cb(Result<std::vector<uint8_t>, quic::DatagramError>::err(
            quic::DatagramError{quic::DatagramErrorKind::ConnectionClosed, "Invalid connection"}));
        return;
    }
    shared->datagram_waiters.push_back(std::move(cb));
    std::weak_ptr<detail::ConnectionShared> weak_self = shared;
    if (auto c = shared->core.lock(); c && c->loop) {
        c->loop->post([weak_self]() {
            if (auto s = weak_self.lock()) {
                s->pump_datagrams();
            }
        });
    } else {
        shared->pump_datagrams();
    }
}

std::optional<size_t> Connection::max_datagram_size() const noexcept {
    if (!shared_ || shared_->closed) {
        return std::nullopt;
    }
    std::shared_ptr<detail::EndpointCore> locked_core;
    if (auto* qc = shared_->find_quic_conn(locked_core)) {
        return qc->max_datagram_size();
    }
    return std::nullopt;
}

void Connection::close(uint64_t app_error_code, std::string_view reason) {
    auto shared = shared_;
    if (!shared || shared->closed) {
        return;
    }
    app_error_code = std::min(app_error_code, quic::kMaxQuicVarInt);
    shared->closed = true;
    shared->close_reason = quic::CloseReason{
        quic::CloseKind::LocallyClosed,
        app_error_code,
        0,
        std::string(reason),
        true,
    };

    std::shared_ptr<detail::EndpointCore> locked_core;
    auto* qc = shared->find_quic_conn(locked_core);
    if (locked_core) {
        locked_core->metrics.connections_closed++;
    }
    if (qc) {
        // Detach on_closed so qc->close() does not fire user callbacks before pump_tx()
        // transmits APPLICATION_CLOSE; pass owned std::string storage in close_reason.reason.
        qc->set_on_closed(nullptr);
        qc->close(app_error_code, shared->close_reason.reason);
    }
    shared->abandon_remote_path_if_last(locked_core);
    if (locked_core) {
        locked_core->pump_tx();
        locked_core->reschedule_quic_timer();
    }
    shared->deliver_close_notifications();
}

void Connection::on_closed(std::function<void(const quic::CloseReason&)> cb) {
    if (!cb) {
        return;
    }
    auto shared = shared_;
    if (!shared) {
        cb(quic::CloseReason{quic::CloseKind::LocallyClosed, 0, 0, "Invalid connection", true});
        return;
    }
    if (shared->closed) {
        const auto reason = shared->close_reason;
        if (auto c = shared->core.lock(); c && c->loop) {
            c->loop->post([cb = std::move(cb), reason]() mutable { cb(reason); });
        } else {
            cb(reason);
        }
        return;
    }
    shared->close_waiters.push_back(std::move(cb));
}

// --- Incoming ---

Incoming::Incoming(std::shared_ptr<detail::ConnectionShared> shared)
    : shared_(std::move(shared)) {}

LocalTransportAddr Incoming::local_addr() const {
    return shared_ ? shared_->local_addr : LocalTransportAddr{};
}

std::optional<base::TransportAddr> Incoming::remote_addr() const {
    return shared_ ? shared_->remote_addr : std::nullopt;
}

bool Incoming::remote_addr_validated() const noexcept {
    return shared_ && shared_->remote_addr_validated;
}

void Incoming::accept(std::function<void(Result<Connection, ConnectError>)> cb) {
    if (!cb) {
        return;
    }
    if (!shared_) {
        cb(Result<Connection, ConnectError>::err(
            ConnectError{ConnectErrorKind::ConnectionFailed, "Invalid incoming connection", {}}));
        return;
    }
    auto deliver_async = [shared = shared_](
                             std::function<void(Result<Connection, ConnectError>)> fn,
                             Result<Connection, ConnectError> res) {
        if (!fn) {
            return;
        }
        if (auto c = shared->core.lock(); c && c->loop) {
            c->loop->post([fn = std::move(fn), res = std::move(res)]() mutable {
                fn(std::move(res));
            });
        } else {
            fn(std::move(res));
        }
    };

    if (shared_->hook_rejected) {
        deliver_async(std::move(cb), Result<Connection, ConnectError>::err(ConnectError{
                                         ConnectErrorKind::HookRejected,
                                         shared_->hook_reject_message,
                                         shared_->close_reason,
                                     }));
        return;
    }
    if (shared_->established && !shared_->closed) {
        deliver_async(std::move(cb), Result<Connection, ConnectError>::ok(Connection(shared_)));
        return;
    }
    if (shared_->closed) {
        deliver_async(std::move(cb),
                      Result<Connection, ConnectError>::err(ConnectError{
                          ConnectErrorKind::ConnectionFailed,
                          shared_->close_reason.reason.empty() ? "Incoming connection closed"
                                                               : shared_->close_reason.reason,
                          shared_->close_reason,
                      }));
        return;
    }
    shared_->handshake_waiters.push_back(std::move(cb));
}

void Incoming::accept_0rtt(std::function<void(Result<Connection, ConnectError>)> cb) {
    if (!cb) {
        return;
    }
    if (!shared_) {
        cb(Result<Connection, ConnectError>::err(
            ConnectError{ConnectErrorKind::ConnectionFailed, "Invalid incoming connection", {}}));
        return;
    }
    auto deliver_async = [shared = shared_](
                             std::function<void(Result<Connection, ConnectError>)> fn,
                             Result<Connection, ConnectError> res) {
        if (!fn) {
            return;
        }
        if (auto c = shared->core.lock(); c && c->loop) {
            c->loop->post([fn = std::move(fn), res = std::move(res)]() mutable {
                fn(std::move(res));
            });
        } else {
            fn(std::move(res));
        }
    };

    if (shared_->hook_rejected) {
        deliver_async(std::move(cb), Result<Connection, ConnectError>::err(ConnectError{
                                         ConnectErrorKind::HookRejected,
                                         shared_->hook_reject_message,
                                         shared_->close_reason,
                                     }));
        return;
    }
    if (shared_->closed) {
        deliver_async(std::move(cb),
                      Result<Connection, ConnectError>::err(ConnectError{
                          ConnectErrorKind::ConnectionFailed,
                          shared_->close_reason.reason.empty() ? "Incoming connection closed"
                                                               : shared_->close_reason.reason,
                          shared_->close_reason,
                      }));
        return;
    }

    std::shared_ptr<detail::EndpointCore> locked_core;
    auto* qc = shared_->find_quic_conn(locked_core);
    // Only allow 0-RTT early acceptance when the peer was cryptographically authenticated via a
    // verified, single-use PSK session ticket (`is_session_resumed() && remote_id().has_value()`).
    const bool ready_for_0rtt =
        shared_->established ||
        (qc && qc->state() == quic::ConnectionState::ZeroRtt && qc->is_session_resumed() &&
         qc->remote_id().has_value());

    if (ready_for_0rtt) {
        auto complete_0rtt = [cb = std::move(cb), s = shared_]() mutable {
            if (s->hook_rejected) {
                cb(Result<Connection, ConnectError>::err(ConnectError{
                    ConnectErrorKind::HookRejected,
                    s->hook_reject_message,
                    s->close_reason,
                }));
                return;
            }
            if (s->closed) {
                cb(Result<Connection, ConnectError>::err(ConnectError{
                    ConnectErrorKind::ConnectionFailed,
                    s->close_reason.reason.empty() ? "Incoming connection closed"
                                                   : s->close_reason.reason,
                    s->close_reason,
                }));
                return;
            }
            std::shared_ptr<detail::EndpointCore> c;
            quic::QuicConnection* live_qc = s->find_quic_conn(c);
            s->refresh_cached_info(live_qc);

            const bool still_ready =
                s->established ||
                (live_qc && live_qc->state() == quic::ConnectionState::ZeroRtt &&
                 live_qc->is_session_resumed() && live_qc->remote_id().has_value());
            if (!still_ready) {
                // Demoted from ZeroRtt to Connecting (e.g. non-resumed or rejected ticket):
                // wait for full 1-RTT handshake completion and after_handshake hooks.
                s->zero_rtt_waiters.push_back(std::move(cb));
                return;
            }
            if (!s->verify_claimed_peer_id(c, live_qc)) {
                cb(Result<Connection, ConnectError>::err(ConnectError{
                    ConnectErrorKind::ConnectionFailed,
                    s->close_reason.reason.empty() ? "Incoming connection closed"
                                                   : s->close_reason.reason,
                    s->close_reason,
                }));
                return;
            }
            if (!s->run_after_handshake_hooks(c, live_qc)) {
                cb(Result<Connection, ConnectError>::err(ConnectError{
                    s->hook_rejected ? ConnectErrorKind::HookRejected
                                     : ConnectErrorKind::ConnectionFailed,
                    s->hook_rejected
                        ? s->hook_reject_message
                        : (s->close_reason.reason.empty() ? "Incoming connection closed"
                                                          : s->close_reason.reason),
                    s->close_reason,
                }));
                return;
            }
            if (s->closed || s->hook_rejected) {
                cb(Result<Connection, ConnectError>::err(ConnectError{
                    s->hook_rejected ? ConnectErrorKind::HookRejected
                                     : ConnectErrorKind::ConnectionFailed,
                    s->close_reason.reason.empty() ? "Incoming connection closed"
                                                   : s->close_reason.reason,
                    s->close_reason,
                }));
                return;
            }
            s->record_remote_path(c);
            cb(Result<Connection, ConnectError>::ok(Connection(std::move(s))));
        };

        if (locked_core && locked_core->loop) {
            locked_core->loop->post(std::move(complete_0rtt));
        } else {
            complete_0rtt();
        }
        return;
    }
    shared_->zero_rtt_waiters.push_back(std::move(cb));
}

void Incoming::refuse(uint64_t error_code, std::string_view reason) {
    if (!shared_) {
        return;
    }
    Connection(shared_).close(error_code, reason);
}

}  // namespace iroh::endpoint
