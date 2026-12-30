#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/dns/endpoint_info.hpp"
#include "iroh/endpoint/config.hpp"
#include "iroh/endpoint/connection.hpp"
#include "iroh/endpoint/hooks.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/io/http_client.hpp"
#include "iroh/io/websocket.hpp"
#include "iroh/net/discovery/address_lookup.hpp"
#include "iroh/net/discovery/pkarr_lookup.hpp"
#include "iroh/net/net_report/net_report.hpp"
#include "iroh/net/relay_transport/relay_transport.hpp"
#include "iroh/net/routing/biased_rtt_path_selector.hpp"
#include "iroh/net/routing/remote_map.hpp"
#include "iroh/net/routing/test_transport.hpp"
#include "iroh/quic/connection.hpp"
#include "iroh/quic/endpoint_engine.hpp"
#include "iroh/quic/mapped_addrs.hpp"
#include "iroh/relay/relay_map.hpp"

namespace iroh::endpoint::detail {

struct RelayPeerKey {
    base::RelayUrl relay_url;
    base::EndpointId peer_id;

    auto operator<=>(const RelayPeerKey& other) const = default;
};

struct EndpointCore;

struct PendingReadOp {
    enum class Mode {
        Once,
        Exact,
        ToEnd,
    };
    Mode mode = Mode::Once;
    size_t limit = 0;
    std::vector<uint8_t> accumulated;
    std::function<void(Result<quic::StreamReadResult, quic::StreamError>)> cb_once;
    std::function<void(Result<std::vector<uint8_t>, quic::StreamError>)> cb_vec;
};

struct PendingWriteOp {
    std::vector<uint8_t> data;
    size_t offset = 0;
    std::function<void(Result<void, quic::StreamError>)> cb;
};

struct StreamWaiterState {
    std::deque<PendingReadOp> reads;
    std::deque<PendingWriteOp> writes;
    size_t pending_write_bytes = 0;
    std::vector<std::function<void(std::optional<uint64_t>)>> stopped_waiters;
    std::optional<uint64_t> peer_stop_code;
    bool stopped_notified = false;
    bool pumping_reads = false;
    bool reads_dirty = false;
    bool pumping_writes = false;
    bool writes_dirty = false;
};

struct ConnectionShared : std::enable_shared_from_this<ConnectionShared> {
    std::weak_ptr<EndpointCore> core;
    quic::ConnectionId stable_id = 0;
    bool is_server = false;

    // Cached metadata (always safe to read even after QUIC connection is reaped).
    std::optional<base::EndpointId> remote_id;
    std::vector<uint8_t> alpn;
    std::string negotiated_group;
    std::string tls_version;
    std::string cipher_name;
    bool is_0rtt_attempted = false;
    bool is_0rtt_accepted = false;
    bool handshake_completed_seen = false;
    bool after_handshake_hooks_passed = false;
    bool established = false;
    bool closed = false;
    bool hook_rejected = false;
    std::string hook_reject_message;
    quic::CloseReason close_reason;

    LocalTransportAddr local_addr;
    std::optional<base::TransportAddr> remote_addr;
    std::optional<base::EndpointId> transport_claimed_peer_id;
    bool remote_addr_validated = false;
    bool remote_path_recorded = false;

    std::set<RelayPeerKey> pinned_relay_keys;
    std::set<base::CustomAddr> pinned_custom_keys;

    // Pending async write queue accounting & bounds (ASTRA6-CROSS-3).
    size_t total_pending_write_bytes = 0;
    size_t max_pending_write_ops_per_stream = 1024;
    size_t max_pending_write_bytes_per_stream = 4ULL * 1024ULL * 1024ULL;
    size_t max_pending_write_bytes_per_connection = 5ULL * 1024ULL * 1024ULL;

