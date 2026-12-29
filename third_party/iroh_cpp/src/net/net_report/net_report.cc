#include "iroh/net/net_report/net_report.hpp"

#include <algorithm>
#include <utility>

#include "iroh/net/discovery/defaults.hpp"

namespace iroh::net::net_report {
namespace {

bool has_unsafe_probe_url_chars(std::string_view s) noexcept {
    for (char c : s) {
        const unsigned char uc = static_cast<unsigned char>(c);
        if (uc <= 0x20U || uc >= 0x7FU || c == '\\') {
            return true;
        }
    }
    return false;
}

bool probe_url_has_userinfo(std::string_view serialized) noexcept {
    const size_t sep = serialized.find("://");
    if (sep == std::string_view::npos) {
        return true;
    }
    const std::string_view rest = serialized.substr(sep + 3);
    const size_t auth_end = rest.find_first_of("/?#");
    const std::string_view authority =
        (auth_end == std::string_view::npos) ? rest : rest.substr(0, auth_end);
    return authority.empty() || authority.find('@') != std::string_view::npos;
}

std::optional<std::string> validate_probe_relay_url(const base::RelayUrl& relay) {
    const std::string_view scheme = relay.scheme();
    if (scheme != "http" && scheme != "https") {
        return "Unsupported relay URL scheme for HTTP probe: " + std::string(scheme);
    }
    const std::string_view serialized = relay.as_str();
    if (serialized.empty() || relay.host().empty() ||
        has_unsafe_probe_url_chars(serialized) || has_unsafe_probe_url_chars(relay.path()) ||
        probe_url_has_userinfo(serialized)) {
        return "Unsafe relay URL for HTTP probe (userinfo, backslash, or control/whitespace chars)";
    }
    return std::nullopt;
}

}  // namespace

std::optional<std::string> relay_tls_server_name(const base::RelayUrl& relay) {
    const std::string_view host = relay.host();
    if (host.empty()) {
        return std::nullopt;
    }
    return std::string(host);
}

io::RequestHandle measure_https_latency(
    io::EventLoop* loop,
    io::HttpClient* http_client,
    const base::RelayUrl& relay,
    std::function<void(Result<HttpsProbeReport, HttpsProbeError>)> callback,
    int64_t timeout_ms) {
    using ProbeResult = Result<HttpsProbeReport, HttpsProbeError>;
    struct MeasureState {
        bool finished = false;
        bool cancelled = false;
        io::RequestHandle inner;
        std::function<void(ProbeResult)> cb;
    };

    auto ms = std::make_shared<MeasureState>();
    ms->cb = std::move(callback);

    auto outer_state = std::make_shared<io::RequestHandle::State>();
    outer_state->on_cancel = [ms]() {
        ms->cancelled = true;
        ms->cb = {};
        auto inner = std::move(ms->inner);
        ms->inner = io::RequestHandle{};
        inner.cancel();
    };

    if (!loop) {
        if (!ms->cancelled && !ms->finished) {
            ms->finished = true;
            auto cb = std::move(ms->cb);
            if (cb) {
                cb(ProbeResult::err(HttpsProbeError{
                    HttpsProbeErrorKind::HttpRequest,
                    "EventLoop is null",
                    0,
                }));
            }
        }
        return io::RequestHandle(outer_state);
    }

    std::optional<std::string> url_err = validate_probe_relay_url(relay);
    Result<std::string, base::RelayUrlParseError> joined =
        url_err.has_value()
            ? Result<std::string, base::RelayUrlParseError>::err(
                  base::RelayUrlParseError{*url_err})
            : relay.join(kRelayProbeRelativePath);
    if (joined.is_ok() &&
        (has_unsafe_probe_url_chars(joined.value()) || probe_url_has_userinfo(joined.value()))) {
        joined = Result<std::string, base::RelayUrlParseError>::err(
            base::RelayUrlParseError{"Constructed probe URL contains unsafe chars or userinfo"});
    }
    if (joined.is_err() || !http_client) {
        HttpsProbeError err = joined.is_err()
                                  ? HttpsProbeError{HttpsProbeErrorKind::InvalidUrl,
                                                    joined.error().message, 0}
                                  : HttpsProbeError{HttpsProbeErrorKind::HttpRequest,
                                                    "HttpClient is null", 0};
        loop->post([ms, err = std::move(err)]() mutable {
            if (ms->finished || ms->cancelled) {
                return;
            }
            ms->finished = true;
            auto cb = std::move(ms->cb);
            if (cb) {
                cb(ProbeResult::err(std::move(err)));
            }
        });
        return io::RequestHandle(outer_state);
    }

    io::HttpRequest req;
    req.method = io::HttpMethod::kGet;
    req.url = std::move(joined.value());
    req.timeout_ms = timeout_ms > 0 ? timeout_ms : kProbesTimeoutMs;
    req.max_response_bytes = kMaxHttpsProbeBodyBytes;

    const int64_t start_us = loop->now_monotonic_us();
    auto inner = http_client->send(
        std::move(req),
        [ms, loop, relay, start_us](io::HttpResponse resp) {
            if (ms->finished || ms->cancelled) {
                return;
            }
            ms->finished = true;
            auto cb = std::move(ms->cb);
            ms->inner = io::RequestHandle{};
            if (!cb) {
                return;
            }

            const int64_t now_us = loop->now_monotonic_us();
            const int64_t latency_us = now_us > start_us ? (now_us - start_us) : 0;

            if (!resp.error.ok()) {
                cb(ProbeResult::err(HttpsProbeError{
                    HttpsProbeErrorKind::HttpRequest,
                    resp.error.message,
                    resp.status_code,
                }));
                return;
            }
            if (!resp.ok()) {
                cb(ProbeResult::err(HttpsProbeError{
                    HttpsProbeErrorKind::InvalidResponse,
                    "Error response from server " + std::to_string(resp.status_code),
                    resp.status_code,
                }));
                return;
            }
            // Response body (even > kMaxHttpsProbeBodyBytes) is drained/discarded safely.
            cb(ProbeResult::ok(HttpsProbeReport{relay, latency_us}));
        });

    if (ms->cancelled) {
        inner.cancel();
    } else if (!ms->finished) {
        ms->inner = std::move(inner);
    }

    return io::RequestHandle(outer_state);
}

// --- ReportHistory ---

void ReportHistory::add_report_history_and_set_preferred_relay(Report& report, int64_t now_us) {
    std::optional<base::RelayUrl> prev_relay;
    if (last_.has_value()) {
        prev_relay = last_->preferred_relay;
        if (!report.mapping_varies_by_dest_ipv4.has_value()) {
            report.mapping_varies_by_dest_ipv4 = last_->mapping_varies_by_dest_ipv4;
        }
        if (!report.mapping_varies_by_dest_ipv6.has_value()) {
            report.mapping_varies_by_dest_ipv6 = last_->mapping_varies_by_dest_ipv6;
        }
    }

    constexpr int64_t kMaxAgeUs = kReportHistoryMaxAgeMs * 1'000;
    RelayLatencies best_recent;

    for (auto it = prev_.begin(); it != prev_.end();) {
        const int64_t age_us = now_us > it->first ? (now_us - it->first) : 0;
        if (age_us > kMaxAgeUs) {
            it = prev_.erase(it);
            continue;
        }
        best_recent.merge(it->second.relay_latency);
        ++it;
    }
    best_recent.merge(report.relay_latency);

    int64_t best_any_us = 0;
    int64_t old_relay_cur_latency_us = 0;
    report.preferred_relay.reset();

    for (const auto& entry : report.relay_latency.entries()) {
        if (prev_relay.has_value() && entry.url == *prev_relay) {
            old_relay_cur_latency_us = entry.latency_us;
        }
        const auto best = best_recent.get(entry.url);
        if (best.has_value() && (!report.preferred_relay.has_value() || *best < best_any_us)) {
            best_any_us = *best;
            report.preferred_relay = entry.url;
        }
    }

    if (prev_relay.has_value() && report.preferred_relay != prev_relay &&
        old_relay_cur_latency_us > 0 && best_any_us > (old_relay_cur_latency_us / 3) * 2) {
        report.preferred_relay = prev_relay;
    }

    prev_[now_us] = report;
    last_ = report;
}

bool ReportHistory::should_do_full(bool is_major, int64_t now_us) const noexcept {
    constexpr int64_t kFullIntervalUs = kFullReportIntervalMs * 1'000;
    const int64_t elapsed_us = now_us > last_full_us_ ? (now_us - last_full_us_) : 0;
    bool do_full = is_major || next_full_ || elapsed_us > kFullIntervalUs;
    if (!do_full && last_.has_value() && !last_->has_udp() &&
        last_->captive_portal == std::optional<bool>(true)) {
        do_full = true;
    }
    return do_full;
}

void ReportHistory::begin_full_report(int64_t now_us) noexcept {
    last_.reset();
    next_full_ = false;
    last_full_us_ = now_us;
}

// --- ReportHandle ---

void ReportHandle::cancel() {
    if (!control_ || control_->cancelled) {
        return;
    }
    control_->cancelled = true;
    auto fn = std::move(control_->on_cancel);
    control_->on_cancel = {};
    if (fn) {
        fn();
    }
}

bool ReportHandle::is_cancelled() const noexcept {
    return control_ && control_->cancelled;
}

// --- ReportGen ---

ReportHandle ReportGen::run(io::EventLoop* loop,
                            io::HttpClient* http_client,
                            const ProbePlan& plan,
                            std::function<void(Report)> on_complete,
                            int64_t probes_timeout_ms,
                            int64_t overall_timeout_ms) {
    struct AttemptState {
        io::TimerId delay_timer = io::kInvalidTimerId;
        io::RequestHandle req_handle;
        bool finished = false;
    };

    struct SetState {
        Probe proto = Probe::Https;
        bool done = false;
        size_t remaining_attempts = 0;
        std::vector<AttemptState> attempts;
    };

    struct RunState {
        io::EventLoop* loop = nullptr;
        io::HttpClient* http_client = nullptr;
        int64_t start_us = 0;
        int64_t probes_timeout_ms = kProbesTimeoutMs;
        bool finished = false;
        bool cancelled = false;
        io::TimerId probes_timer = io::kInvalidTimerId;
        io::TimerId overall_timer = io::kInvalidTimerId;
        size_t completed_sets = 0;
        std::vector<SetState> sets;
        Report report;
        std::function<void(Report)> on_complete;

        void cancel_set(SetState& set) {
            for (auto& attempt : set.attempts) {
                if (loop && attempt.delay_timer != io::kInvalidTimerId) {
                    loop->cancel_timer(attempt.delay_timer);
                    attempt.delay_timer = io::kInvalidTimerId;
                }
                auto h = std::move(attempt.req_handle);
                attempt.req_handle = io::RequestHandle{};
                h.cancel();
            }
        }

        void cancel_all() {
            if (loop && probes_timer != io::kInvalidTimerId) {
                loop->cancel_timer(probes_timer);
                probes_timer = io::kInvalidTimerId;
            }
            if (loop && overall_timer != io::kInvalidTimerId) {
                loop->cancel_timer(overall_timer);
                overall_timer = io::kInvalidTimerId;
            }
            for (auto& set : sets) {
                cancel_set(set);
            }
        }

        void finish() {
            if (finished || cancelled) {
                return;
            }
            finished = true;
            cancel_all();
            auto cb = std::move(on_complete);
            on_complete = {};
            Report out = std::move(report);
            if (cb) {
                cb(std::move(out));
            }
        }
    };

    auto state = std::make_shared<RunState>();
    state->loop = loop;
    state->http_client = http_client;
    state->probes_timeout_ms = probes_timeout_ms > 0 ? probes_timeout_ms : kProbesTimeoutMs;
    state->on_complete = std::move(on_complete);

    auto control = std::make_shared<ReportHandle::Control>();
    control->on_cancel = [state]() {
        if (state->cancelled || state->finished) {
            return;
        }
        state->cancelled = true;
        state->on_complete = {};
        state->cancel_all();
    };

    if (!loop) {
        state->finish();
        return ReportHandle(control);
    }

    // Collect executable HTTPS probe sets.
    std::vector<const ProbeSet*> active_sets;
    for (const auto& probe_set : plan.sets()) {
        if (probe_set.proto() == Probe::Https && !probe_set.is_empty()) {
            active_sets.push_back(&probe_set);
        }
    }

    if (active_sets.empty() || !http_client) {
        loop->post([state]() { state->finish(); });
        return ReportHandle(control);
    }

    state->start_us = loop->now_monotonic_us();
    const int64_t eff_overall_ms =
        overall_timeout_ms > 0 ? overall_timeout_ms : kOverallReportTimeoutMs;

    state->overall_timer = loop->schedule_after(eff_overall_ms, [state]() {
        state->overall_timer = io::kInvalidTimerId;
        state->finish();
    });
    state->probes_timer = loop->schedule_after(state->probes_timeout_ms, [state]() {
        state->probes_timer = io::kInvalidTimerId;
        state->finish();
    });

    state->sets.resize(active_sets.size());
    for (size_t set_idx = 0; set_idx < active_sets.size(); ++set_idx) {
        const auto& src_set = *active_sets[set_idx];
        auto& dst_set = state->sets[set_idx];
        dst_set.proto = src_set.proto();
        dst_set.remaining_attempts = src_set.params().size();
        dst_set.attempts.resize(src_set.params().size());

        for (size_t attempt_idx = 0; attempt_idx < src_set.params().size(); ++attempt_idx) {
            const auto& entry = src_set.params()[attempt_idx];
            const base::RelayUrl relay = entry.relay;
            const int64_t delay_ms = entry.delay_ms > 0 ? entry.delay_ms : 0;

            dst_set.attempts[attempt_idx].delay_timer = loop->schedule_after(
                delay_ms,
                [state, set_idx, attempt_idx, relay]() {
                    if (state->finished || state->cancelled) {
                        return;
                    }
                    auto& s = state->sets[set_idx];
                    auto& a = s.attempts[attempt_idx];
                    a.delay_timer = io::kInvalidTimerId;
                    if (s.done || a.finished) {
                        return;
                    }

                    const int64_t elapsed_ms =
                        std::max<int64_t>(0, (state->loop->now_monotonic_us() - state->start_us) / 1'000);
                    const int64_t rem_ms = std::max<int64_t>(1, state->probes_timeout_ms - elapsed_ms);

                    auto handle = measure_https_latency(
                        state->loop,
                        state->http_client,
                        relay,
                        [state, set_idx, attempt_idx](
                            Result<HttpsProbeReport, HttpsProbeError> res) {
                            if (state->finished || state->cancelled) {
                                return;
                            }
                            auto& set_ref = state->sets[set_idx];
                            if (set_ref.done) {
                                return;
                            }
                            auto& attempt_ref = set_ref.attempts[attempt_idx];
                            if (attempt_ref.finished) {
                                return;
                            }
                            attempt_ref.finished = true;
                            attempt_ref.req_handle = io::RequestHandle{};

                            if (res.is_ok()) {
                                set_ref.done = true;
                                state->completed_sets++;
                                state->cancel_set(set_ref);
                                state->report.update(ProbeReport::https(std::move(res.value())));
                                if (state->completed_sets >= state->sets.size()) {
                                    state->finish();
                                }
                            } else {
                                if (set_ref.remaining_attempts > 0) {
                                    set_ref.remaining_attempts--;
                                }
                                if (set_ref.remaining_attempts == 0) {
                                    set_ref.done = true;
                                    state->completed_sets++;
                                    if (state->completed_sets >= state->sets.size()) {
                                        state->finish();
                                    }
                                }
                            }
                        },
                        rem_ms);

                    if (state->finished || state->cancelled || s.done || a.finished) {
                        handle.cancel();
                    } else {
                        a.req_handle = std::move(handle);
                    }
                });
        }
    }

    return ReportHandle(control);
}

// --- NetReportClient ---

struct NetReportClient::State {
    io::EventLoop* loop = nullptr;
    io::HttpClient* http_client = nullptr;
    std::vector<base::RelayUrl> relays;
    NetReportConfig config;
    ReportHistory history;
    bool stopped = false;
    WatcherId next_watcher_id = 1;
    std::map<WatcherId, WatchCallback> watchers;
    uint64_t next_run_id = 1;
    std::map<uint64_t, ReportHandle> active_runs;

    State(io::EventLoop* l,
          io::HttpClient* h,
          std::vector<base::RelayUrl> r,
          NetReportConfig c)
        : loop(l),
          http_client(h),
          relays(std::move(r)),
          config(c),
          history(l ? l->now_monotonic_us() : 0) {}
};

NetReportClient::NetReportClient(io::EventLoop* loop,
                                 io::HttpClient* http_client,
                                 std::vector<base::RelayUrl> relays,
                                 NetReportConfig config)
    : state_(std::make_shared<State>(loop, http_client, std::move(relays), config)) {}

NetReportClient NetReportClient::with_default_relays(io::EventLoop* loop,
                                                     io::HttpClient* http_client,
                                                     NetReportConfig config) {
    return NetReportClient(loop, http_client, defaults::default_relay_urls(), config);
}

NetReportClient::~NetReportClient() {
    stop();
}

ReportHandle NetReportClient::get_report(bool is_major, ReportCallback on_complete) {
    if (!state_ || state_->stopped) {
        auto ctrl = std::make_shared<ReportHandle::Control>();
        ctrl->cancelled = true;
        return ReportHandle(ctrl);
    }

    auto st = state_;
    const int64_t now_us = st->loop ? st->loop->now_monotonic_us() : 0;
    if (st->history.should_do_full(is_major, now_us)) {
        st->history.begin_full_report(now_us);
    }

    const auto protos = st->config.as_protocols();
    const ProbePlan plan =
        st->history.last().has_value()
            ? ProbePlan::with_last_report(st->relays, *st->history.last(), protos)
            : ProbePlan::initial(st->relays, protos);

    const uint64_t run_id = st->next_run_id++;
    auto done_flag = std::make_shared<bool>(false);

    auto inner_handle = ReportGen::run(
        st->loop,
        st->http_client,
        plan,
        [st, run_id, done_flag, cb = std::move(on_complete)](Report report) mutable {
            *done_flag = true;
            st->active_runs.erase(run_id);
            if (st->stopped) {
                return;
            }
            const int64_t finish_us = st->loop ? st->loop->now_monotonic_us() : 0;
            st->history.add_report_history_and_set_preferred_relay(report, finish_us);

            // Snapshot watcher IDs and callbacks to guarantee re-entrancy safety.
            std::vector<std::pair<WatcherId, WatchCallback>> snapshot;
            snapshot.reserve(st->watchers.size());
            for (const auto& [id, fn] : st->watchers) {
                if (fn) {
                    snapshot.emplace_back(id, fn);
                }
            }
            const Report report_copy = report;
            for (auto& [id, fn] : snapshot) {
                if (st->stopped) {
                    break;
                }
                if (st->watchers.find(id) == st->watchers.end()) {
                    continue;
                }
                fn(report_copy);
            }

            if (!st->stopped && cb) {
                auto local_cb = std::move(cb);
                local_cb(std::move(report));
            }
        });

    auto outer_ctrl = std::make_shared<ReportHandle::Control>();
    std::weak_ptr<State> weak_st = st;
    outer_ctrl->on_cancel = [weak_st, run_id, inner_handle]() mutable {
        if (auto locked = weak_st.lock()) {
            locked->active_runs.erase(run_id);
        }
        inner_handle.cancel();
    };

    if (!*done_flag && !st->stopped) {
        st->active_runs[run_id] = inner_handle;
    }

    return ReportHandle(outer_ctrl);
}

NetReportClient::WatcherId NetReportClient::watch_report(WatchCallback callback) {
    if (!state_ || state_->stopped) {
        return 0;
    }
    const WatcherId id = state_->next_watcher_id++;
    state_->watchers.emplace(id, std::move(callback));
    return id;
}

void NetReportClient::unwatch_report(WatcherId id) {
    if (!state_) {
        return;
    }
    state_->watchers.erase(id);
}

void NetReportClient::set_relays(std::vector<base::RelayUrl> relays) {
    if (!state_) {
        return;
    }
    state_->relays = std::move(relays);
    state_->history.set_next_full(true);
}

const std::vector<base::RelayUrl>& NetReportClient::relays() const noexcept {
    static const std::vector<base::RelayUrl> kEmpty;
    return state_ ? state_->relays : kEmpty;
}

const NetReportConfig& NetReportClient::config() const noexcept {
    static const NetReportConfig kDefault;
    return state_ ? state_->config : kDefault;
}

std::set<Probe> NetReportClient::protocols() const {
    return state_ ? state_->config.as_protocols() : std::set<Probe>{};
}

const std::optional<Report>& NetReportClient::last_report() const noexcept {
    static const std::optional<Report> kEmpty;
    return state_ ? state_->history.last() : kEmpty;
}

ReportHistory& NetReportClient::history() noexcept {
    return state_->history;
}

const ReportHistory& NetReportClient::history() const noexcept {
    return state_->history;
}

void NetReportClient::add_report_history_and_set_preferred_relay(Report& report) {
    if (!state_) {
        return;
    }
    const int64_t now_us = state_->loop ? state_->loop->now_monotonic_us() : 0;
    state_->history.add_report_history_and_set_preferred_relay(report, now_us);
}

void NetReportClient::stop() {
    if (!state_ || state_->stopped) {
        return;
    }
    state_->stopped = true;
    auto runs = std::move(state_->active_runs);
    state_->active_runs.clear();
    state_->watchers.clear();
    for (auto& [id, handle] : runs) {
        handle.cancel();
    }
}

}  // namespace iroh::net::net_report
