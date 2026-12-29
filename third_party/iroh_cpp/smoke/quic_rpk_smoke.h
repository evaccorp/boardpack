#ifndef IROH_SMOKE_QUIC_RPK_SMOKE_H
#define IROH_SMOKE_QUIC_RPK_SMOKE_H

#include <string>

namespace iroh::smoke {

struct SmokeReport {
  bool ok = false;
  std::string error;
  std::string blake3_v1_hex;
  std::string blake3_v3_hex;
  std::string client_endpoint_id_hex;
  std::string server_endpoint_id_hex;
  std::string negotiated_tls_version;
  std::string negotiated_cipher;
  std::string negotiated_group;
  std::string negotiated_alpn;
  int negotiated_client_cert_type = -1;
  int negotiated_server_cert_type = -1;
  bool sni_absent_on_wire = false;
  bool bidi_stream_echo_ok = false;
  bool datagram_ok = false;
  bool wrong_peer_rejected = false;
};

// Runs the complete end-to-end smoke suite:
//   1. BLAKE3 derive_key (iroh relay v1 & v3 handshake contexts)
//   2. OpenSSL Ed25519 keygen, sign/verify, invalid-sig reject, 44-byte SPKI DER
//   3. Two in-memory sans-I/O ngtcp2 v1.27.1 + OpenSSL 4.1.1 endpoints:
//      - TLS 1.3 ONLY, RFC 7250 Raw Public Keys ONLY (client & server)
//      - Mutual Ed25519 authentication, SNI disabled, ALPN "iroh/smoke"
//      - X25519MLKEM768:X25519 key exchange check
//      - Bidirectional QUIC stream echo + RFC 9221 QUIC datagram transfer
//   4. Negative auth check: wrong expected server EndpointId rejects handshake
SmokeReport RunAllSmokeChecks();

}  // namespace iroh::smoke

#endif  // IROH_SMOKE_QUIC_RPK_SMOKE_H
