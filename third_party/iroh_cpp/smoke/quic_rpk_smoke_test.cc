#include "smoke/quic_rpk_smoke.h"

#include <gtest/gtest.h>
#include <iostream>

TEST(QuicRpkSmokeTest, FullBlake3Ed25519QuicRpkHandshakeAndTransfer) {
  const auto report = iroh::smoke::RunAllSmokeChecks();

  std::cout << "[smoke] tls=" << report.negotiated_tls_version
            << " cipher=" << report.negotiated_cipher
            << " group=" << report.negotiated_group
            << " alpn=" << report.negotiated_alpn
            << " client_cert_type=" << report.negotiated_client_cert_type
            << " server_cert_type=" << report.negotiated_server_cert_type
            << " sni_absent=" << report.sni_absent_on_wire
            << " bidi_ok=" << report.bidi_stream_echo_ok
            << " dgram_ok=" << report.datagram_ok
            << " wrong_peer_rejected=" << report.wrong_peer_rejected
            << "\n";

  ASSERT_TRUE(report.ok) << report.error;
  EXPECT_EQ(report.negotiated_tls_version, "TLSv1.3");
  EXPECT_EQ(report.negotiated_group, "X25519MLKEM768");
  EXPECT_EQ(report.negotiated_alpn, "iroh/smoke");
  EXPECT_EQ(report.negotiated_client_cert_type, 2);  // RFC 7250 RawPublicKey
  EXPECT_EQ(report.negotiated_server_cert_type, 2);  // RFC 7250 RawPublicKey
  EXPECT_TRUE(report.sni_absent_on_wire);
  EXPECT_TRUE(report.bidi_stream_echo_ok);
  EXPECT_TRUE(report.datagram_ok);
  EXPECT_TRUE(report.wrong_peer_rejected);
  EXPECT_EQ(report.blake3_v1_hex.size(), 64u);
  EXPECT_EQ(report.blake3_v3_hex.size(), 64u);
  EXPECT_EQ(report.client_endpoint_id_hex.size(), 64u);
  EXPECT_EQ(report.server_endpoint_id_hex.size(), 64u);
}
