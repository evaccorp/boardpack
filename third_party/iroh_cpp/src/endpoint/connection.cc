#include "iroh/endpoint/connection.hpp"

#include <algorithm>
#include <utility>

#include "src/endpoint/internal.hpp"

namespace iroh::endpoint {
namespace detail {

namespace {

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

void ConnectionShared::attach_quic_callbacks(quic::QuicConnection* qc) {
    if (!qc) {
        return;
    }
    std::weak_ptr<ConnectionShared> weak_self = shared_from_this();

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
            st.peer_stop_code = code;
            st.stopped_notified = true;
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

void ConnectionShared::on_handshake_completed() {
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
    auto run_post_handshake = [self = shared_from_this()]() {
        if (self->closed || self->established) {
            return;
        }
        std::shared_ptr<EndpointCore> c;
        quic::QuicConnection* live_qc = self->find_quic_conn(c);
        self->refresh_cached_info(live_qc);

        // Run EndpointHooks::after_handshake in registration order.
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
                    c->metrics.connections_closed++;
                    self->hook_rejected = true;
                    self->hook_reject_message =
                        outcome.reason.empty()
                            ? "Connection rejected by after_handshake hook"
                            : std::string(outcome.reason.begin(), outcome.reason.end());
                    self->closed = true;
                    self->close_reason = quic::CloseReason{
                        quic::CloseKind::LocallyClosed,
                        outcome.error_code,
                        0,
                        self->hook_reject_message,
                        true,
                    };
                    if (live_qc) {
                        // Detach on_closed so qc->close() does not fire user callbacks before
                        // pump_tx() transmits APPLICATION_CLOSE.
                        live_qc->set_on_closed(nullptr);
                        live_qc->close(outcome.error_code, self->close_reason.reason);
                    }
                    c->pump_tx();
                    c->reschedule_quic_timer();

                    auto h_waiters = std::move(self->handshake_waiters);
                    self->handshake_waiters.clear();
                    auto z_waiters = std::move(self->zero_rtt_waiters);
                    self->zero_rtt_waiters.clear();

                    ConnectError err{
                        ConnectErrorKind::HookRejected,
                        self->hook_reject_message,
                        self->close_reason,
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
                    self->fail_all_pending_on_close();
                    return;
                }
            }
        }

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
    }

    auto h_waiters = std::move(handshake_waiters);
    handshake_waiters.clear();
    auto z_waiters = std::move(zero_rtt_waiters);
    zero_rtt_waiters.clear();

