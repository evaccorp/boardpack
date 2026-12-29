#include "iroh/quic/tls.hpp"

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include "iroh/base/key.hpp"
#include "iroh/quic/transport_config.hpp"

namespace iroh::quic {
namespace {

// Matches `iroh/src/tls/name.rs`: test_roundtrip
TEST(TlsNameTest, TestRoundtrip) {
    auto key = base::SecretKey::generate();
    auto endpoint_id = key.public_key();
    std::string encoded = encode_sni_name(endpoint_id);
    EXPECT_TRUE(encoded.ends_with(".iroh.invalid"));
    auto decoded = decode_sni_name(encoded);
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(*decoded, endpoint_id);
}

// Matches `iroh/src/tls/name.rs`: test_snapshot
TEST(TlsNameTest, TestSnapshot) {
    std::array<uint8_t, 32> zeros{};
    auto key = base::SecretKey::from_bytes(zeros);
    EXPECT_EQ(encode_sni_name(key.public_key()),
              "7dl2ff6emqi2qol3l382krodedij45bn3nh479hqo14a32qpr8kg.iroh.invalid");
    auto decoded =
        decode_sni_name("7dl2ff6emqi2qol3l382krodedij45bn3nh479hqo14a32qpr8kg.iroh.invalid");
    ASSERT_TRUE(decoded.has_value());
    EXPECT_EQ(*decoded, key.public_key());
}

TEST(TlsNameTest, RejectsMalformedNames) {
    EXPECT_EQ(decode_sni_name(""), std::nullopt);
    EXPECT_EQ(decode_sni_name(".iroh.invalid"), std::nullopt);
    EXPECT_EQ(decode_sni_name("a.b.iroh.invalid"), std::nullopt);
    EXPECT_EQ(decode_sni_name("7dl2ff6emqi2qol3l382krodedij45bn3nh479hqo14a32qpr8kg.iroh.com"),
              std::nullopt);
    EXPECT_EQ(decode_sni_name("notbase32!.iroh.invalid"), std::nullopt);
    // Uppercase is not valid BASE32_DNSSEC (which is lowercase 0-9a-v).
    EXPECT_EQ(decode_sni_name("7DL2FF6EMQI2QOL3L382KRODEDIJ45BN3NH479HQO14A32QPR8KG.iroh.invalid"),
              std::nullopt);
}

TEST(TlsConfigTest, KeyExchangeGroupDefaultsAndStrings) {
    QuicTransportConfig cfg;
    EXPECT_EQ(cfg.key_exchange_groups, KeyExchangeGroup::PostQuantumHybrid);
    EXPECT_EQ(cfg.keep_alive_interval.count(), 5000);
    EXPECT_EQ(cfg.max_idle_timeout.count(), 30000);
    EXPECT_EQ(cfg.initial_mtu, 1200);
    EXPECT_EQ(cfg.max_udp_payload_size, 1452);
    EXPECT_EQ(cfg.max_concurrent_bidi_streams, 100u);
    EXPECT_EQ(cfg.max_concurrent_uni_streams, 100u);
    EXPECT_EQ(cfg.initial_max_data, 1280ULL * 1024ULL);
    EXPECT_EQ(cfg.initial_max_stream_data, 1024ULL * 1024ULL);
    EXPECT_EQ(cfg.max_datagram_frame_size, 65535u);
    EXPECT_TRUE(cfg.enable_0rtt);
    EXPECT_TRUE(cfg.validate().is_ok());

    EXPECT_EQ(key_exchange_groups_list(KeyExchangeGroup::PostQuantumHybrid),
              "X25519MLKEM768:X25519:P-256:P-384");
    EXPECT_EQ(key_exchange_groups_list(KeyExchangeGroup::Classical), "X25519:P-256:P-384");
}

TEST(TlsConfigTest, EncodeAlpnWireValidation) {
    EXPECT_TRUE(TlsContext::encode_alpn_wire({}).is_err());
    EXPECT_TRUE(TlsContext::encode_alpn_wire({{}}).is_err());
    EXPECT_TRUE(TlsContext::encode_alpn_wire({std::vector<uint8_t>(256, 'a')}).is_err());

    auto wire = TlsContext::encode_alpn_wire({{'a', 'b'}, {'c', 'd', 'e'}});
    ASSERT_TRUE(wire.is_ok());
    const std::vector<uint8_t> expected = {2, 'a', 'b', 3, 'c', 'd', 'e'};
    EXPECT_EQ(wire.value(), expected);
}

TEST(SessionTicketStoreTest, LruEvictionAndBucketIsolation) {
    SessionTicketStore store(3);
    EXPECT_EQ(store.capacity(), 3u);
    EXPECT_EQ(store.size(), 0u);

    auto id_a = base::SecretKey::generate().public_key();
    auto id_b = base::SecretKey::generate().public_key();
    auto id_c = base::SecretKey::generate().public_key();
    auto id_d = base::SecretKey::generate().public_key();

    const std::vector<uint8_t> alpn1 = {'p', '1'};
    const std::vector<uint8_t> alpn2 = {'p', '2'};

    CachedSessionTicket t1;
    t1.alpn = alpn1;
    t1.quic_0rtt_transport_params = {1};
    CachedSessionTicket t2;
    t2.alpn = alpn2;
    t2.quic_0rtt_transport_params = {2};
    CachedSessionTicket t3;
    t3.alpn = alpn1;
    t3.quic_0rtt_transport_params = {3};
    CachedSessionTicket t4;
    t4.alpn = alpn1;
    t4.quic_0rtt_transport_params = {4};

    store.put(id_a, std::move(t1));
    store.put(id_b, std::move(t2));
    store.put(id_c, std::move(t3));
    EXPECT_EQ(store.size(), 3u);

    // Adding a 4th ticket evicts the oldest (id_a).
    store.put(id_d, std::move(t4));
    EXPECT_EQ(store.size(), 3u);
    EXPECT_FALSE(store.has_ticket(id_a));
    EXPECT_TRUE(store.has_ticket(id_b, {alpn2}));
    EXPECT_FALSE(store.has_ticket(id_b, {alpn1}));
    EXPECT_TRUE(store.has_ticket(id_c, {alpn1}));
    EXPECT_TRUE(store.has_ticket(id_d, {alpn1}));

    // Taking id_b with mismatched ALPN leaves it intact.
    EXPECT_EQ(store.take(id_b, {alpn1}), std::nullopt);
    EXPECT_EQ(store.size(), 3u);

    // Taking id_b with matching ALPN pops it.
    auto got = store.take(id_b, {alpn2});
    ASSERT_TRUE(got.has_value());
    EXPECT_EQ(got->quic_0rtt_transport_params, std::vector<uint8_t>({2}));
    EXPECT_EQ(store.size(), 2u);

    store.remove_bucket(id_c);
    EXPECT_EQ(store.size(), 1u);
    store.clear();
    EXPECT_EQ(store.size(), 0u);
}

// Verify TLS 1.2 clients are strictly rejected by iroh's TLS 1.3-only server SSL_CTX,
// and TLS 1.2 servers are strictly rejected by iroh's TLS 1.3-only client SSL_CTX.
TEST(TlsContextTest, RejectsTls12Peers) {
    auto server_key = base::SecretKey::generate();
    auto client_key = base::SecretKey::generate();

    TlsContextConfig srv_cfg;
    srv_cfg.secret_key = server_key;
    srv_cfg.server_alpns = {{'t', 'e', 's', 't'}};
    auto srv_tls = TlsContext::create(std::move(srv_cfg));
    ASSERT_TRUE(srv_tls.is_ok()) << srv_tls.error().message;

    // Create a plain OpenSSL TLS 1.2-only client SSL_CTX.
    SSL_CTX* tls12_client_ctx = SSL_CTX_new(TLS_client_method());
    ASSERT_NE(tls12_client_ctx, nullptr);
    ASSERT_EQ(SSL_CTX_set_min_proto_version(tls12_client_ctx, TLS1_2_VERSION), 1);
    ASSERT_EQ(SSL_CTX_set_max_proto_version(tls12_client_ctx, TLS1_2_VERSION), 1);

    SSL* c_ssl = SSL_new(tls12_client_ctx);
    SSL* s_ssl = SSL_new(srv_tls.value()->raw_server_ctx());
    ASSERT_NE(c_ssl, nullptr);
    ASSERT_NE(s_ssl, nullptr);

    PeerVerifyState s_vstate;
    SSL_set_ex_data(s_ssl, TlsContext::peer_verify_ex_data_index(), &s_vstate);

    const unsigned char alpn[] = {4, 't', 'e', 's', 't'};
    ASSERT_EQ(SSL_set_alpn_protos(c_ssl, alpn, sizeof(alpn)), 0);

    BIO* c_bio = nullptr;
    BIO* s_bio = nullptr;
    ASSERT_EQ(BIO_new_bio_pair(&c_bio, 0, &s_bio, 0), 1);
    SSL_set_bio(c_ssl, c_bio, c_bio);
    SSL_set_bio(s_ssl, s_bio, s_bio);
    SSL_set_connect_state(c_ssl);
    SSL_set_accept_state(s_ssl);

    bool failed = false;
    bool succeeded = false;
    for (int i = 0; i < 32; ++i) {
        int cr = SSL_do_handshake(c_ssl);
        if (cr <= 0) {
            int err = SSL_get_error(c_ssl, cr);
            if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
                failed = true;
                break;
            }
        }
        int sr = SSL_do_handshake(s_ssl);
        if (sr <= 0) {
            int err = SSL_get_error(s_ssl, sr);
            if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
                failed = true;
                break;
            }
        }
        if (SSL_is_init_finished(c_ssl) && SSL_is_init_finished(s_ssl)) {
            succeeded = true;
            break;
        }
    }