    // Pending async waiters (all callbacks copied/moved to locals before invocation).
    std::vector<std::function<void(Result<Connection, ConnectError>)>> handshake_waiters;
    std::vector<std::function<void(Result<Connection, ConnectError>)>> zero_rtt_waiters;
    std::deque<std::function<void(Result<std::pair<SendStream, RecvStream>, quic::StreamError>)>>
        accept_bi_waiters;
    std::deque<std::function<void(Result<RecvStream, quic::StreamError>)>> accept_uni_waiters;
    std::deque<std::function<void(Result<std::vector<uint8_t>, quic::DatagramError>)>>
        datagram_waiters;
    std::vector<std::function<void(const quic::CloseReason&)>> close_waiters;
    std::map<quic::StreamId, StreamWaiterState> streams;
    std::deque<quic::StreamId> stopped_stream_order;

    quic::QuicConnection* find_quic_conn(std::shared_ptr<EndpointCore>& out_core) const;
    void refresh_cached_info(quic::QuicConnection* qc);
    void attach_quic_callbacks(quic::QuicConnection* qc);

    void init_write_queue_limits(const quic::QuicTransportConfig& cfg);
    bool verify_claimed_peer_id(const std::shared_ptr<EndpointCore>& c,
                                quic::QuicConnection* live_qc);
    void record_remote_path(const std::shared_ptr<EndpointCore>& c);
    void abandon_remote_path_if_last(const std::shared_ptr<EndpointCore>& c);
    void release_pending_write_bytes(StreamWaiterState& st, size_t n) noexcept;
    bool run_after_handshake_hooks(const std::shared_ptr<EndpointCore>& c,
                                   quic::QuicConnection* live_qc);
    void on_0rtt_ready();
    void on_handshake_completed();
    void on_closed(const quic::CloseReason& reason);
    void deliver_close_notifications();
    void maybe_erase_stream_state(quic::StreamId id);
    void pump_stream_reads(quic::StreamId id);
    void pump_stream_writes(quic::StreamId id);
    void pump_accept_bi();
    void pump_accept_uni();
    void pump_datagrams();
    void fail_all_pending_on_close();
    void post_pump_reads(quic::StreamId id);
    void post_pump_writes(quic::StreamId id);
};

struct EndpointCore : std::enable_shared_from_this<EndpointCore> {
    io::EventLoop* loop = nullptr;
    io::HttpClient* http_client = nullptr;
    io::WebSocketClient* ws_client = nullptr;

    base::SecretKey secret_key;
    base::EndpointId local_id;
    bool relay_disabled = false;
    bool has_server_alpns = false;
    relay::RelayMap relay_map;
    std::optional<dns::UserData> user_data;

    net::BiasedRttPathSelector path_selector;
    std::vector<std::shared_ptr<EndpointHooks>> hooks;
    quic::IncomingFilter user_incoming_filter;

    // Core sub-layers.
    std::unique_ptr<quic::QuicEndpoint> quic_endpoint;
    std::unique_ptr<net::relay_transport::RelayTransport> relay_transport;
    std::unique_ptr<net::net_report::NetReportClient> net_report_client;
    net::AddressLookupServices address_lookup;
    std::vector<std::shared_ptr<net::PkarrPublisher>> owned_pkarr_publishers;
    std::unique_ptr<net::RemoteMap> remote_map;
    std::vector<std::shared_ptr<net::TestTransport>> custom_transports;

    // Mapped address tables bridging QuicEndpoint <-> RelayTransport / TestTransport.
    quic::AddrMap<RelayPeerKey, quic::RelayMappedAddr> relay_addr_map;
    quic::AddrMap<base::CustomAddr, quic::CustomMappedAddr> custom_addr_map;
    std::map<quic::ConnectionId, std::shared_ptr<ConnectionShared>> connections;

