#include "smoke/quic_rpk_smoke.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/key.hpp"

#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <netinet/in.h>
#  include <sys/socket.h>
#endif

#include <blake3.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

namespace iroh::smoke {
namespace {

using EndpointId = std::array<uint8_t, 32>;

constexpr std::array<uint8_t, 12> kEd25519SpkiPrefix = {
    0x30, 0x2a, 0x30, 0x05, 0x06, 0x03, 0x2b, 0x65, 0x70, 0x03, 0x21, 0x00,
};

constexpr std::string_view kSmokeAlpn = "iroh/smoke";

std::string HexEncode(const uint8_t* data, size_t len) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(len * 2);
  for (size_t i = 0; i < len; ++i) {
    out.push_back(kHex[(data[i] >> 4) & 0x0f]);
    out.push_back(kHex[data[i] & 0x0f]);
  }
  return out;
}

std::string LastOpenSslError() {
  std::ostringstream oss;
  unsigned long err = 0;
  const char* file = nullptr;
  int line = 0;
  const char* func = nullptr;
  const char* data = nullptr;
  int flags = 0;
  bool first = true;
  while ((err = ERR_get_error_all(&file, &line, &func, &data, &flags)) != 0) {
    if (!first) oss << "; ";
    first = false;
    char buf[256];
    ERR_error_string_n(err, buf, sizeof(buf));
    oss << buf;
    if (file) oss << " at " << file << ":" << line;
    if (func) oss << " (" << func << ")";
  }
  return oss.str().empty() ? "no OpenSSL error" : oss.str();
}

struct EvpPkeyDeleter {
  void operator()(EVP_PKEY* p) const { EVP_PKEY_free(p); }
};
using UniquePkey = std::unique_ptr<EVP_PKEY, EvpPkeyDeleter>;

struct SslCtxDeleter {
  void operator()(SSL_CTX* p) const { SSL_CTX_free(p); }
};
using UniqueSslCtx = std::unique_ptr<SSL_CTX, SslCtxDeleter>;

struct SslDeleter {
  void operator()(SSL* p) const { SSL_free(p); }
};
using UniqueSsl = std::unique_ptr<SSL, SslDeleter>;

struct Ngtcp2ConnDeleter {
  void operator()(ngtcp2_conn* p) const { ngtcp2_conn_del(p); }
};
using UniqueNgtcp2Conn = std::unique_ptr<ngtcp2_conn, Ngtcp2ConnDeleter>;

struct OsslCtxDeleter {
  void operator()(ngtcp2_crypto_ossl_ctx* p) const {
    ngtcp2_crypto_ossl_ctx_del(p);
  }
};
using UniqueOsslCtx = std::unique_ptr<ngtcp2_crypto_ossl_ctx, OsslCtxDeleter>;

bool GenerateEd25519Key(UniquePkey* out_key, EndpointId* out_pub,
                        std::string* err) {
  UniquePkey key(EVP_PKEY_Q_keygen(nullptr, nullptr, "ED25519"));
  if (!key) {
    *err = "EVP_PKEY_Q_keygen(ED25519) failed: " + LastOpenSslError();
    return false;
  }
  size_t len = out_pub->size();
  if (EVP_PKEY_get_raw_public_key(key.get(), out_pub->data(), &len) != 1 ||
      len != 32) {
    *err = "EVP_PKEY_get_raw_public_key failed: " + LastOpenSslError();
    return false;
  }
  *out_key = std::move(key);
  return true;
}

bool VerifyEd25519Primitives(EVP_PKEY* key, const EndpointId& expected_pub,
                             std::string* err) {
  // 1. Verify exact 44-byte Ed25519 SPKI DER encoding.
  int der_len = i2d_PUBKEY(key, nullptr);
  if (der_len != 44) {
    *err = "Expected 44-byte Ed25519 SPKI DER, got " + std::to_string(der_len);
    return false;
  }
  std::array<uint8_t, 44> der{};
  unsigned char* p = der.data();
  if (i2d_PUBKEY(key, &p) != 44) {
    *err = "i2d_PUBKEY failed: " + LastOpenSslError();
    return false;
  }
  if (!std::equal(kEd25519SpkiPrefix.begin(), kEd25519SpkiPrefix.end(),
                  der.begin())) {
    *err = "Ed25519 SPKI DER prefix mismatch";
    return false;
  }
  if (!std::equal(expected_pub.begin(), expected_pub.end(), der.begin() + 12)) {
    *err = "Ed25519 SPKI DER public key bytes mismatch";
    return false;
  }

  // 2. Sign & verify roundtrip + tamper rejection.
  const std::string_view msg = "iroh-cpp ed25519 smoke payload";
  std::array<uint8_t, 64> sig{};
  size_t sig_len = sig.size();
  EVP_MD_CTX* sign_ctx = EVP_MD_CTX_new();
  bool ok = sign_ctx != nullptr &&
            EVP_DigestSignInit(sign_ctx, nullptr, nullptr, nullptr, key) == 1 &&
            EVP_DigestSign(sign_ctx, sig.data(), &sig_len,
                           reinterpret_cast<const unsigned char*>(msg.data()),
                           msg.size()) == 1 &&
            sig_len == 64;
  EVP_MD_CTX_free(sign_ctx);
  if (!ok) {
    *err = "Ed25519 sign failed: " + LastOpenSslError();
    return false;
  }

  EVP_MD_CTX* verify_ctx = EVP_MD_CTX_new();
  bool verified =
      verify_ctx != nullptr &&
      EVP_DigestVerifyInit(verify_ctx, nullptr, nullptr, nullptr, key) == 1 &&
      EVP_DigestVerify(verify_ctx, sig.data(), sig_len,
                       reinterpret_cast<const unsigned char*>(msg.data()),
                       msg.size()) == 1;
  EVP_MD_CTX_free(verify_ctx);
  if (!verified) {
    *err = "Ed25519 verify failed: " + LastOpenSslError();
    return false;
  }

  // Tamper one bit and confirm rejection.
  sig[0] ^= 0x01;
  EVP_MD_CTX* bad_ctx = EVP_MD_CTX_new();
  int bad_res =
      (bad_ctx != nullptr &&
       EVP_DigestVerifyInit(bad_ctx, nullptr, nullptr, nullptr, key) == 1)
          ? EVP_DigestVerify(bad_ctx, sig.data(), sig_len,
                             reinterpret_cast<const unsigned char*>(msg.data()),
                             msg.size())
          : -1;
  EVP_MD_CTX_free(bad_ctx);
  if (bad_res != 0) {
    *err = (bad_res == 1)
               ? "Ed25519 unexpectedly verified tampered signature"
               : ("Ed25519 verify errored on tampered signature: " +
                  LastOpenSslError());
    return false;
  }
  ERR_clear_error();
  return true;
}

bool VerifyBlake3(SmokeReport* report) {
  // Independent official BLAKE3 KAT: hash("") (BLAKE3-team/BLAKE3 test_vectors.json).
  std::array<uint8_t, BLAKE3_OUT_LEN> empty_hash{};
  blake3_hasher hk;
  blake3_hasher_init(&hk);
  blake3_hasher_finalize(&hk, empty_hash.data(), empty_hash.size());
  static constexpr std::string_view kBlake3EmptyKatHex =
      "af1349b9f5f9a1a6a0404dea36dcc9499bcb25c9adc112b7cc9a93cae41f3262";
  if (HexEncode(empty_hash.data(), empty_hash.size()) != kBlake3EmptyKatHex) {
    report->error = "BLAKE3 empty-input KAT vector mismatch";
    return false;
  }

  std::array<uint8_t, 16> challenge{};
  for (size_t i = 0; i < challenge.size(); ++i) {
    challenge[i] = static_cast<uint8_t>(i + 1);
  }

  std::array<uint8_t, BLAKE3_OUT_LEN> out_v1{};
  std::array<uint8_t, BLAKE3_OUT_LEN> out_v1_repeat{};
  blake3_hasher h1;
  blake3_hasher_init_derive_key(&h1, "iroh-relay handshake v1 challenge signature");
  blake3_hasher_update(&h1, challenge.data(), challenge.size());
  blake3_hasher_finalize(&h1, out_v1.data(), out_v1.size());

  blake3_hasher_init_derive_key(&h1, "iroh-relay handshake v1 challenge signature");
  blake3_hasher_update(&h1, challenge.data(), challenge.size());
  blake3_hasher_finalize(&h1, out_v1_repeat.data(), out_v1_repeat.size());

  if (out_v1 != out_v1_repeat) {
    report->error = "BLAKE3 derive_key non-deterministic";
    return false;
  }

  std::array<uint8_t, BLAKE3_OUT_LEN> out_v3{};
  const std::string_view canonical_url = "https://use1-1.relay.n0.iroh.link/";
  blake3_hasher h3;
  blake3_hasher_init_derive_key(&h3, "iroh-relay handshake v3 challenge signature");
  blake3_hasher_update(&h3, challenge.data(), challenge.size());
  blake3_hasher_update(&h3, canonical_url.data(), canonical_url.size());
  blake3_hasher_finalize(&h3, out_v3.data(), out_v3.size());

  if (out_v1 == out_v3) {
    report->error = "BLAKE3 v1 and v3 derived keys unexpectedly matched";
    return false;
  }

  report->blake3_v1_hex = HexEncode(out_v1.data(), out_v1.size());
  report->blake3_v3_hex = HexEncode(out_v3.data(), out_v3.size());
  return true;
}

sockaddr_in6 MakeMappedAddr(uint8_t host_id) {
  sockaddr_in6 addr{};
  addr.sin6_family = AF_INET6;
  addr.sin6_port = htons(12345);
  // Iroh synthetic IPv6 ULA prefix: fd15:70a:510b::/48
  const uint8_t bytes[16] = {0xfd, 0x15, 0x07, 0x0a, 0x51, 0x0b, 0x00, 0x00,
                             0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, host_id};
  std::memcpy(&addr.sin6_addr, bytes, sizeof(bytes));
  return addr;
}

struct RpkVerifyContext {
  std::optional<EndpointId> expected_peer;
  std::optional<EndpointId> verified_peer;
  bool rejected = false;
};

int VerifyPeerRpkCallback(X509_STORE_CTX* xctx, void* arg) {
  auto* vctx = static_cast<RpkVerifyContext*>(arg);
  EVP_PKEY* peer_rpk = X509_STORE_CTX_get0_rpk(xctx);
  if (peer_rpk == nullptr) {
    vctx->rejected = true;
    X509_STORE_CTX_set_error(xctx, X509_V_ERR_RPK_UNTRUSTED);
    return 0;
  }
  if (!EVP_PKEY_is_a(peer_rpk, "ED25519")) {
    vctx->rejected = true;
    X509_STORE_CTX_set_error(xctx, X509_V_ERR_RPK_UNTRUSTED);
    return 0;
  }
  EndpointId raw{};
  size_t raw_len = raw.size();
  if (EVP_PKEY_get_raw_public_key(peer_rpk, raw.data(), &raw_len) != 1 ||
      raw_len != 32) {
    vctx->rejected = true;
    X509_STORE_CTX_set_error(xctx, X509_V_ERR_RPK_UNTRUSTED);
    return 0;
  }
  auto parsed_pk = iroh::base::PublicKey::from_bytes(raw);
  if (!parsed_pk || parsed_pk.value().is_small_order()) {
    vctx->rejected = true;
    X509_STORE_CTX_set_error(xctx, X509_V_ERR_RPK_UNTRUSTED);
    return 0;
  }
  if (vctx->expected_peer.has_value() && raw != *vctx->expected_peer) {
    vctx->rejected = true;
    X509_STORE_CTX_set_error(xctx, X509_V_ERR_RPK_UNTRUSTED);
    return 0;
  }
  vctx->verified_peer = raw;
  X509_STORE_CTX_set_error(xctx, X509_V_OK);
  return 1;
}

int AlpnSelectCallback(SSL* /*ssl*/, const unsigned char** out,
                       unsigned char* outlen, const unsigned char* in,
                       unsigned int inlen, void* /*arg*/) {
  // Static lifetime required: SSL_select_next_proto returns a pointer into
  // the `supported` buffer that OpenSSL reads after this callback returns.
  static constexpr unsigned char kSupportedAlpn[] = {
      10, 'i', 'r', 'o', 'h', '/', 's', 'm', 'o', 'k', 'e',
  };

  unsigned char* chosen = nullptr;
  unsigned char chosen_len = 0;
  if (SSL_select_next_proto(&chosen, &chosen_len, kSupportedAlpn,
                            sizeof(kSupportedAlpn), in,
                            inlen) != OPENSSL_NPN_NEGOTIATED) {
    return SSL_TLSEXT_ERR_ALERT_FATAL;
  }
  *out = chosen;
  *outlen = chosen_len;
  return SSL_TLSEXT_ERR_OK;
}

bool ConfigureRpkSslCtx(bool is_server, EVP_PKEY* local_key,
                        RpkVerifyContext* verify_ctx, UniqueSslCtx* out_ctx,
                        std::string* err) {
  UniqueSslCtx ctx(
      SSL_CTX_new(is_server ? TLS_server_method() : TLS_client_method()));
  if (!ctx) {
    *err = "SSL_CTX_new failed: " + LastOpenSslError();
    return false;
  }

  // TLS 1.3 ONLY.
  if (SSL_CTX_set_min_proto_version(ctx.get(), TLS1_3_VERSION) != 1 ||
      SSL_CTX_set_max_proto_version(ctx.get(), TLS1_3_VERSION) != 1) {
    *err = "Failed to pin TLS 1.3: " + LastOpenSslError();
    return false;
  }

  // RFC 7250 Raw Public Keys ONLY (no X.509).
  const unsigned char rpk_only[] = {TLSEXT_cert_type_rpk};
  if (SSL_CTX_set1_client_cert_type(ctx.get(), rpk_only, sizeof(rpk_only)) !=
          1 ||
      SSL_CTX_set1_server_cert_type(ctx.get(), rpk_only, sizeof(rpk_only)) !=
          1) {
    *err = "Failed to set RFC 7250 RPK cert types: " + LastOpenSslError();
    return false;
  }

  // Ed25519 signatures only.
  if (SSL_CTX_set1_sigalgs_list(ctx.get(), "ed25519") != 1) {
    *err = "SSL_CTX_set1_sigalgs_list(ed25519) failed: " + LastOpenSslError();
    return false;
  }

  // Require PQ hybrid X25519MLKEM768 with X25519 fallback (matches iroh 1.7.0).
  if (SSL_CTX_set1_groups_list(ctx.get(), "X25519MLKEM768:X25519") != 1) {
    *err = "SSL_CTX_set1_groups_list(X25519MLKEM768:X25519) failed: " +
           LastOpenSslError();
    return false;
  }

  // Load raw Ed25519 private key ONLY (zero X.509 certificates).
  if (SSL_CTX_use_PrivateKey(ctx.get(), local_key) != 1) {
    *err = "SSL_CTX_use_PrivateKey failed: " + LastOpenSslError();
    return false;
  }

  // Mutual peer RPK verification.
  SSL_CTX_set_verify(
      ctx.get(), SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
  SSL_CTX_set_cert_verify_callback(ctx.get(), VerifyPeerRpkCallback, verify_ctx);

  if (is_server) {
    SSL_CTX_set_alpn_select_cb(ctx.get(), AlpnSelectCallback, nullptr);
  }

  *out_ctx = std::move(ctx);
  return true;
}

void RandCallback(uint8_t* dest, size_t destlen,
                  const ngtcp2_rand_ctx* /*rand_ctx*/) {
  if (destlen > 0 && RAND_bytes(dest, static_cast<int>(destlen)) != 1) {
    std::abort();
  }
}

int GetNewConnectionIdCallback(ngtcp2_conn* /*conn*/, ngtcp2_cid* cid,
                               uint8_t* token, size_t cidlen,
                               void* /*user_data*/) {
  if (RAND_bytes(cid->data, static_cast<int>(cidlen)) != 1) {
    return NGTCP2_ERR_CALLBACK_FAILURE;
  }
  cid->datalen = cidlen;
  if (RAND_bytes(token, NGTCP2_STATELESS_RESET_TOKENLEN) != 1) {
    return NGTCP2_ERR_CALLBACK_FAILURE;
  }
  return 0;
}

struct QuicPeer {
  bool is_server = false;
  sockaddr_in6 local_addr{};
  sockaddr_in6 remote_addr{};
  // Declare verify_ctx BEFORE ssl_ctx so it outlives SSL_CTX_free(ssl_ctx).
  RpkVerifyContext verify_ctx;
  UniqueSslCtx ssl_ctx;
  UniqueSsl ssl;
  UniqueOsslCtx ossl_ctx;
  UniqueNgtcp2Conn conn;
  ngtcp2_crypto_conn_ref conn_ref{};

  bool handshake_completed = false;
  bool handshake_failed = false;
  std::string fail_reason;

  int64_t bidi_stream_id = -1;
  std::string stream_to_send;
  size_t stream_sent_offset = 0;
  bool stream_send_fin = false;
  bool stream_fin_sent = false;
  std::string stream_received;
  bool stream_recv_fin = false;

  std::optional<std::string> datagram_to_send;
  std::string datagram_received;

  static ngtcp2_conn* GetConn(ngtcp2_crypto_conn_ref* ref) {
    return static_cast<QuicPeer*>(ref->user_data)->conn.get();
  }

  static int HandshakeCompletedCb(ngtcp2_conn* /*conn*/, void* user_data) {
    auto* self = static_cast<QuicPeer*>(user_data);
    self->handshake_completed = true;
    return 0;
  }

  static int RecvStreamDataCb(ngtcp2_conn* conn, uint32_t flags,
                              int64_t stream_id, uint64_t /*offset*/,
                              const uint8_t* data, size_t datalen,
                              void* user_data, void* /*stream_user_data*/) {
    auto* self = static_cast<QuicPeer*>(user_data);
    if (datalen > 0) {
      self->stream_received.append(reinterpret_cast<const char*>(data), datalen);
      ngtcp2_conn_extend_max_stream_offset(conn, stream_id, datalen);
      ngtcp2_conn_extend_max_offset(conn, datalen);
    }
    if (flags & NGTCP2_STREAM_DATA_FLAG_FIN) {
      self->stream_recv_fin = true;
      if (self->is_server) {
        self->bidi_stream_id = stream_id;
        self->stream_to_send = "echo: " + self->stream_received;
        self->stream_sent_offset = 0;
        self->stream_send_fin = true;
      }
    }
    return 0;
  }

  static int RecvDatagramCb(ngtcp2_conn* /*conn*/, uint32_t /*flags*/,
                            const uint8_t* data, size_t datalen,
                            void* user_data) {
    auto* self = static_cast<QuicPeer*>(user_data);
    self->datagram_received.assign(reinterpret_cast<const char*>(data), datalen);
    return 0;
  }

  ngtcp2_path Path() {
    ngtcp2_path path{};
    path.local.addr = reinterpret_cast<ngtcp2_sockaddr*>(&local_addr);
    path.local.addrlen = sizeof(local_addr);
    path.remote.addr = reinterpret_cast<ngtcp2_sockaddr*>(&remote_addr);
    path.remote.addrlen = sizeof(remote_addr);
    return path;
  }

  void PopulateCommonSettings(ngtcp2_settings* settings,
                              ngtcp2_transport_params* params,
                              ngtcp2_tstamp now_ns) {
    ngtcp2_settings_default(settings);
    settings->initial_ts = now_ns;
    settings->max_tx_udp_payload_size = 1200;

    ngtcp2_transport_params_default(params);
    params->initial_max_data = 1 << 20;
    params->initial_max_stream_data_bidi_local = 1 << 18;
    params->initial_max_stream_data_bidi_remote = 1 << 18;
    params->initial_max_stream_data_uni = 1 << 18;
    params->initial_max_streams_bidi = 16;
    params->initial_max_streams_uni = 16;
    params->max_idle_timeout = 30 * NGTCP2_SECONDS;
    params->max_datagram_frame_size = 65535;
  }

  bool InitClient(EVP_PKEY* local_key, const EndpointId& expected_server_id,
                  ngtcp2_tstamp now_ns, std::string* err) {
    is_server = false;
    local_addr = MakeMappedAddr(1);
    remote_addr = MakeMappedAddr(2);
    verify_ctx.expected_peer = expected_server_id;

    if (!ConfigureRpkSslCtx(false, local_key, &verify_ctx, &ssl_ctx, err)) {
      return false;
    }

    ssl.reset(SSL_new(ssl_ctx.get()));
    if (!ssl) {
      *err = "Client SSL_new failed: " + LastOpenSslError();
      return false;
    }
    if (ngtcp2_crypto_ossl_configure_client_session(ssl.get()) != 0) {
      *err = "ngtcp2_crypto_ossl_configure_client_session failed";
      return false;
    }
    SSL_set_connect_state(ssl.get());

    // Set ALPN; intentionally DO NOT set SNI (iroh disables SNI on wire).
    std::vector<unsigned char> alpn_wire;
    alpn_wire.push_back(static_cast<unsigned char>(kSmokeAlpn.size()));
    alpn_wire.insert(alpn_wire.end(), kSmokeAlpn.begin(), kSmokeAlpn.end());
    if (SSL_set_alpn_protos(ssl.get(), alpn_wire.data(),
                            static_cast<unsigned int>(alpn_wire.size())) != 0) {
      *err = "SSL_set_alpn_protos failed";
      return false;
    }

    ngtcp2_crypto_ossl_ctx* raw_ossl_ctx = nullptr;
    if (ngtcp2_crypto_ossl_ctx_new(&raw_ossl_ctx, ssl.get()) != 0) {
      *err = "ngtcp2_crypto_ossl_ctx_new failed";
      return false;
    }
    ossl_ctx.reset(raw_ossl_ctx);

    conn_ref.get_conn = &QuicPeer::GetConn;
    conn_ref.user_data = this;
    SSL_set_app_data(ssl.get(), &conn_ref);

    ngtcp2_callbacks cb{};
    cb.client_initial = ngtcp2_crypto_client_initial_cb;
    cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
    cb.encrypt = ngtcp2_crypto_encrypt_cb;
    cb.decrypt = ngtcp2_crypto_decrypt_cb;
    cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
    cb.recv_retry = ngtcp2_crypto_recv_retry_cb;
    cb.update_key = ngtcp2_crypto_update_key_cb;
    cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    cb.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
    cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
    cb.rand = RandCallback;
    cb.get_new_connection_id = GetNewConnectionIdCallback;
    cb.handshake_completed = &QuicPeer::HandshakeCompletedCb;
    cb.recv_stream_data = &QuicPeer::RecvStreamDataCb;
    cb.recv_datagram = &QuicPeer::RecvDatagramCb;

    ngtcp2_settings settings{};
    ngtcp2_transport_params params{};
    PopulateCommonSettings(&settings, &params, now_ns);

    ngtcp2_cid dcid{};
    dcid.datalen = 16;
    if (RAND_bytes(dcid.data, static_cast<int>(dcid.datalen)) != 1) {
      *err = "RAND_bytes failed for client DCID: " + LastOpenSslError();
      return false;
    }
    ngtcp2_cid scid{};
    scid.datalen = 16;
    if (RAND_bytes(scid.data, static_cast<int>(scid.datalen)) != 1) {
      *err = "RAND_bytes failed for client SCID: " + LastOpenSslError();
      return false;
    }

    ngtcp2_path path = Path();
    ngtcp2_conn* raw_conn = nullptr;
    int rv = ngtcp2_conn_client_new(&raw_conn, &dcid, &scid, &path,
                                    NGTCP2_PROTO_VER_V1, &cb, &settings,
                                    &params, nullptr, this);
    if (rv != 0) {
      *err = std::string("ngtcp2_conn_client_new failed: ") +
             ngtcp2_strerror(rv);
      return false;
    }
    conn.reset(raw_conn);
    ngtcp2_conn_set_tls_native_handle(conn.get(), ossl_ctx.get());
    return true;
  }

  bool InitServerOnFirstPacket(EVP_PKEY* local_key,
                               const std::vector<uint8_t>& first_pkt,
                               ngtcp2_tstamp now_ns, std::string* err) {
    is_server = true;
    local_addr = MakeMappedAddr(2);
    remote_addr = MakeMappedAddr(1);
    // Server authenticates any valid Ed25519 client RPK and records its ID.
    verify_ctx.expected_peer = std::nullopt;

    ngtcp2_pkt_hd hd{};
    int rv = ngtcp2_accept(&hd, first_pkt.data(), first_pkt.size());
    if (rv != 0) {
      *err = std::string("ngtcp2_accept failed: ") + ngtcp2_strerror(rv);
      return false;
    }

    if (!ConfigureRpkSslCtx(true, local_key, &verify_ctx, &ssl_ctx, err)) {
      return false;
    }

    ssl.reset(SSL_new(ssl_ctx.get()));
    if (!ssl) {
      *err = "Server SSL_new failed: " + LastOpenSslError();
      return false;
    }
    if (ngtcp2_crypto_ossl_configure_server_session(ssl.get()) != 0) {
      *err = "ngtcp2_crypto_ossl_configure_server_session failed";
      return false;
    }
    SSL_set_accept_state(ssl.get());

    ngtcp2_crypto_ossl_ctx* raw_ossl_ctx = nullptr;
    if (ngtcp2_crypto_ossl_ctx_new(&raw_ossl_ctx, ssl.get()) != 0) {
      *err = "ngtcp2_crypto_ossl_ctx_new failed";
      return false;
    }
    ossl_ctx.reset(raw_ossl_ctx);

    conn_ref.get_conn = &QuicPeer::GetConn;
    conn_ref.user_data = this;
    SSL_set_app_data(ssl.get(), &conn_ref);

    ngtcp2_callbacks cb{};
    cb.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
    cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
    cb.encrypt = ngtcp2_crypto_encrypt_cb;
    cb.decrypt = ngtcp2_crypto_decrypt_cb;
    cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
    cb.update_key = ngtcp2_crypto_update_key_cb;
    cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    cb.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
    cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
    cb.rand = RandCallback;
    cb.get_new_connection_id = GetNewConnectionIdCallback;
    cb.handshake_completed = &QuicPeer::HandshakeCompletedCb;
    cb.recv_stream_data = &QuicPeer::RecvStreamDataCb;
    cb.recv_datagram = &QuicPeer::RecvDatagramCb;

    ngtcp2_settings settings{};
    ngtcp2_transport_params params{};
    PopulateCommonSettings(&settings, &params, now_ns);
    params.original_dcid = hd.dcid;
    params.original_dcid_present = 1;

    ngtcp2_cid scid{};
    scid.datalen = 16;
    if (RAND_bytes(scid.data, static_cast<int>(scid.datalen)) != 1) {
      *err = "RAND_bytes failed for server SCID: " + LastOpenSslError();
      return false;
    }

    ngtcp2_path path = Path();
    ngtcp2_conn* raw_conn = nullptr;
    rv = ngtcp2_conn_server_new(&raw_conn, &hd.scid, &scid, &path, hd.version,
                                &cb, &settings, &params, nullptr, this);
    if (rv != 0) {
      *err = std::string("ngtcp2_conn_server_new failed: ") +
             ngtcp2_strerror(rv);
      return false;
    }
    conn.reset(raw_conn);
    ngtcp2_conn_set_tls_native_handle(conn.get(), ossl_ctx.get());
    return true;
  }

  ~QuicPeer() {
    if (ssl) {
      SSL_set_app_data(ssl.get(), nullptr);
    }
  }

  void DrainOutbound(ngtcp2_tstamp now_ns,
                     std::deque<std::vector<uint8_t>>& out_queue) {
    if (!conn || handshake_failed) return;

    std::array<uint8_t, 1452> buf{};
    ngtcp2_path_storage ps{};
    ngtcp2_path_storage_zero(&ps);
    ngtcp2_pkt_info pi{};

    for (int iter = 0; iter < 64; ++iter) {
      // Send pending QUIC datagram first once handshake completes.
      if (handshake_completed && datagram_to_send.has_value()) {
        ngtcp2_vec dvec{
            reinterpret_cast<uint8_t*>(
                const_cast<char*>(datagram_to_send->data())),
            datagram_to_send->size(),
        };
        int accepted = 0;
        ngtcp2_ssize nwrite = ngtcp2_conn_writev_datagram(
            conn.get(), &ps.path, &pi, buf.data(), buf.size(), &accepted,
            NGTCP2_WRITE_DATAGRAM_FLAG_NONE, 0, &dvec, 1, now_ns);
        if (nwrite < 0) {
          handshake_failed = true;
          fail_reason = std::string("writev_datagram failed: ") +
                        ngtcp2_strerror(static_cast<int>(nwrite));
          return;
        }
        if (accepted) {
          datagram_to_send.reset();
        }
        if (nwrite > 0) {
          out_queue.emplace_back(buf.begin(), buf.begin() + nwrite);
          continue;
        }
      }

      // Send pending stream data or plain control/handshake packets.
      int64_t sid = -1;
      uint32_t sflags = NGTCP2_WRITE_STREAM_FLAG_NONE;
      ngtcp2_vec svec{nullptr, 0};
      size_t sveccnt = 0;

      if (handshake_completed && bidi_stream_id >= 0 && !stream_fin_sent) {
        sid = bidi_stream_id;
        if (stream_sent_offset < stream_to_send.size()) {
          svec.base = reinterpret_cast<uint8_t*>(
              const_cast<char*>(stream_to_send.data() + stream_sent_offset));
          svec.len = stream_to_send.size() - stream_sent_offset;
          sveccnt = 1;
        }
        if (stream_send_fin) {
          sflags |= NGTCP2_WRITE_STREAM_FLAG_FIN;
        }
      }

      ngtcp2_ssize wdatalen = 0;
      ngtcp2_ssize nwrite = ngtcp2_conn_writev_stream(
          conn.get(), &ps.path, &pi, buf.data(), buf.size(), &wdatalen, sflags,
          sid, sveccnt > 0 ? &svec : nullptr, sveccnt, now_ns);
      if (nwrite == NGTCP2_ERR_WRITE_MORE) {
        if (wdatalen > 0) {
          stream_sent_offset += static_cast<size_t>(wdatalen);
        }
        if (sid >= 0 && stream_send_fin &&
            stream_sent_offset >= stream_to_send.size()) {
          stream_fin_sent = true;
        }
        continue;
      }
      if (nwrite < 0) {
        handshake_failed = true;
        fail_reason = std::string("writev_stream failed: ") +
                      ngtcp2_strerror(static_cast<int>(nwrite));
        return;
      }
      if (wdatalen > 0) {
        stream_sent_offset += static_cast<size_t>(wdatalen);
      }
      if (sid >= 0 && stream_send_fin &&
          stream_sent_offset >= stream_to_send.size() && nwrite > 0) {
        stream_fin_sent = true;
      }
      if (nwrite == 0) {
        break;
      }
      out_queue.emplace_back(buf.begin(), buf.begin() + nwrite);
    }
  }

  bool FeedPacket(const std::vector<uint8_t>& pkt, ngtcp2_tstamp now_ns) {
    if (!conn || handshake_failed) return false;
    ngtcp2_path path = Path();
    ngtcp2_pkt_info pi{};
    int rv = ngtcp2_conn_read_pkt(conn.get(), &path, &pi, pkt.data(),
                                  pkt.size(), now_ns);
    if (rv != 0) {
      handshake_failed = true;
      fail_reason = std::string(is_server ? "server " : "client ") +
                    "read_pkt failed: " + ngtcp2_strerror(rv) +
                    " (tls_alert=" +
                    std::to_string(ngtcp2_conn_get_tls_alert(conn.get())) +
                    ", ossl=" + LastOpenSslError() + ")";
      return false;
    }
    return true;
  }
};

struct HandshakeOutcome {
  bool completed = false;
  std::string error;
  bool client_rejected = false;
  bool server_rejected = false;
  std::optional<EndpointId> client_saw_server_id;
  std::optional<EndpointId> server_saw_client_id;
  std::string tls_version;
  std::string cipher;
  std::string group;
  std::string alpn;
  int client_cert_type = -1;
  int server_cert_type = -1;
  bool sni_absent_on_wire = false;
  bool bidi_stream_echo_ok = false;
  bool datagram_ok = false;
};

HandshakeOutcome RunInMemoryQuicExchange(EVP_PKEY* client_key,
                                         EVP_PKEY* server_key,
                                         const EndpointId& expected_server_id,
                                         bool run_data_transfer) {
  HandshakeOutcome out;
  ngtcp2_tstamp now_ns = 1'000'000'000ULL;

  QuicPeer client;
  QuicPeer server;
  std::string err;
  if (!client.InitClient(client_key, expected_server_id, now_ns, &err)) {
    out.error = err;
    return out;
  }

  std::deque<std::vector<uint8_t>> c2s;
  std::deque<std::vector<uint8_t>> s2c;
  bool client_sent_app_data = false;

  const std::string bidi_msg = "hello iroh-cpp bidi stream!";
  const std::string expected_echo = "echo: " + bidi_msg;
  const std::string dgram_msg = "hello iroh-cpp datagram!";

  for (int step = 0; step < 200; ++step) {
    now_ns += 5 * NGTCP2_MILLISECONDS;

    if (run_data_transfer && client.handshake_completed &&
        server.handshake_completed && !client_sent_app_data) {
      int64_t sid = -1;
      int rv = ngtcp2_conn_open_bidi_stream(client.conn.get(), &sid, nullptr);
      if (rv != 0) {
        out.error = std::string("open_bidi_stream failed: ") +
                    ngtcp2_strerror(rv);
        return out;
      }
      client.bidi_stream_id = sid;
      client.stream_to_send = bidi_msg;
      client.stream_sent_offset = 0;
      client.stream_send_fin = true;
      client.datagram_to_send = dgram_msg;
      client_sent_app_data = true;
    }

    client.DrainOutbound(now_ns, c2s);
    if (server.conn) {
      server.DrainOutbound(now_ns, s2c);
    }

    bool progressed = false;
    while (!c2s.empty()) {
      auto pkt = std::move(c2s.front());
      c2s.pop_front();
      progressed = true;
      if (!server.conn) {
        if (!server.InitServerOnFirstPacket(server_key, pkt, now_ns, &err)) {
          out.error = err;
          return out;
        }
      }
      server.FeedPacket(pkt, now_ns);
    }

    if (server.conn) {
      server.DrainOutbound(now_ns, s2c);
    }

    while (!s2c.empty()) {
      auto pkt = std::move(s2c.front());
      s2c.pop_front();
      progressed = true;
      client.FeedPacket(pkt, now_ns);
    }

    if (client.handshake_failed || server.handshake_failed) {
      out.client_rejected = client.verify_ctx.rejected;
      out.server_rejected = server.verify_ctx.rejected;
      out.error = client.handshake_failed ? client.fail_reason
                                          : server.fail_reason;
      return out;
    }

    if (client.handshake_completed && server.handshake_completed) {
      if (!run_data_transfer) {
        break;
      }
      if (client.stream_recv_fin && !server.datagram_received.empty()) {
        break;
      }
    }

    if (!progressed) {
      // Advance clock for timers if idle.
      now_ns += 25 * NGTCP2_MILLISECONDS;
      if (client.conn) {
        int rv = ngtcp2_conn_handle_expiry(client.conn.get(), now_ns);
        if (rv < 0) {
          client.handshake_failed = true;
          client.fail_reason = std::string("client handle_expiry failed: ") +
                               ngtcp2_strerror(rv);
          break;
        }
      }
      if (server.conn) {
        int rv = ngtcp2_conn_handle_expiry(server.conn.get(), now_ns);
        if (rv < 0) {
          server.handshake_failed = true;
          server.fail_reason = std::string("server handle_expiry failed: ") +
                               ngtcp2_strerror(rv);
          break;
        }
      }
    }
  }

  out.client_rejected = client.verify_ctx.rejected;
  out.server_rejected = server.verify_ctx.rejected;
  out.completed = client.handshake_completed && server.handshake_completed;
  if (!out.completed) {
    out.error = "QUIC handshake did not complete within step budget";
    return out;
  }

  // Inspect negotiated TLS 1.3 + RFC 7250 RPK parameters on both sides.
  SSL* cssl = client.ssl.get();
  SSL* sssl = server.ssl.get();

  if (SSL_version(cssl) != TLS1_3_VERSION ||
      SSL_version(sssl) != TLS1_3_VERSION) {
    out.error = "Negotiated TLS version is not TLS 1.3";
    return out;
  }
  out.tls_version = SSL_get_version(cssl);
  out.cipher = SSL_get_cipher_name(cssl);
  const char* group_name = SSL_get0_group_name(cssl);
  out.group = group_name ? group_name : "unknown";

  out.client_cert_type = SSL_get_negotiated_client_cert_type(cssl);
  out.server_cert_type = SSL_get_negotiated_server_cert_type(cssl);
  if (out.client_cert_type != TLSEXT_cert_type_rpk ||
      out.server_cert_type != TLSEXT_cert_type_rpk ||
      SSL_get_negotiated_client_cert_type(sssl) != TLSEXT_cert_type_rpk ||
      SSL_get_negotiated_server_cert_type(sssl) != TLSEXT_cert_type_rpk) {
    out.error = "Negotiated cert types are not mutual RFC 7250 RPK";
    return out;
  }
  if (SSL_get0_peer_certificate(cssl) != nullptr ||
      SSL_get0_peer_certificate(sssl) != nullptr) {
    out.error = "Unexpected X.509 peer certificate present in RPK-only mode";
    return out;
  }
  if (SSL_get0_peer_rpk(cssl) == nullptr ||
      SSL_get0_peer_rpk(sssl) == nullptr) {
    out.error = "Missing peer RPK after handshake";
    return out;
  }

  // Confirm SNI was NOT sent on the wire.
  out.sni_absent_on_wire =
      (SSL_get_servername(sssl, TLSEXT_NAMETYPE_host_name) == nullptr);

  // Confirm ALPN on both sides.
  const unsigned char* c_alpn = nullptr;
  unsigned int c_alpn_len = 0;
  SSL_get0_alpn_selected(cssl, &c_alpn, &c_alpn_len);
  const unsigned char* s_alpn = nullptr;
  unsigned int s_alpn_len = 0;
  SSL_get0_alpn_selected(sssl, &s_alpn, &s_alpn_len);
  std::string client_alpn =
      (c_alpn != nullptr && c_alpn_len > 0)
          ? std::string(reinterpret_cast<const char*>(c_alpn), c_alpn_len)
          : std::string();
  std::string server_alpn =
      (s_alpn != nullptr && s_alpn_len > 0)
          ? std::string(reinterpret_cast<const char*>(s_alpn), s_alpn_len)
          : std::string();
  if (client_alpn != kSmokeAlpn || server_alpn != kSmokeAlpn) {
    out.error = "ALPN mismatch: client=" + client_alpn + " server=" + server_alpn;
    return out;
  }
  out.alpn = client_alpn;

  out.client_saw_server_id = client.verify_ctx.verified_peer;
  out.server_saw_client_id = server.verify_ctx.verified_peer;

  if (run_data_transfer) {
    out.bidi_stream_echo_ok =
        client.stream_recv_fin && (client.stream_received == expected_echo);
    out.datagram_ok = (server.datagram_received == dgram_msg);
  }
  return out;
}

}  // namespace

SmokeReport RunAllSmokeChecks() {
  SmokeReport report;

  if (ngtcp2_crypto_ossl_init() != 0) {
    report.error = "ngtcp2_crypto_ossl_init failed";
    return report;
  }

  // 1. BLAKE3 derive_key checks.
  if (!VerifyBlake3(&report)) {
    return report;
  }

  // 2. Ed25519 keygen, sign/verify, 44-byte SPKI DER.
  UniquePkey client_key;
  UniquePkey server_key;
  UniquePkey rogue_key;
  EndpointId client_id{};
  EndpointId server_id{};
  EndpointId rogue_id{};
  if (!GenerateEd25519Key(&client_key, &client_id, &report.error) ||
      !GenerateEd25519Key(&server_key, &server_id, &report.error) ||
      !GenerateEd25519Key(&rogue_key, &rogue_id, &report.error)) {
    return report;
  }
  if (!VerifyEd25519Primitives(client_key.get(), client_id, &report.error) ||
      !VerifyEd25519Primitives(server_key.get(), server_id, &report.error)) {
    return report;
  }
  report.client_endpoint_id_hex = HexEncode(client_id.data(), client_id.size());
  report.server_endpoint_id_hex = HexEncode(server_id.data(), server_id.size());

  // 3. Full QUIC + TLS 1.3 RFC 7250 RPK handshake + bidi stream + datagram.
  auto good = RunInMemoryQuicExchange(client_key.get(), server_key.get(),
                                      server_id, /*run_data_transfer=*/true);
  if (!good.completed || !good.error.empty()) {
    report.error = "Positive QUIC RPK smoke failed: " + good.error;
    return report;
  }
  if (!good.client_saw_server_id.has_value() ||
      *good.client_saw_server_id != server_id) {
    report.error = "Client did not authenticate exact server EndpointId";
    return report;
  }
  if (!good.server_saw_client_id.has_value() ||
      *good.server_saw_client_id != client_id) {
    report.error = "Server did not authenticate exact client EndpointId";
    return report;
  }
  if (!good.sni_absent_on_wire) {
    report.error = "SNI was unexpectedly sent on wire";
    return report;
  }
  if (!good.bidi_stream_echo_ok) {
    report.error = "Bidirectional QUIC stream echo failed";
    return report;
  }
  if (!good.datagram_ok) {
    report.error = "RFC 9221 QUIC datagram transfer failed";
    return report;
  }

  report.negotiated_tls_version = good.tls_version;
  report.negotiated_cipher = good.cipher;
  report.negotiated_group = good.group;
  report.negotiated_alpn = good.alpn;
  report.negotiated_client_cert_type = good.client_cert_type;
  report.negotiated_server_cert_type = good.server_cert_type;
  report.sni_absent_on_wire = good.sni_absent_on_wire;
  report.bidi_stream_echo_ok = good.bidi_stream_echo_ok;
  report.datagram_ok = good.datagram_ok;

  // 4. Negative check: expecting wrong server EndpointId MUST fail handshake.
  auto bad = RunInMemoryQuicExchange(client_key.get(), server_key.get(),
                                     rogue_id, /*run_data_transfer=*/false);
  if (bad.completed || !bad.client_rejected) {
    report.error =
        "Negative RPK check failed: mismatched server EndpointId was accepted";
    return report;
  }
  report.wrong_peer_rejected = true;
  report.ok = true;
  return report;
}

}  // namespace iroh::smoke