    EXPECT_TRUE(failed);
    EXPECT_FALSE(succeeded);

    SSL_set_ex_data(s_ssl, TlsContext::peer_verify_ex_data_index(), nullptr);
    SSL_free(c_ssl);
    SSL_free(s_ssl);
    SSL_CTX_free(tls12_client_ctx);
    ERR_clear_error();

    // Also verify iroh client rejects a TLS 1.2-only server.
    TlsContextConfig cli_cfg;
    cli_cfg.secret_key = client_key;
    auto cli_tls = TlsContext::create(std::move(cli_cfg));
    ASSERT_TRUE(cli_tls.is_ok());

    SSL_CTX* tls12_server_ctx = SSL_CTX_new(TLS_server_method());
    ASSERT_NE(tls12_server_ctx, nullptr);
    ASSERT_EQ(SSL_CTX_set_min_proto_version(tls12_server_ctx, TLS1_2_VERSION), 1);
    ASSERT_EQ(SSL_CTX_set_max_proto_version(tls12_server_ctx, TLS1_2_VERSION), 1);

    SSL* c2_ssl = SSL_new(cli_tls.value()->raw_client_ctx());
    SSL* s2_ssl = SSL_new(tls12_server_ctx);
    ASSERT_NE(c2_ssl, nullptr);
    ASSERT_NE(s2_ssl, nullptr);