    // Temporary context set around QuicEndpoint::handle_packet so on_incoming_connection
    // records accurate local/remote transport addresses and Retry validation status.
    LocalTransportAddr last_incoming_local_addr;
    std::optional<base::TransportAddr> last_incoming_remote_addr;
    std::optional<base::EndpointId> last_incoming_peer_id;
    std::optional<RelayPeerKey> last_incoming_relay_key;
    std::optional<base::CustomAddr> last_incoming_custom_key;
    bool last_incoming_validated = false;

    // Incoming connection queue & waiters (bounded against pre-accept DoS).
    static constexpr size_t kMaxPendingIncoming = 256;
    std::deque<std::shared_ptr<ConnectionShared>> pending_incoming;
    std::deque<std::function<void(std::optional<Incoming>)>> accept_waiters;
    size_t in_flight_accept_posts = 0;

    // Watchers & state snapshots.
    bool closed = false;
    bool close_completed = false;
    bool was_ever_online = false;
    std::optional<base::EndpointAddr> last_published_addr;
    std::optional<net::net_report::Report> last_net_report;
    std::vector<std::function<void()>> online_waiters;
    std::vector<std::function<void()>> close_waiters;

    uint64_t next_watcher_id = 1;
    std::map<uint64_t, std::function<void(const base::EndpointAddr&)>> addr_watchers;
    std::map<uint64_t, std::function<void(const net::net_report::Report&)>> net_report_watchers;
    std::map<uint64_t,
             std::function<void(const std::optional<net::relay_transport::RelayStatus>&)>>
        home_relay_watchers;

    // Reusable relay recv buffers & scheduling state.
    bool relay_drain_scheduled = false;
    bool tx_pumping = false;
    io::TimerId quic_timer = io::kInvalidTimerId;
    uint64_t home_relay_sub_id = 0;
    net::net_report::NetReportClient::WatcherId net_report_sub_id = 0;
    std::vector<std::vector<uint8_t>> relay_rx_storage;

    // In-flight address lookup handles for pending connect() calls.
    struct ActiveLookup {
        net::ResolveHandle handle;
        std::function<void()> on_endpoint_closed;
    };
    uint64_t next_lookup_id = 1;
    std::map<uint64_t, ActiveLookup> active_lookups;

    EndpointMetrics metrics;

    ~EndpointCore();

    uint64_t now_ns() const noexcept;
    base::EndpointAddr compute_addr() const;
    std::optional<base::TransportAddr> resolve_mapped_addr(const base::SocketAddr& addr) const;
    std::optional<base::SocketAddr> to_mapped_socket_addr(
        const base::EndpointId& peer_id,
        const base::TransportAddr& transport_addr);
    bool is_usable_transport_addr(const base::TransportAddr& addr) const;
    std::shared_ptr<net::TestTransport> find_custom_transport_for(
        const base::CustomAddr& dst) const;

    void pin_connection_relay_key(ConnectionShared& cs, const RelayPeerKey& key);
    void pin_connection_custom_key(ConnectionShared& cs, const base::CustomAddr& key);
    void unpin_connection_keys(ConnectionShared& cs);
    void pump_tx();
    void reap_closed();
    void reschedule_quic_timer();
    void schedule_drain_relay_recv();
    void drain_relay_recv();
    void handle_test_transport_packet(const std::shared_ptr<net::TestTransport>& transport,
                                      net::TestPacket pkt);
    void on_incoming_quic_connection(quic::QuicConnection* qc);
    void on_home_relay_status_changed(
        const std::optional<net::relay_transport::RelayStatus>& status);
    void on_net_report_updated(const net::net_report::Report& report);
    void maybe_publish_addr();
    void start_quic_connect(const base::EndpointAddr& resolved_addr,
                            std::vector<std::vector<uint8_t>> all_alpns,
                            bool allow_0rtt,
                            std::optional<quic::QuicTransportConfig> transport_config_override,
                            std::function<void(Result<Connection, ConnectError>)> cb);
    void start_close(std::function<void()> on_done);
};

}  // namespace iroh::endpoint::detail