    if (!h_waiters.empty() || !z_waiters.empty()) {
        ConnectError err{
            hook_rejected ? ConnectErrorKind::HookRejected : ConnectErrorKind::ConnectionFailed,
            close_reason.reason.empty() ? "Connection closed before handshake completed"
                                        : close_reason.reason,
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

void ConnectionShared::fail_all_pending_on_close() {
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
    for (;;) {
        auto it = streams.find(id);
        if (it == streams.end() || it->second.reads.empty()) {
            return;
        }

        std::shared_ptr<EndpointCore> locked_core;
        quic::QuicConnection* qc = find_quic_conn(locked_core);

        PendingReadOp& op = it->second.reads.front();

        if (!qc) {
            auto completed = std::move(op);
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
        if (op.mode == PendingReadOp::Mode::Once) {
            chunk_max = op.limit;
        } else if (op.mode == PendingReadOp::Mode::Exact) {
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
            chunk_max = op.limit - op.accumulated.size();
        } else {
            // Mode::ToEnd: read up to remaining + 1 byte without overflowing when limit == SIZE_MAX.
            const size_t rem =
                op.limit >= op.accumulated.size() ? (op.limit - op.accumulated.size()) : 0;
            chunk_max = (rem >= 65536) ? 65536 : (rem + 1);
        }

        auto res = qc->stream_read(id, chunk_max);
        if (locked_core) {
            locked_core->pump_tx();
            locked_core->reschedule_quic_timer();
        }

        if (res.is_err()) {
            auto completed = std::move(op);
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
        const bool conn_dead = closed || is_quic_conn_closing_or_closed(qc);

        if (chunk.data.empty() && !chunk.fin) {
            if (conn_dead) {
                auto completed = std::move(op);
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
    for (;;) {
        auto it = streams.find(id);
        if (it == streams.end() || it->second.writes.empty()) {
            return;
        }

        std::shared_ptr<EndpointCore> locked_core;
        quic::QuicConnection* qc = find_quic_conn(locked_core);

        PendingWriteOp& op = it->second.writes.front();

        if (!qc || closed || is_quic_conn_closing_or_closed(qc)) {
            auto completed = std::move(op);
            it->second.writes.pop_front();
            if (completed.cb) {
                completed.cb(Result<void, quic::StreamError>::err(
                    make_closed_stream_error(*this)));
            }
            continue;
        }

        if (op.offset >= op.data.size()) {
            auto completed = std::move(op);
            it->second.writes.pop_front();
            if (completed.cb) {
                completed.cb(Result<void, quic::StreamError>::ok());
            }
            continue;
        }

        const auto remaining = std::span<const uint8_t>(op.data).subspan(op.offset);
        auto res = qc->stream_write(id, remaining);
        if (locked_core) {
            locked_core->pump_tx();
            locked_core->reschedule_quic_timer();
        }

        if (res.is_err()) {
            auto completed = std::move(op);
            it->second.writes.pop_front();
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

        op.offset += written;
        if (op.offset >= op.data.size()) {
            auto completed = std::move(op);
            it->second.writes.pop_front();
            if (completed.cb) {
                completed.cb(Result<void, quic::StreamError>::ok());
            }
        }
    }
}

void ConnectionShared::pump_accept_bi() {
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
                std::make_pair(SendStream(shared_from_this(), *sid),
                               RecvStream(shared_from_this(), *sid))));
        }
    }
}

void ConnectionShared::pump_accept_uni() {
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
            fn(Result<RecvStream, quic::StreamError>::ok(RecvStream(shared_from_this(), *sid)));
        }
    }
}

void ConnectionShared::pump_datagrams() {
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
    if (!conn_ || id_ < 0) {
        if (cb) {
            cb(Result<void, quic::StreamError>::err(
                quic::StreamError{quic::StreamErrorKind::NotFound, 0, "Invalid stream"}));
        }
        return;
    }
    conn_->streams[id_].writes.push_back(detail::PendingWriteOp{
        std::move(data),
        0,
        std::move(cb),
    });
    conn_->post_pump_writes(id_);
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
    return res;
}

void SendStream::on_stopped(std::function<void(std::optional<uint64_t>)> cb) {
    if (!cb) {
        return;
    }
    if (!conn_ || id_ < 0) {
        cb(std::nullopt);
        return;
    }
    auto& st = conn_->streams[id_];
    if (st.peer_stop_code.has_value() || conn_->closed) {
        const auto code = st.peer_stop_code;
        if (auto c = conn_->core.lock(); c && c->loop) {
            c->loop->post([cb = std::move(cb), code]() mutable { cb(code); });
        } else {
            cb(code);
        }
        return;
    }
    st.stopped_waiters.push_back(std::move(cb));
}

// --- RecvStream ---

RecvStream::RecvStream(std::shared_ptr<detail::ConnectionShared> conn, quic::StreamId id)
    : conn_(std::move(conn)), id_(id) {}

void RecvStream::read(size_t max_bytes,
                      std::function<void(Result<quic::StreamReadResult, quic::StreamError>)> cb) {
    if (!conn_ || id_ < 0) {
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
    conn_->streams[id_].reads.push_back(std::move(op));
    conn_->post_pump_reads(id_);
}

void RecvStream::read_exact(size_t num_bytes,
                            std::function<void(Result<std::vector<uint8_t>, quic::StreamError>)> cb) {
    if (!conn_ || id_ < 0) {
        if (cb) {
            cb(Result<std::vector<uint8_t>, quic::StreamError>::err(
                quic::StreamError{quic::StreamErrorKind::NotFound, 0, "Invalid stream"}));
        }
        return;
    }
    detail::PendingReadOp op;
    op.mode = detail::PendingReadOp::Mode::Exact;
    op.limit = num_bytes;
    op.accumulated.reserve(num_bytes);
    op.cb_vec = std::move(cb);
    conn_->streams[id_].reads.push_back(std::move(op));
    conn_->post_pump_reads(id_);
}

void RecvStream::read_to_end(size_t max_len,
                             std::function<void(Result<std::vector<uint8_t>, quic::StreamError>)> cb) {
    if (!conn_ || id_ < 0) {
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
    conn_->streams[id_].reads.push_back(std::move(op));
    conn_->post_pump_reads(id_);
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
    return shared_ && shared_->established;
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
    if (!shared_) {
        cb(Result<std::pair<SendStream, RecvStream>, quic::StreamError>::err(
            quic::StreamError{quic::StreamErrorKind::ConnectionClosed, 0, "Invalid connection"}));
        return;
    }
    shared_->accept_bi_waiters.push_back(std::move(cb));
    std::weak_ptr<detail::ConnectionShared> weak_self = shared_;
    if (auto c = shared_->core.lock(); c && c->loop) {
        c->loop->post([weak_self]() {
            if (auto s = weak_self.lock()) {
                s->pump_accept_bi();
            }
        });
    } else {
        shared_->pump_accept_bi();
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
    if (!shared_) {
        cb(Result<RecvStream, quic::StreamError>::err(
            quic::StreamError{quic::StreamErrorKind::ConnectionClosed, 0, "Invalid connection"}));
        return;
    }
    shared_->accept_uni_waiters.push_back(std::move(cb));
    std::weak_ptr<detail::ConnectionShared> weak_self = shared_;
    if (auto c = shared_->core.lock(); c && c->loop) {
        c->loop->post([weak_self]() {
            if (auto s = weak_self.lock()) {
                s->pump_accept_uni();
            }
        });
    } else {
        shared_->pump_accept_uni();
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
    if (!shared_) {
        cb(Result<std::vector<uint8_t>, quic::DatagramError>::err(
            quic::DatagramError{quic::DatagramErrorKind::ConnectionClosed, "Invalid connection"}));
        return;
    }
    shared_->datagram_waiters.push_back(std::move(cb));
    std::weak_ptr<detail::ConnectionShared> weak_self = shared_;
    if (auto c = shared_->core.lock(); c && c->loop) {
        c->loop->post([weak_self]() {
            if (auto s = weak_self.lock()) {
                s->pump_datagrams();
            }
        });
    } else {
        shared_->pump_datagrams();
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
    if (!shared_ || shared_->closed) {
        return;
    }
    shared_->closed = true;
    shared_->close_reason = quic::CloseReason{
        quic::CloseKind::LocallyClosed,
        app_error_code,
        0,
        std::string(reason),
        true,
    };

    std::shared_ptr<detail::EndpointCore> locked_core;
    auto* qc = shared_->find_quic_conn(locked_core);
    if (locked_core) {
        locked_core->metrics.connections_closed++;
    }
    if (qc) {
        // Detach on_closed so qc->close() does not fire user callbacks before pump_tx()
        // transmits APPLICATION_CLOSE; pass owned std::string storage in close_reason.reason.
        qc->set_on_closed(nullptr);
        qc->close(app_error_code, shared_->close_reason.reason);
    }
    if (locked_core) {
        locked_core->pump_tx();
        locked_core->reschedule_quic_timer();
    }
    shared_->fail_all_pending_on_close();
}

void Connection::on_closed(std::function<void(const quic::CloseReason&)> cb) {
    if (!cb) {
        return;
    }
    if (!shared_) {
        cb(quic::CloseReason{quic::CloseKind::LocallyClosed, 0, 0, "Invalid connection", true});
        return;
    }
    if (shared_->closed) {
        const auto reason = shared_->close_reason;
        if (auto c = shared_->core.lock(); c && c->loop) {
            c->loop->post([cb = std::move(cb), reason]() mutable { cb(reason); });
        } else {
            cb(reason);
        }
        return;
    }
    shared_->close_waiters.push_back(std::move(cb));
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
    std::shared_ptr<detail::EndpointCore> locked_core;
    auto* qc = shared_->find_quic_conn(locked_core);
    if (!shared_->closed &&
        (shared_->established || (qc && qc->state() == quic::ConnectionState::ZeroRtt))) {
        if (locked_core && locked_core->loop) {
            locked_core->loop->post([cb = std::move(cb), s = shared_]() mutable {
                cb(Result<Connection, ConnectError>::ok(Connection(std::move(s))));
            });
        } else {
            cb(Result<Connection, ConnectError>::ok(Connection(shared_)));
        }
        return;
    }
    if (shared_->closed) {
        if (locked_core && locked_core->loop) {
            locked_core->loop->post([cb = std::move(cb), r = shared_->close_reason]() mutable {
                cb(Result<Connection, ConnectError>::err(ConnectError{
                    ConnectErrorKind::ConnectionFailed,
                    r.reason.empty() ? "Incoming connection closed" : r.reason,
                    r,
                }));
            });
        } else {
            cb(Result<Connection, ConnectError>::err(ConnectError{
                ConnectErrorKind::ConnectionFailed,
                "Incoming connection closed",
                shared_->close_reason,
            }));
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
