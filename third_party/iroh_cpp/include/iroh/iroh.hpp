#pragma once

// Public umbrella header for iroh-cpp (targeting n0-computer/iroh v1.7.0).

// Layer 1: base
#include "iroh/base/encoding.hpp"
#include "iroh/base/endpoint_addr.hpp"
#include "iroh/base/key.hpp"
#include "iroh/base/postcard.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/base/result.hpp"
#include "iroh/base/varint.hpp"

// Layer 2: dns
#include "iroh/dns/attrs.hpp"
#include "iroh/dns/dns_wire.hpp"
#include "iroh/dns/endpoint_info.hpp"
#include "iroh/dns/pkarr.hpp"

// Layer 3: relay
#include "iroh/relay/client_session.hpp"
#include "iroh/relay/http.hpp"
#include "iroh/relay/key_cache.hpp"
#include "iroh/relay/ping_tracker.hpp"
#include "iroh/relay/protos/common.hpp"
#include "iroh/relay/protos/handshake.hpp"
#include "iroh/relay/protos/relay.hpp"
#include "iroh/relay/relay_map.hpp"

// Layer 4: quic
#include "iroh/quic/connection.hpp"
#include "iroh/quic/endpoint_engine.hpp"
#include "iroh/quic/mapped_addrs.hpp"
#include "iroh/quic/tls.hpp"
#include "iroh/quic/transport_config.hpp"

// Layer 5: net
#include "iroh/net/discovery/address_lookup.hpp"
#include "iroh/net/discovery/defaults.hpp"
#include "iroh/net/discovery/memory_lookup.hpp"
#include "iroh/net/discovery/pkarr_lookup.hpp"
#include "iroh/net/net_report/net_report.hpp"
#include "iroh/net/net_report/probes.hpp"
#include "iroh/net/net_report/report.hpp"
#include "iroh/net/relay_transport/active_relay_actor.hpp"
#include "iroh/net/relay_transport/relay_actor.hpp"
#include "iroh/net/relay_transport/relay_status.hpp"
#include "iroh/net/relay_transport/relay_transport.hpp"
#include "iroh/net/routing/biased_rtt_path_selector.hpp"
#include "iroh/net/routing/path_state.hpp"
#include "iroh/net/routing/remote_map.hpp"
#include "iroh/net/routing/test_transport.hpp"

// Layer 6: endpoint & protocol
#include "iroh/endpoint/config.hpp"
#include "iroh/endpoint/connection.hpp"
#include "iroh/endpoint/endpoint.hpp"
#include "iroh/endpoint/hooks.hpp"
#include "iroh/protocol/router.hpp"

// Layer 7: abstract I/O interfaces (+ platform adapter when linked via //:iroh)
#include "iroh/io/error.hpp"
#include "iroh/io/event_loop.hpp"
#include "iroh/io/http_client.hpp"
#include "iroh/io/websocket.hpp"

#if defined(__EMSCRIPTEN__)
#  if defined(__has_include)
#    if __has_include("iroh/io/wasm.hpp")
#      include "iroh/io/wasm.hpp"
#    endif
#  endif
#else
#  if defined(__has_include)
#    if __has_include("iroh/io/native.hpp")
#      include "iroh/io/native.hpp"
#    endif
#  endif
#endif
