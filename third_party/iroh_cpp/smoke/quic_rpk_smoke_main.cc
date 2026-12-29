#include "smoke/quic_rpk_smoke.h"

#include <iostream>

int main() {
  const auto report = iroh::smoke::RunAllSmokeChecks();
  std::cout << "iroh-cpp QUIC+TLS1.3+RFC7250-RPK+BLAKE3 smoke:\n"
            << "  ok:                  " << (report.ok ? "true" : "false") << "\n"
            << "  blake3_v1:           " << report.blake3_v1_hex << "\n"
            << "  blake3_v3:           " << report.blake3_v3_hex << "\n"
            << "  client_endpoint_id:  " << report.client_endpoint_id_hex << "\n"
            << "  server_endpoint_id:  " << report.server_endpoint_id_hex << "\n"
            << "  tls_version:         " << report.negotiated_tls_version << "\n"
            << "  cipher:              " << report.negotiated_cipher << "\n"
            << "  group:               " << report.negotiated_group << "\n"
            << "  alpn:                " << report.negotiated_alpn << "\n"
            << "  client_cert_type:    " << report.negotiated_client_cert_type << "\n"
            << "  server_cert_type:    " << report.negotiated_server_cert_type << "\n"
            << "  sni_absent_on_wire:  " << (report.sni_absent_on_wire ? "true" : "false") << "\n"
            << "  bidi_stream_echo_ok: " << (report.bidi_stream_echo_ok ? "true" : "false") << "\n"
            << "  datagram_ok:         " << (report.datagram_ok ? "true" : "false") << "\n"
            << "  wrong_peer_rejected: " << (report.wrong_peer_rejected ? "true" : "false") << "\n";
  if (!report.ok) {
    std::cerr << "SMOKE FAILED: " << report.error << "\n";
    return 1;
  }
  return 0;
}
