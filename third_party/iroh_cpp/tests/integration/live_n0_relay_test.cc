#include <gtest/gtest.h>

#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/endpoint/config.hpp"
#include "iroh/endpoint/connection.hpp"
#include "iroh/endpoint/endpoint.hpp"
#include "iroh/io/native.hpp"
#include "iroh/net/discovery/defaults.hpp"
#include "iroh/net/discovery/pkarr_lookup.hpp"

namespace {

using namespace iroh;
using namespace iroh::endpoint;

std::vector<uint8_t> to_bytes(std::string_view s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}

std::string to_str(std::span<const uint8_t> b) {
    return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

/// RAII helper to set/unset an environment variable and restore its previous value on destruction.
class ScopedEnvVar {
public:
    ScopedEnvVar(std::string name, std::optional<std::string> new_value)
        : name_(std::move(name)) {
        const char* cur = std::getenv(name_.c_str());
        if (cur != nullptr) {
            had_prev_ = true;
            prev_value_ = cur;
        }
        apply(new_value);
    }

    ~ScopedEnvVar() {
        if (had_prev_) {
            apply(prev_value_);
        } else {
            apply(std::nullopt);
        }
    }

    ScopedEnvVar(const ScopedEnvVar&) = delete;
    ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;

private:
    void apply(const std::optional<std::string>& val) {
#ifdef _WIN32
        _putenv_s(name_.c_str(), val.has_value() ? val->c_str() : "");
#else
        if (val.has_value()) {
            setenv(name_.c_str(), val->c_str(), 1);
        } else {
            unsetenv(name_.c_str());
        }
#endif
    }

    std::string name_;
    bool had_prev_ = false;
    std::string prev_value_;
};

/// Polls `PkarrResolver` every 500ms until `target_id` resolves with at least one `RelayUrl`,
/// matching `iroh/tests/integration.rs`.
bool wait_for_pkarr_published(io::NativeEventLoop& loop,
                              io::NativeHttpClient& http,
                              const base::EndpointId& target_id,
                              net::PkarrResolverOptions resolver_opts,
                              int64_t timeout_ms,
                              std::string* out_last_error,
                              std::optional<base::RelayUrl>* out_resolved_relay = nullptr) {
    net::PkarrResolver resolver(&http, std::move(resolver_opts));
    bool found = false;
    bool timed_out = false;
    net::ResolveHandle active_handle;

    io::TimerId deadline_timer = loop.schedule_after(timeout_ms, [&]() {
        timed_out = true;
        active_handle.cancel();
        loop.stop();
    });

    io::TimerId poll_timer = io::kInvalidTimerId;
    std::function<void()> attempt_resolve;
    attempt_resolve = [&]() {
        if (found || timed_out) {
            return;
        }
        net::ResolveCallbacks cbs;
        cbs.on_item = [&](net::AddressLookupItem item) {
            auto relays = item.relay_urls();
            if (!relays.empty()) {
                found = true;
                if (out_resolved_relay) {
                    *out_resolved_relay = relays.front();
                }
                loop.stop();
            }
        };
        cbs.on_error = [&](net::AddressLookupError err) {
            if (out_last_error) {
                *out_last_error = err.message;
            }
        };
        cbs.on_complete = [&]() {
            if (!found && !timed_out) {
                poll_timer = loop.schedule_after(500, attempt_resolve);
            }
        };
        resolver.resolve(target_id, std::move(cbs), &active_handle);
    };

    // Wait a tiny bit for initial PUT to hit the Pkarr relay, then start polling.
    poll_timer = loop.schedule_after(300, attempt_resolve);
    loop.run();

    loop.cancel_timer(deadline_timer);
    if (poll_timer != io::kInvalidTimerId) {
        loop.cancel_timer(poll_timer);
    }
    active_handle.cancel();
    return found;
}

/// Runs the event loop until `pred()` is true or `timeout_ms` elapses.
bool run_until(io::NativeEventLoop& loop,
               const std::function<bool()>& pred,
               int64_t timeout_ms) {
    if (pred()) {
        return true;
    }
    bool timed_out = false;
    io::TimerId deadline = loop.schedule_after(timeout_ms, [&]() {
        timed_out = true;
        loop.stop();
    });
    // Also periodically check predicate as a safety net.
    io::TimerId ticker = io::kInvalidTimerId;
    std::function<void()> check;
    check = [&]() {
        if (pred() || timed_out) {
            loop.stop();
            return;
        }
        ticker = loop.schedule_after(50, check);
    };
    ticker = loop.schedule_after(50, check);
    loop.run();
    loop.cancel_timer(deadline);
    if (ticker != io::kInvalidTimerId) {
        loop.cancel_timer(ticker);
    }
    return pred();
}

void close_endpoints_cleanly(io::NativeEventLoop& loop, Endpoint& a, Endpoint& b) {
    bool a_done = false;
    bool b_done = false;
    a.close([&]() {
        a_done = true;
        if (a_done && b_done) {
            loop.stop();
        }
    });
    b.close([&]() {
        b_done = true;
        if (a_done && b_done) {
            loop.stop();
        }
    });
    run_until(loop, [&]() { return a_done && b_done; }, 5'000);
}

std::string diagnose_relay_status(io::NativeEventLoop& loop,
                                  io::NativeHttpClient& http,
                                  const Endpoint& ep,
                                  const char* name) {
    std::string out = std::string(name) + " (id=" + ep.id().fmt_short() + "): ";
    auto st = ep.home_relay_status();
    if (!st.has_value()) {
        out += "no home_relay_status";
        if (auto rep = ep.net_report(); rep.has_value()) {
            out += " (net_report relays=" + std::to_string(rep->relay_latency.entries().size()) + ")";
        } else {
            out += " (no net_report yet)";
        }
        // Probe the first configured relay directly to surface exact socket/TLS/firewall error.
        auto urls = ep.relay_map().urls();
        if (!urls.empty()) {
            auto ping_url = urls.front().join("ping");
            if (ping_url.is_ok()) {
                bool done = false;
                io::HttpResponse resp;
                io::HttpRequest req;
                req.method = io::HttpMethod::kGet;
                req.url = ping_url.value();
                req.timeout_ms = 3'000;
                http.send(std::move(req), [&](io::HttpResponse r) {
                    resp = std::move(r);
                    done = true;
                    loop.stop();
                });
                run_until(loop, [&]() { return done; }, 3'500);
                if (done) {
                    out += " direct_probe(" + ping_url.value() + ")=" +
                           (resp.error.ok() ? ("HTTP " + std::to_string(resp.status_code))
                                            : ("ERR[" + resp.error.message + "]"));
                } else {
                    out += " direct_probe(" + ping_url.value() + ")=TIMEOUT";
                }
            }
        }
        return out;
    }
    out += "url=" + st->url.to_string() + " state=";
    switch (st->state.kind()) {
        case net::relay_transport::RelayConnectionState::Kind::Connecting:
            out += "Connecting";
            break;
        case net::relay_transport::RelayConnectionState::Kind::Connected:
            out += "Connected";
            break;
        case net::relay_transport::RelayConnectionState::Kind::Disconnected:
            out += "Disconnected";
            break;
    }
    if (st->state.last_failure() != nullptr) {
        out += " last_failure=\"" + st->state.last_failure()->message() + "\"";
    }
    return out;
}

/// Shared end-to-end live n0.computer relay + Pkarr test runner used for both Staging & Production.
void run_live_n0_endpoint_id_transfer(bool staging) {
    ScopedEnvVar env_guard(std::string(net::defaults::kEnvForceStagingRelays),
                           staging ? std::optional<std::string>("1") : std::nullopt);

    io::NativeEventLoop loop;
    io::NativeHttpClient http(&loop);
    io::NativeWebSocketClient ws(&loop);

    const std::string_view kEchoAlpn = "echo";
    const RelayMode mode = staging ? RelayMode::staging() : RelayMode::default_mode();

    auto client_res = Endpoint::builder(Preset::N0)
                          .relay_mode(mode)
                          .bind(loop, http, ws);
    ASSERT_TRUE(client_res.is_ok()) << "client bind failed: " << client_res.error().message;
    Endpoint client = std::move(client_res.value());

    auto server_res = Endpoint::builder(Preset::N0)
                          .relay_mode(mode)
                          .alpns({to_bytes(kEchoAlpn)})
                          .bind(loop, http, ws);
    ASSERT_TRUE(server_res.is_ok()) << "server bind failed: " << server_res.error().message;
    Endpoint server = std::move(server_res.value());

    const char* env_label = staging ? "staging" : "production";
    std::cout << "[live-" << env_label << "] started client=" << client.id().fmt_short()
              << " server=" << server.id().fmt_short() << "\n"
              << std::flush;

    // 1. Wait for BOTH server and client to connect to their home relays.
    bool server_online = false;
    bool client_online = false;
    server.online([&]() {
        server_online = true;
        if (server_online && client_online) {
            loop.stop();
        }
    });
    client.online([&]() {
        client_online = true;
        if (server_online && client_online) {
            loop.stop();
        }
    });

    ASSERT_TRUE(run_until(loop, [&]() { return server_online && client_online; }, 25'000))
        << "Endpoints did not come online in time! "
        << diagnose_relay_status(loop, http, server, "server") << " | "
        << diagnose_relay_status(loop, http, client, "client");

    ASSERT_TRUE(server.home_relay_status().has_value());
    ASSERT_TRUE(client.home_relay_status().has_value());
    std::cout << "[live-" << env_label << "] online! server_relay="
              << server.home_relay_status()->url.to_string()
              << " client_relay=" << client.home_relay_status()->url.to_string() << "\n"
              << std::flush;

    // 2. Start server accept loop echoing TWO bidi streams ("Hello, World!" + 32 KiB) and 1 datagram.
    std::optional<Connection> server_conn;
    std::string server_error;
    bool server_stream1_done = false;
    bool server_stream2_done = false;
    bool server_dgram_done = false;
    int server_streams_accepted = 0;

    std::function<void(Connection)> accept_next_server_stream;
    accept_next_server_stream = [&](Connection conn) {
        conn.accept_bi([&, conn](Result<std::pair<SendStream, RecvStream>, quic::StreamError> res) {
            if (res.is_err()) {
                if (server_streams_accepted < 2) {
                    server_error = "server accept_bi failed: " + res.error().message;
                    loop.stop();
                }
                return;
            }
            const int idx = ++server_streams_accepted;
            auto [send, recv] = std::move(res.value());
            recv.read_to_end(128 * 1024, [&, conn, send, idx](
                                             Result<std::vector<uint8_t>, quic::StreamError> r) mutable {
                if (r.is_err()) {
                    server_error = "server read_to_end failed: " + r.error().message;
                    loop.stop();
                    return;
                }
                send.write_all(std::move(r.value()),
                               [&, send, idx](Result<void, quic::StreamError> w) mutable {
                                   if (w.is_err()) {
                                       server_error = "server write_all failed: " + w.error().message;
                                       loop.stop();
                                       return;
                                   }
                                   auto f = send.finish();
                                   if (f.is_err()) {
                                       server_error = "server finish failed: " + f.error().message;
                                       loop.stop();
                                       return;
                                   }
                                   if (idx == 1) {
                                       server_stream1_done = true;
                                   } else if (idx == 2) {
                                       server_stream2_done = true;
                                   }
                               });
            });
            if (idx < 2) {
                accept_next_server_stream(conn);
            }
        });
    };

    server.accept([&](std::optional<Incoming> incoming) {
        if (!incoming.has_value()) {
            return;
        }
        incoming->accept([&](Result<Connection, ConnectError> res) {
            if (res.is_err()) {
                server_error = "server incoming accept failed: " + res.error().message;
                loop.stop();
                return;
            }
            server_conn = res.value();
            accept_next_server_stream(*server_conn);
            server_conn->read_datagram(
                [&](Result<std::vector<uint8_t>, quic::DatagramError> dres) {
                    if (dres.is_err()) {
                        server_error = "server read_datagram failed: " + dres.error().message;
                        loop.stop();
                        return;
                    }
                    auto sres = server_conn->send_datagram(dres.value());
                    if (sres.is_err()) {
                        server_error = "server send_datagram failed: " + sres.error().message;
                        loop.stop();
                        return;
                    }
                    server_dgram_done = true;
                });
        });
    });

    // 3. Wait until server's Pkarr record is live on the Pkarr HTTP relay.
    std::string pkarr_err;
    std::optional<base::RelayUrl> resolved_relay;
    auto resolver_opts = staging ? net::PkarrResolverOptions::n0_staging()
                                 : net::PkarrResolverOptions::n0_prod();
    ASSERT_TRUE(wait_for_pkarr_published(
        loop, http, server.id(), std::move(resolver_opts), 20'000, &pkarr_err, &resolved_relay))
        << "Pkarr record for server " << server.id().to_z32()
        << " was not published in time! last_err=" << pkarr_err;
    ASSERT_TRUE(resolved_relay.has_value());
    std::cout << "[live-" << env_label << "] Pkarr published! z32=" << server.id().to_z32()
              << " resolved_relay=" << resolved_relay->to_string() << "\n"
              << std::flush;

    // 4. Dial server by EndpointId ONLY (resolved via PkarrResolver!).
    std::optional<Connection> client_conn;
    std::string client_error;
    bool connect_finished = false;
    client.connect(server.id(), kEchoAlpn, [&](Result<Connection, ConnectError> res) {
        connect_finished = true;
        if (res.is_err()) {
            client_error = "client connect failed: " + res.error().message;
        } else {
            client_conn = std::move(res.value());
        }
        loop.stop();
    });

    ASSERT_TRUE(run_until(loop, [&]() { return connect_finished || !server_error.empty(); }, 25'000))
        << "Client connect timed out! server_err=" << server_error
        << " | " << diagnose_relay_status(loop, http, client, "client")
        << " | " << diagnose_relay_status(loop, http, server, "server");
    ASSERT_TRUE(server_error.empty()) << server_error;
    ASSERT_TRUE(client_error.empty()) << client_error;
    ASSERT_TRUE(client_conn.has_value());

    // Wait for server side accept callback to also observe established Connection.
    ASSERT_TRUE(run_until(loop, [&]() { return server_conn.has_value() || !server_error.empty(); },
                          10'000))
        << "Server accept did not complete! " << server_error;
    ASSERT_TRUE(server_error.empty()) << server_error;

    // 5. Verify mutual Ed25519 RFC 7250 RPK + TLS 1.3 + Post-Quantum Hybrid X25519MLKEM768.
    EXPECT_EQ(client_conn->remote_id(), server.id());
    EXPECT_EQ(server_conn->remote_id(), client.id());
    EXPECT_EQ(client_conn->tls_version(), "TLSv1.3");
    EXPECT_EQ(server_conn->tls_version(), "TLSv1.3");
    EXPECT_EQ(client_conn->negotiated_group(), "X25519MLKEM768");
    EXPECT_EQ(server_conn->negotiated_group(), "X25519MLKEM768");
    EXPECT_EQ(to_str(client_conn->alpn()), kEchoAlpn);
    EXPECT_EQ(to_str(server_conn->alpn()), kEchoAlpn);

    std::cout << "[live-" << env_label << "] QUIC established! tls=" << client_conn->tls_version()
              << " cipher=" << client_conn->cipher_name()
              << " group=" << client_conn->negotiated_group()
              << " rtt_us=" << client_conn->rtt_us() << "\n"
              << std::flush;

    // 6. Stream 1: "Hello, World!" (exact upstream `iroh/tests/integration.rs` payload).
    auto bi1 = client_conn->open_bi();
    ASSERT_TRUE(bi1.is_ok()) << bi1.error().message;
    auto [send1, recv1] = std::move(bi1.value());

    bool s1_done = false;
    std::vector<uint8_t> s1_response;
    send1.write_all("Hello, World!", [&](Result<void, quic::StreamError> w) {
        if (w.is_err()) {
            client_error = "stream1 write_all failed: " + w.error().message;
            loop.stop();
            return;
        }
        auto f = send1.finish();
        if (f.is_err()) {
            client_error = "stream1 finish failed: " + f.error().message;
            loop.stop();
        }
    });
    recv1.read_to_end(10'000, [&](Result<std::vector<uint8_t>, quic::StreamError> r) {
        if (r.is_err()) {
            client_error = "stream1 read_to_end failed: " + r.error().message;
        } else {
            s1_response = std::move(r.value());
        }
        s1_done = true;
        loop.stop();
    });

    ASSERT_TRUE(run_until(loop, [&]() { return s1_done || !client_error.empty() || !server_error.empty(); },
                          20'000))
        << "Stream 1 echo timed out!";
    ASSERT_TRUE(client_error.empty()) << client_error;
    ASSERT_TRUE(server_error.empty()) << server_error;
    EXPECT_EQ(to_str(s1_response), "Hello, World!");

    // 7. Stream 2: 32 KiB deterministic binary payload over live relay.
    std::vector<uint8_t> big_payload(32 * 1024);
    for (size_t i = 0; i < big_payload.size(); ++i) {
        big_payload[i] = static_cast<uint8_t>((i * 73 + 19) & 0xff);
    }
    auto bi2 = client_conn->open_bi();
    ASSERT_TRUE(bi2.is_ok()) << bi2.error().message;
    auto [send2, recv2] = std::move(bi2.value());

    bool s2_done = false;
    std::vector<uint8_t> s2_response;
    send2.write_all(big_payload, [&](Result<void, quic::StreamError> w) {
        if (w.is_err()) {
            client_error = "stream2 write_all failed: " + w.error().message;
            loop.stop();
            return;
        }
        auto f = send2.finish();
        if (f.is_err()) {
            client_error = "stream2 finish failed: " + f.error().message;
            loop.stop();
        }
    });
    recv2.read_to_end(64 * 1024, [&](Result<std::vector<uint8_t>, quic::StreamError> r) {
        if (r.is_err()) {
            client_error = "stream2 read_to_end failed: " + r.error().message;
        } else {
            s2_response = std::move(r.value());
        }
        s2_done = true;
        loop.stop();
    });

    ASSERT_TRUE(run_until(loop, [&]() { return s2_done || !client_error.empty() || !server_error.empty(); },
                          25'000))
        << "Stream 2 (32 KiB) echo timed out!";
    ASSERT_TRUE(client_error.empty()) << client_error;
    ASSERT_TRUE(server_error.empty()) << server_error;
    EXPECT_EQ(s2_response, big_payload);

    // 8. RFC 9221 QUIC Datagram roundtrip over live relay.
    const auto dgram_payload = to_bytes("iroh-cpp live QUIC datagram!");
    bool dgram_done = false;
    std::vector<uint8_t> dgram_response;
    client_conn->read_datagram([&](Result<std::vector<uint8_t>, quic::DatagramError> r) {
        if (r.is_err()) {
            client_error = "client read_datagram failed: " + r.error().message;
        } else {
            dgram_response = std::move(r.value());
        }
        dgram_done = true;
        loop.stop();
    });
    auto dsend = client_conn->send_datagram(dgram_payload);
    ASSERT_TRUE(dsend.is_ok()) << dsend.error().message;

    ASSERT_TRUE(run_until(loop, [&]() { return dgram_done || !client_error.empty() || !server_error.empty(); },
                          15'000))
        << "Datagram echo timed out!";
    ASSERT_TRUE(client_error.empty()) << client_error;
    ASSERT_TRUE(server_error.empty()) << server_error;
    EXPECT_EQ(dgram_response, dgram_payload);
    EXPECT_TRUE(server_stream1_done);
    EXPECT_TRUE(server_stream2_done);
    EXPECT_TRUE(server_dgram_done);

    // 9. Graceful APPLICATION_CLOSE and clean Endpoint teardown.
    bool server_saw_close = false;
    quic::CloseReason server_close_reason;
    server_conn->on_closed([&](const quic::CloseReason& cr) {
        server_saw_close = true;
        server_close_reason = cr;
        loop.stop();
    });
    client_conn->close(1, "thank you, bye");
    ASSERT_TRUE(run_until(loop, [&]() { return server_saw_close; }, 10'000));
    EXPECT_EQ(server_close_reason.kind, quic::CloseKind::Application);
    EXPECT_EQ(server_close_reason.error_code, 1u);
    EXPECT_EQ(server_close_reason.reason, "thank you, bye");

    close_endpoints_cleanly(loop, client, server);
    std::cout << "[live-" << env_label << "] PASS (Hello+32KiB+datagram+graceful close)\n"
              << std::flush;
}

// ============================================================================
// Live n0.computer E2E Tests
// ============================================================================

TEST(LiveN0RelayTest, SimpleEndpointIdBasedConnectionTransferStaging) {
    run_live_n0_endpoint_id_transfer(/*staging=*/true);
}

TEST(LiveN0RelayTest, SimpleEndpointIdBasedConnectionTransferProduction) {
    run_live_n0_endpoint_id_transfer(/*staging=*/false);
}

TEST(LiveN0RelayTest, CrossRelayAndZeroRttOverLiveN0Staging) {
    ScopedEnvVar env_guard(std::string(net::defaults::kEnvForceStagingRelays),
                           std::optional<std::string>("1"));

    io::NativeEventLoop loop;
    io::NativeHttpClient http(&loop);
    io::NativeWebSocketClient ws(&loop);

    const std::string_view kAlpn = "iroh-cpp/cross-relay-0rtt";
    const base::RelayUrl na_east = net::defaults::staging::default_na_east_relay();
    const base::RelayUrl eu = net::defaults::staging::default_eu_relay();

    // Endpoint A pinned to NA East; Endpoint B pinned to EU.
    auto client_res = Endpoint::builder(Preset::N0)
                          .relay_mode(RelayMode::custom_urls({na_east}))
                          .bind(loop, http, ws);
    ASSERT_TRUE(client_res.is_ok()) << client_res.error().message;
    Endpoint client = std::move(client_res.value());

    auto server_res = Endpoint::builder(Preset::N0)
                          .relay_mode(RelayMode::custom_urls({eu}))
                          .alpns({to_bytes(kAlpn)})
                          .incoming_filter([](const quic::IncomingInitialInfo&) {
                              return quic::IncomingAction::AcceptZeroRtt;
                          })
                          .bind(loop, http, ws);
    ASSERT_TRUE(server_res.is_ok()) << server_res.error().message;
    Endpoint server = std::move(server_res.value());

    bool client_online = false;
    bool server_online = false;
    client.online([&]() {
        client_online = true;
        if (client_online && server_online) loop.stop();
    });
    server.online([&]() {
        server_online = true;
        if (client_online && server_online) loop.stop();
    });

    ASSERT_TRUE(run_until(loop, [&]() { return client_online && server_online; }, 25'000))
        << "Cross-relay endpoints did not come online! "
        << diagnose_relay_status(loop, http, client, "client(NA)") << " | "
        << diagnose_relay_status(loop, http, server, "server(EU)");

    ASSERT_TRUE(client.home_relay_status().has_value());
    ASSERT_TRUE(server.home_relay_status().has_value());
    EXPECT_EQ(client.home_relay_status()->url, na_east);
    EXPECT_EQ(server.home_relay_status()->url, eu);
    std::cout << "[live-cross-relay] client(NA)=" << client.home_relay_status()->url.to_string()
              << " server(EU)=" << server.home_relay_status()->url.to_string() << "\n"
              << std::flush;

    // Wait for server's EU relay URL to be published on staging Pkarr.
    std::string pkarr_err;
    std::optional<base::RelayUrl> resolved_relay;
    ASSERT_TRUE(wait_for_pkarr_published(loop, http, server.id(),
                                         net::PkarrResolverOptions::n0_staging(), 20'000,
                                         &pkarr_err, &resolved_relay))
        << "Pkarr publish for EU server failed: " << pkarr_err;
    ASSERT_TRUE(resolved_relay.has_value());
    EXPECT_EQ(*resolved_relay, eu);

    // Server accept loop: accepts 2 sequential connections (conn1 1-RTT, conn2 0-RTT),
    // echoing one bidi stream per connection.
    std::string server_error;
    std::vector<Connection> server_conns;
    std::function<void()> accept_loop;
    accept_loop = [&]() {
        server.accept([&](std::optional<Incoming> incoming) {
            if (!incoming.has_value()) {
                return;
            }
            incoming->accept([&](Result<Connection, ConnectError> res) {
                if (res.is_err()) {
                    server_error = "server accept failed: " + res.error().message;
                    loop.stop();
                    return;
                }
                Connection conn = res.value();
                server_conns.push_back(conn);
                conn.accept_bi([&, conn](
                                   Result<std::pair<SendStream, RecvStream>, quic::StreamError> sres) {
                    if (sres.is_err()) {
                        server_error = "server accept_bi failed: " + sres.error().message;
                        loop.stop();
                        return;
                    }
                    auto [send, recv] = std::move(sres.value());
                    recv.read_to_end(16 * 1024,
                                     [&, send](Result<std::vector<uint8_t>, quic::StreamError> r) mutable {
                                         if (r.is_err()) {
                                             server_error = "server read failed: " + r.error().message;
                                             loop.stop();
                                             return;
                                         }
                                         send.write_all(std::move(r.value()),
                                                        [&, send](Result<void, quic::StreamError> w) mutable {
                                                            if (w.is_err()) {
                                                                server_error =
                                                                    "server write failed: " + w.error().message;
                                                                loop.stop();
                                                                return;
                                                            }
                                                            (void)send.finish();
                                                        });
                                     });
                });
                if (server_conns.size() < 2) {
                    accept_loop();
                }
            });
        });
    };
    accept_loop();

    // Helper to dial, echo a message, and return the established Connection.
    auto dial_and_echo = [&](std::string_view msg,
                             std::optional<Connection>& out_conn) -> bool {
        std::string cli_err;
        bool connected = false;
        client.connect_with_opts(
            server.id(),
            std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(kAlpn.data()), kAlpn.size()),
            ConnectOptions{}.with_allow_0rtt(true),
            [&](Result<Connection, ConnectError> res) {
                connected = true;
                if (res.is_err()) {
                    cli_err = res.error().message;
                } else {
                    out_conn = res.value();
                }
                loop.stop();
            });
        if (!run_until(loop, [&]() { return connected || !server_error.empty(); }, 25'000)) {
            ADD_FAILURE() << "connect timed out; server_error=" << server_error;
            return false;
        }
        if (!cli_err.empty() || !server_error.empty() || !out_conn.has_value()) {
            ADD_FAILURE() << "connect failed: client=" << cli_err << " server=" << server_error;
            return false;
        }

        auto bi = out_conn->open_bi();
        if (bi.is_err()) {
            ADD_FAILURE() << "open_bi failed: " << bi.error().message;
            return false;
        }
        auto [send, recv] = std::move(bi.value());
        bool echo_done = false;
        std::vector<uint8_t> echo_data;
        send.write_all(msg, [&](Result<void, quic::StreamError> w) {
            if (w.is_err()) {
                cli_err = w.error().message;
                loop.stop();
                return;
            }
            (void)send.finish();
        });
        recv.read_to_end(16 * 1024, [&](Result<std::vector<uint8_t>, quic::StreamError> r) {
            if (r.is_err()) {
                cli_err = r.error().message;
            } else {
                echo_data = std::move(r.value());
            }
            echo_done = true;
            loop.stop();
        });
        if (!run_until(loop, [&]() { return echo_done || !cli_err.empty() || !server_error.empty(); },
                       20'000)) {
            ADD_FAILURE() << "echo timed out";
            return false;
        }
        EXPECT_TRUE(cli_err.empty()) << cli_err;
        EXPECT_TRUE(server_error.empty()) << server_error;
        EXPECT_EQ(to_str(echo_data), msg);
        return cli_err.empty() && server_error.empty() && to_str(echo_data) == msg;
    };

    // Connection 1 (cross-region NA East -> EU, full 1-RTT handshake, receives NewSessionTicket).
    std::optional<Connection> conn1;
    ASSERT_TRUE(dial_and_echo("cross-region-1rtt", conn1));
    EXPECT_FALSE(conn1->is_0rtt_attempted());
    EXPECT_EQ(conn1->remote_id(), server.id());
    EXPECT_EQ(conn1->negotiated_group(), "X25519MLKEM768");

    // Pump briefly to ensure server's NewSessionTicket CRYPTO frame has been processed, then close.
    run_until(loop, []() { return false; }, 250);
    conn1->close(0, "conn1 done");
    run_until(loop, []() { return false; }, 200);

    // Connection 2 (cross-region NA East -> EU, TLS 1.3 0-RTT resumption!).
    std::optional<Connection> conn2;
    ASSERT_TRUE(dial_and_echo("cross-region-0rtt", conn2));
    EXPECT_TRUE(conn2->is_0rtt_attempted());
    EXPECT_TRUE(conn2->is_0rtt_accepted());
    EXPECT_EQ(conn2->remote_id(), server.id());
    EXPECT_EQ(conn2->negotiated_group(), "X25519MLKEM768");

    std::cout << "[live-cross-relay] PASS! conn1(1-RTT) + conn2(0-RTT accepted="
              << conn2->is_0rtt_accepted() << ", group=" << conn2->negotiated_group()
              << ", rtt_us=" << conn2->rtt_us() << ")\n"
              << std::flush;

    conn2->close(0, "conn2 done");
    close_endpoints_cleanly(loop, client, server);
}

// ============================================================================
// Bonus Interop Hook: Native C++ Echo Peer (`--native-echo-peer` / `IROH_NATIVE_ECHO_PEER=1`)
// Allows Real Chrome Browser WASM to dial this native C++ Endpoint over live n0 staging relay!
// ============================================================================

int run_native_echo_peer(bool use_prod) {
    ScopedEnvVar env_guard(std::string(net::defaults::kEnvForceStagingRelays),
                           use_prod ? std::nullopt : std::optional<std::string>("1"));

    io::NativeEventLoop loop;
    io::NativeHttpClient http(&loop);
    io::NativeWebSocketClient ws(&loop);

    const std::string_view kInteropAlpn = "iroh-cpp/interop/1";
    const RelayMode mode = use_prod ? RelayMode::default_mode() : RelayMode::staging();

    auto ep_res = Endpoint::builder(Preset::N0)
                      .relay_mode(mode)
                      .alpns({to_bytes(kInteropAlpn)})
                      .bind(loop, http, ws);
    if (ep_res.is_err()) {
        std::cerr << "[native-echo-peer] bind failed: " << ep_res.error().message << "\n"
                  << std::flush;
        return 2;
    }
    Endpoint ep = std::move(ep_res.value());

    bool is_online = false;
    ep.online([&]() {
        is_online = true;
        loop.stop();
    });
    if (!run_until(loop, [&]() { return is_online; }, 25'000)) {
        std::cerr << "[native-echo-peer] failed to come online: "
                  << diagnose_relay_status(loop, http, ep, "peer") << "\n"
                  << std::flush;
        return 3;
    }

    // Wait for Pkarr record to be live before printing READY so remote Chrome WASM can resolve it.
    std::string pkarr_err;
    auto resolver_opts = use_prod ? net::PkarrResolverOptions::n0_prod()
                                  : net::PkarrResolverOptions::n0_staging();
    if (!wait_for_pkarr_published(loop, http, ep.id(), std::move(resolver_opts), 20'000,
                                  &pkarr_err)) {
        std::cerr << "[native-echo-peer] Pkarr publish timed out: " << pkarr_err << "\n"
                  << std::flush;
        return 4;
    }

    const std::string home_relay =
        ep.home_relay_status().has_value() ? ep.home_relay_status()->url.to_string() : "";
    std::cout << "READY " << ep.id().to_string() << " " << home_relay << "\n" << std::flush;

    bool peer_done = false;
    int exit_code = 0;

    std::function<void(Connection)> read_dgram_loop;
    read_dgram_loop = [&](Connection conn) {
        conn.read_datagram(
            [&, conn](Result<std::vector<uint8_t>, quic::DatagramError> res) mutable {
                if (res.is_err()) {
                    return;
                }
                (void)conn.send_datagram(res.value());
                read_dgram_loop(conn);
            });
    };

    std::function<void(Connection)> accept_bi_loop;
    accept_bi_loop = [&](Connection conn) {
        conn.accept_bi([&, conn](
                           Result<std::pair<SendStream, RecvStream>, quic::StreamError> sres) {
            if (sres.is_err()) {
                return;
            }
            auto [send, recv] = std::move(sres.value());
            recv.read_to_end(1024 * 1024,
                             [send](Result<std::vector<uint8_t>, quic::StreamError> r) mutable {
                                 if (r.is_err()) {
                                     return;
                                 }
                                 send.write_all(std::move(r.value()),
                                                [send](Result<void, quic::StreamError> w) mutable {
                                                    if (w.is_ok()) {
                                                        (void)send.finish();
                                                    }
                                                });
                             });
            accept_bi_loop(conn);
        });
    };

    ep.accept([&](std::optional<Incoming> incoming) {
        if (!incoming.has_value()) {
            peer_done = true;
            loop.stop();
            return;
        }
        incoming->accept([&](Result<Connection, ConnectError> cres) {
            if (cres.is_err()) {
                std::cerr << "[native-echo-peer] accept failed: " << cres.error().message << "\n"
                          << std::flush;
                exit_code = 5;
                peer_done = true;
                loop.stop();
                return;
            }
            Connection conn = cres.value();
            accept_bi_loop(conn);
            read_dgram_loop(conn);
            conn.on_closed([&](const quic::CloseReason&) {
                peer_done = true;
                loop.stop();
            });
        });
    });

    if (!run_until(loop, [&]() { return peer_done; }, 60'000)) {
        std::cerr << "[native-echo-peer] timed out waiting for external peer\n" << std::flush;
        exit_code = 6;
    }

    bool ep_closed = false;
    ep.close([&]() {
        ep_closed = true;
        loop.stop();
    });
    run_until(loop, [&]() { return ep_closed; }, 3'000);

    if (exit_code == 0) {
        std::cout << "DONE\n" << std::flush;
    }
    return exit_code;
}

}  // namespace

int main(int argc, char** argv) {
    bool echo_peer_mode = false;
    bool use_prod = false;

    if (const char* env = std::getenv("IROH_NATIVE_ECHO_PEER");
        env != nullptr && env[0] != '\0' && std::strcmp(env, "0") != 0) {
        echo_peer_mode = true;
    }
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--native-echo-peer") == 0) {
            echo_peer_mode = true;
        } else if (std::strcmp(argv[i], "--prod") == 0) {
            use_prod = true;
        }
    }

    if (echo_peer_mode) {
        return run_native_echo_peer(use_prod);
    }

    testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