    PeerVerifyState c_vstate;
    c_vstate.expected_peer = server_key.public_key();
    SSL_set_ex_data(c2_ssl, TlsContext::peer_verify_ex_data_index(), &c_vstate);
    ASSERT_EQ(SSL_set_alpn_protos(c2_ssl, alpn, sizeof(alpn)), 0);

    BIO* c2_bio = nullptr;
    BIO* s2_bio = nullptr;
    ASSERT_EQ(BIO_new_bio_pair(&c2_bio, 0, &s2_bio, 0), 1);
    SSL_set_bio(c2_ssl, c2_bio, c2_bio);
    SSL_set_bio(s2_ssl, s2_bio, s2_bio);
    SSL_set_connect_state(c2_ssl);
    SSL_set_accept_state(s2_ssl);

    bool failed2 = false;
    bool succeeded2 = false;
    for (int i = 0; i < 32; ++i) {
        int cr = SSL_do_handshake(c2_ssl);
        if (cr <= 0) {
            int err = SSL_get_error(c2_ssl, cr);
            if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
                failed2 = true;
                break;
            }
        }
        int sr = SSL_do_handshake(s2_ssl);
        if (sr <= 0) {
            int err = SSL_get_error(s2_ssl, sr);
            if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
                failed2 = true;
                break;
            }
        }
        if (SSL_is_init_finished(c2_ssl) && SSL_is_init_finished(s2_ssl)) {
            succeeded2 = true;
            break;
        }
    }

    EXPECT_TRUE(failed2);
    EXPECT_FALSE(succeeded2);

    SSL_set_ex_data(c2_ssl, TlsContext::peer_verify_ex_data_index(), nullptr);
    SSL_free(c2_ssl);
    SSL_free(s2_ssl);
    SSL_CTX_free(tls12_server_ctx);
    ERR_clear_error();
}

}  // namespace
}  // namespace iroh::quic
