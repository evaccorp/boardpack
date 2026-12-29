#include <gtest/gtest.h>

#include <blake3.h>

#include <array>
#include <cstdint>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "iroh/base/key.hpp"
#include "iroh/base/relay_url.hpp"
#include "iroh/relay/protos/handshake.hpp"

namespace iroh::relay {
namespace {

using base::PublicKey;
using base::RelayUrl;
using base::SecretKey;

/// Matches `TestKeyingMaterial` in `iroh-relay/src/protos/handshake.rs:804-821`.
class TestKeyingMaterial final : public KeyingMaterialExporter {
public:
    explicit TestKeyingMaterial(std::optional<uint64_t> shared_secret)
        : shared_secret_(shared_secret) {}

    std::optional<std::vector<uint8_t>> export_keying_material(
        size_t out_len,
        std::span<const uint8_t> label,
        std::optional<std::span<const uint8_t>> context) const override {
        if (!shared_secret_.has_value()) {
            return std::nullopt;
        }
        std::array<uint8_t, BLAKE3_OUT_LEN> label_key{};
        {
            blake3_hasher h;
            blake3_hasher_init(&h);
            blake3_hasher_update(&h, label.data(), label.size());
            blake3_hasher_finalize(&h, label_key.data(), label_key.size());
        }
        std::array<uint8_t, BLAKE3_OUT_LEN> context_key{};
        {
            blake3_hasher h;
            blake3_hasher_init_keyed(&h, label_key.data());
            if (context.has_value()) {
                blake3_hasher_update(&h, context->data(), context->size());
            }
            blake3_hasher_finalize(&h, context_key.data(), context_key.size());
        }
        std::array<uint8_t, 8> le{};
        const uint64_t secret = *shared_secret_;
        for (size_t i = 0; i < 8; ++i) {
            le[i] = static_cast<uint8_t>((secret >> (i * 8)) & 0xFFU);
        }
        std::vector<uint8_t> output(out_len, 0);
        blake3_hasher h;
        blake3_hasher_init_keyed(&h, context_key.data());
        blake3_hasher_update(&h, le.data(), le.size());
        blake3_hasher_finalize(&h, output.data(), output.size());
        return output;
    }

private:
    std::optional<uint64_t> shared_secret_;
};

SecretKey random_secret_key(std::mt19937_64& rng) {
    std::array<uint8_t, 32> seed{};
    for (size_t i = 0; i < 32; i += 8) {
        uint64_t v = rng();
        for (size_t j = 0; j < 8; ++j) {
            seed[i + j] = static_cast<uint8_t>((v >> (j * 8)) & 0xFFU);
        }
    }
    return SecretKey::from_bytes(seed);
}

std::array<uint8_t, 16> random_challenge_bytes(std::mt19937_64& rng) {
    std::array<uint8_t, 16> out{};
    for (size_t i = 0; i < 16; i += 8) {
        uint64_t v = rng();
        for (size_t j = 0; j < 8; ++j) {
            out[i + j] = static_cast<uint8_t>((v >> (j * 8)) & 0xFFU);
        }
    }
    return out;
}

std::string canonical_url(std::string_view url) {
    auto parsed = RelayUrl::parse(url);
    EXPECT_TRUE(parsed.is_ok()) << url;
    auto canon = parsed.value().signature_canonical();
    EXPECT_TRUE(canon.has_value()) << url;
    return *canon;
}

struct SimResult {
    Result<void, HandshakeError> client;
    Result<std::pair<PublicKey, AuthMechanism>, HandshakeError> server;
};

SimResult simulate_versioned_handshake(const SecretKey& secret_key,
                                       std::optional<uint64_t> client_shared_secret,
                                       std::optional<uint64_t> server_shared_secret,
                                       std::optional<PublicKey> restricted_to,
                                       std::optional<std::string_view> client_url,
                                       std::optional<std::vector<std::string_view>> server_urls) {
    TestKeyingMaterial client_km(client_shared_secret);
    TestKeyingMaterial server_km(server_shared_secret);

    std::optional<std::string> client_canon;
    if (client_url.has_value()) {
        client_canon = canonical_url(*client_url);
    }

    std::optional<RelayUrls> parsed_server_urls;
    if (server_urls.has_value()) {
        auto r = RelayUrls::parse(*server_urls);
        EXPECT_TRUE(r.is_ok());
        parsed_server_urls = std::move(r).value();
    }

    std::optional<std::string> client_auth_header;
    if (auto km = KeyMaterialClientAuth::create(secret_key, client_km)) {
        client_auth_header = km->to_header_value();
    }

    ClientHandshake client(secret_key, client_canon);
    ServerHandshake server(parsed_server_urls);

    std::optional<std::string_view> hdr_view =
        client_auth_header.has_value()
            ? std::optional<std::string_view>(*client_auth_header)
            : std::nullopt;
    auto start_res = server.start(hdr_view, &server_km);
    if (start_res.is_err()) {
        return SimResult{
            .client = Err(start_res.error()),
            .server = Err(start_res.error()),
        };
    }

    SuccessfulAuthentication auth{};
    if (start_res.value().authenticated.has_value()) {
        auth = *start_res.value().authenticated;
    } else {
        auto client_reply = client.on_frame(*start_res.value().outgoing_frame);
        if (client_reply.is_err()) {
            return SimResult{
                .client = Err(client_reply.error()),
                .server = Err(client_reply.error()),
            };
        }
        std::optional<std::vector<uint8_t>> denial;
        auto server_verify = server.on_client_frame(*client_reply.value(), denial);
        if (server_verify.is_err()) {
            Result<void, HandshakeError> client_res = Err(server_verify.error());
            if (denial.has_value()) {
                auto c = client.on_frame(*denial);
                if (c.is_err()) {
                    client_res = Err(std::move(c).error());
                }
            }
            return SimResult{
                .client = std::move(client_res),
                .server = Err(std::move(server_verify).error()),
            };
        }
        auth = server_verify.value();
    }

    const bool allowed = !restricted_to.has_value() || (*restricted_to == auth.client_key);
    auto authz_res = server.authorize(allowed ? AccessDecision::allow_access()
                                              : AccessDecision::deny_access());
    if (authz_res.is_err()) {
        return SimResult{
            .client = Err(authz_res.error()),
            .server = Err(authz_res.error()),
        };
    }

    auto client_final = client.on_frame(authz_res.value().outgoing_frame);
    Result<void, HandshakeError> client_out =
        client_final.is_ok() ? Result<void, HandshakeError>::ok()
                             : Result<void, HandshakeError>::err(client_final.error());

    if (!authz_res.value().allowed) {
        return SimResult{
            .client = std::move(client_out),
            .server = Err(HandshakeError{
                HandshakeErrorKind::ServerDeniedAuth,
                "Server denied authorization",
                authz_res.value().deny_reason,
                FrameType::ServerDeniesAuth,
                {},
            }),
        };
    }

    return SimResult{
        .client = std::move(client_out),
        .server = std::make_pair(authz_res.value().client_key, authz_res.value().mechanism),
    };
}

SimResult simulate_handshake(const SecretKey& secret_key,
                             std::optional<uint64_t> client_shared_secret,
                             std::optional<uint64_t> server_shared_secret,
                             std::optional<PublicKey> restricted_to) {
    return simulate_versioned_handshake(secret_key, client_shared_secret, server_shared_secret,
                                        restricted_to, std::nullopt, std::nullopt);
}

// -----------------------------------------------------------------------------
// All 17 unit tests from iroh-relay/src/protos/handshake.rs
// -----------------------------------------------------------------------------

TEST(HandshakeTest, HandshakeViaSharedSecrets) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);
    auto res = simulate_handshake(sk, 42, 42, std::nullopt);
    ASSERT_TRUE(res.client.is_ok());
    ASSERT_TRUE(res.server.is_ok());
    EXPECT_EQ(res.server.value().first, sk.public_key());
    EXPECT_EQ(res.server.value().second, AuthMechanism::SignedKeyMaterial);
}

TEST(HandshakeTest, HandshakeViaChallenge) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);
    auto res = simulate_handshake(sk, std::nullopt, std::nullopt, std::nullopt);
    ASSERT_TRUE(res.client.is_ok());
    ASSERT_TRUE(res.server.is_ok());
    EXPECT_EQ(res.server.value().first, sk.public_key());
    EXPECT_EQ(res.server.value().second, AuthMechanism::SignedChallenge);
}

TEST(HandshakeTest, HandshakeMismatchingSharedSecrets) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);
    auto res = simulate_handshake(sk, 10, 99, std::nullopt);
    ASSERT_TRUE(res.client.is_ok());
    ASSERT_TRUE(res.server.is_ok());
    EXPECT_EQ(res.server.value().first, sk.public_key());
    EXPECT_EQ(res.server.value().second, AuthMechanism::SignedChallenge);
}

TEST(HandshakeTest, HandshakeChallengeFallback) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);
    auto res = simulate_handshake(sk, std::nullopt, 99, std::nullopt);
    ASSERT_TRUE(res.client.is_ok());
    ASSERT_TRUE(res.server.is_ok());
    EXPECT_EQ(res.server.value().first, sk.public_key());
    EXPECT_EQ(res.server.value().second, AuthMechanism::SignedChallenge);
}

TEST(HandshakeTest, HandshakeWithAuthPositive) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);
    auto res = simulate_handshake(sk, std::nullopt, std::nullopt, sk.public_key());
    ASSERT_TRUE(res.client.is_ok());
    ASSERT_TRUE(res.server.is_ok());
    EXPECT_EQ(res.server.value().first, sk.public_key());
}

TEST(HandshakeTest, HandshakeWithAuthNegative) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);
    const SecretKey wrong_sk = random_secret_key(rng);
    auto res = simulate_handshake(wrong_sk, std::nullopt, std::nullopt, sk.public_key());
    EXPECT_TRUE(res.client.is_err());
    EXPECT_TRUE(res.server.is_err());
    EXPECT_EQ(res.client.error().kind, HandshakeErrorKind::ServerDeniedAuth);
}

TEST(HandshakeTest, HandshakeViaSharedSecretWithAuthNegative) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);
    const SecretKey wrong_sk = random_secret_key(rng);
    auto res = simulate_handshake(wrong_sk, 42, 42, sk.public_key());
    EXPECT_TRUE(res.client.is_err());
    EXPECT_TRUE(res.server.is_err());
    EXPECT_EQ(res.client.error().kind, HandshakeErrorKind::ServerDeniedAuth);
}

TEST(HandshakeTest, ClientAuthRoundtrip) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);
    const ServerChallenge challenge = ServerChallenge::from_bytes(random_challenge_bytes(rng));
    const ClientAuth auth = ClientAuth::create(sk, challenge, std::nullopt);

    // Postcard exact 97 bytes: [32B pk][0x40][64B sig].
    const auto postcard_bytes = auth.encode_postcard();
    ASSERT_EQ(postcard_bytes.size(), kClientAuthPostcardLength);
    EXPECT_EQ(postcard_bytes[32], 0x40U);

    auto decoded = ClientAuth::decode_postcard(postcard_bytes);
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded.value(), auth);

    // Wire frame exact 98 bytes: [0x01][32B pk][0x40][64B sig].
    const auto frame_bytes = auth.encode_frame();
    ASSERT_EQ(frame_bytes.size(), kClientAuthFrameLength);
    EXPECT_EQ(frame_bytes[0], 0x01U);
    EXPECT_EQ(frame_bytes[33], 0x40U);

    auto decoded_frame = ClientAuth::decode_frame(frame_bytes);
    ASSERT_TRUE(decoded_frame.is_ok());
    EXPECT_EQ(decoded_frame.value(), auth);
}

TEST(HandshakeTest, KmClientAuthRoundtrip) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);
    TestKeyingMaterial km(42);
    auto auth = KeyMaterialClientAuth::create(sk, km);
    ASSERT_TRUE(auth.has_value());

    // Exact 113 bytes postcard: [32B pk][0x40][64B sig][16B suffix].
    const auto bytes = auth->encode_postcard();
    ASSERT_EQ(bytes.size(), kKeyMaterialClientAuthPostcardLength);
    EXPECT_EQ(bytes[32], 0x40U);

    auto decoded = KeyMaterialClientAuth::decode_postcard(bytes);
    ASSERT_TRUE(decoded.is_ok());
    EXPECT_EQ(decoded.value(), *auth);

    // Header BASE64URL_NOPAD roundtrip.
    const std::string header = auth->to_header_value();
    EXPECT_EQ(header.find('='), std::string::npos);
    auto from_hdr = KeyMaterialClientAuth::from_header_value(header);
    ASSERT_TRUE(from_hdr.is_ok());
    EXPECT_EQ(from_hdr.value(), *auth);
}

TEST(HandshakeTest, ChallengeVerification) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);
    const ServerChallenge challenge = ServerChallenge::from_bytes(random_challenge_bytes(rng));
    const ClientAuth auth = ClientAuth::create(sk, challenge, std::nullopt);
    EXPECT_TRUE(auth.verify(challenge, std::nullopt).is_ok());
}

TEST(HandshakeTest, KeyMaterialVerification) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);
    TestKeyingMaterial km(42);
    auto auth = KeyMaterialClientAuth::create(sk, km);
    ASSERT_TRUE(auth.has_value());
    EXPECT_TRUE(auth->verify(km).is_ok());

    TestKeyingMaterial wrong_km(99);
    auto mismatch = auth->verify(wrong_km);
    ASSERT_TRUE(mismatch.is_err());
    EXPECT_EQ(mismatch.error().kind, VerificationErrorKind::MismatchedSuffix);

    TestKeyingMaterial no_km(std::nullopt);
    auto none_err = auth->verify(no_km);
    ASSERT_TRUE(none_err.is_err());
    EXPECT_EQ(none_err.error().kind, VerificationErrorKind::NoKeyingMaterial);
}

TEST(HandshakeTest, HandshakeV3ViaChallenge) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);
    auto res = simulate_versioned_handshake(
        sk, std::nullopt, std::nullopt, std::nullopt, "https://relay.example.com/",
        std::vector<std::string_view>{"https://other.example.com/",
                                      "wss://Relay.Example.com.:443"});
    ASSERT_TRUE(res.client.is_ok());
    ASSERT_TRUE(res.server.is_ok());
    EXPECT_EQ(res.server.value().first, sk.public_key());
    EXPECT_EQ(res.server.value().second, AuthMechanism::SignedChallenge);
}

TEST(HandshakeTest, HandshakeV3ViaSharedSecrets) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);
    auto res = simulate_versioned_handshake(
        sk, 42, 42, std::nullopt, "https://relay.example.com/",
        std::vector<std::string_view>{"https://relay.example.com/"});
    ASSERT_TRUE(res.client.is_ok());
    ASSERT_TRUE(res.server.is_ok());
    EXPECT_EQ(res.server.value().second, AuthMechanism::SignedKeyMaterial);
}

TEST(HandshakeTest, HandshakeV3MismatchingSharedSecrets) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);

    // Matching URL falls back to v3 challenge and succeeds.
    auto ok_res = simulate_versioned_handshake(
        sk, 10, 99, std::nullopt, "https://relay.example.com/",
        std::vector<std::string_view>{"https://relay.example.com/"});
    ASSERT_TRUE(ok_res.client.is_ok());
    ASSERT_TRUE(ok_res.server.is_ok());
    EXPECT_EQ(ok_res.server.value().second, AuthMechanism::SignedChallenge);

    // Malicious URL fails during v3 challenge fallback.
    auto bad_res = simulate_versioned_handshake(
        sk, 10, 99, std::nullopt, "https://malicious.example.com/",
        std::vector<std::string_view>{"https://relay.example.com/"});
    EXPECT_TRUE(bad_res.client.is_err());
    EXPECT_TRUE(bad_res.server.is_err());
}

TEST(HandshakeTest, HandshakeV3RejectsSignatureForOtherRelay) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);
    auto res = simulate_versioned_handshake(
        sk, std::nullopt, std::nullopt, std::nullopt, "https://malicious.example.com/",
        std::vector<std::string_view>{"https://relay.example.com/"});
    EXPECT_TRUE(res.client.is_err());
    EXPECT_TRUE(res.server.is_err());
}

TEST(HandshakeTest, HandshakeVersionMismatchFails) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);

    // Client V3 vs Server V2.
    {
        auto res = simulate_versioned_handshake(sk, std::nullopt, std::nullopt, std::nullopt,
                                                "https://relay.example.com/", std::nullopt);
        EXPECT_TRUE(res.client.is_err());
        EXPECT_TRUE(res.server.is_err());
    }
    // Client V2 vs Server V3.
    {
        auto res = simulate_versioned_handshake(
            sk, std::nullopt, std::nullopt, std::nullopt, std::nullopt,
            std::vector<std::string_view>{"https://relay.example.com/"});
        EXPECT_TRUE(res.client.is_err());
        EXPECT_TRUE(res.server.is_err());
    }
}

TEST(HandshakeTest, ChallengeVerificationBindsUrl) {
    std::mt19937_64 rng(0);
    const SecretKey sk = random_secret_key(rng);
    const ServerChallenge challenge = ServerChallenge::from_bytes(random_challenge_bytes(rng));
    const std::string relay = canonical_url("https://relay.example.com/");

    const ClientAuth bound = ClientAuth::create(sk, challenge, relay);
    EXPECT_TRUE(bound.verify(challenge, relay).is_ok());
    EXPECT_TRUE(bound.verify(challenge, std::nullopt).is_err());

    for (std::string_view other : {
             "http://relay.example.com/",
             "https://relay.example.com:8443/",
             "https://relay.example.com/other/",
             "https://other.example.com/",
         }) {
        EXPECT_TRUE(bound.verify(challenge, canonical_url(other)).is_err()) << other;
    }

    const ClientAuth unbound = ClientAuth::create(sk, challenge, std::nullopt);
    EXPECT_TRUE(unbound.verify(challenge, relay).is_err());
}

TEST(HandshakeTest, WireFramingAndRelayUrlsValidation) {
    // ServerChallenge = [0x00][16B] (17 bytes).
    ServerChallenge sc{};
    sc.challenge.fill(0xAB);
    const auto sc_frame = sc.encode_frame();
    ASSERT_EQ(sc_frame.size(), 17U);
    EXPECT_EQ(sc_frame[0], 0x00U);
    auto sc_dec = ServerChallenge::decode_frame(sc_frame);
    ASSERT_TRUE(sc_dec.is_ok());
    EXPECT_EQ(sc_dec.value(), sc);

    // ServerConfirmsAuth = [0x02] (1 byte).
    const auto conf_frame = ServerConfirmsAuth{}.encode_frame();
    ASSERT_EQ(conf_frame.size(), 1U);
    EXPECT_EQ(conf_frame[0], 0x02U);
    EXPECT_TRUE(ServerConfirmsAuth::decode_frame(conf_frame).is_ok());

    // ServerDeniesAuth = [0x03][uleb128 len][utf8].
    const auto deny_frame = ServerDeniesAuth{"denied"}.encode_frame();
    ASSERT_EQ(deny_frame.size(), 8U);
    EXPECT_EQ(deny_frame[0], 0x03U);
    EXPECT_EQ(deny_frame[1], 6U);
    auto deny_dec = ServerDeniesAuth::decode_frame(deny_frame);
    ASSERT_TRUE(deny_dec.is_ok());
    EXPECT_EQ(deny_dec.value().reason, "denied");

    // RelayUrls rejects empty & unsupported URLs, deduplicates equivalent canonical forms.
    auto empty_res = RelayUrls::parse({});
    ASSERT_TRUE(empty_res.is_err());
    EXPECT_EQ(empty_res.error().kind, InvalidRelayUrlsKind::Empty);

    std::vector<std::string_view> bad = {"foo://relay.example.com/"};
    auto bad_res = RelayUrls::parse(bad);
    ASSERT_TRUE(bad_res.is_err());
    EXPECT_EQ(bad_res.error().kind, InvalidRelayUrlsKind::Unsupported);

    std::vector<std::string_view> dupes = {
        "https://relay.example.com/",
        "wss://Relay.Example.COM.:443/",
    };
    auto dedup_res = RelayUrls::parse(dupes);
    ASSERT_TRUE(dedup_res.is_ok());
    EXPECT_EQ(dedup_res.value().canonical_urls().size(), 1U);
    EXPECT_EQ(dedup_res.value().canonical_urls()[0], "https://relay.example.com/");
}

TEST(HandshakeTest, TryGenerateProducesRandomNonZeroChallenges) {
    auto c1 = ServerChallenge::try_generate();
    auto c2 = ServerChallenge::try_generate();
    ASSERT_TRUE(c1.is_ok());
    ASSERT_TRUE(c2.is_ok());
    const std::array<uint8_t, kChallengeLength> zeros{};
    EXPECT_NE(c1.value().challenge, zeros);
    EXPECT_NE(c2.value().challenge, zeros);
    EXPECT_NE(c1.value().challenge, c2.value().challenge);
}

TEST(HandshakeTest, RejectsOversizedHandshakeInputsBeforeDecoding) {
    // Oversized ClientAuth postcard/frame rejected immediately.
    std::vector<uint8_t> big_client_auth(kMaxPacketSize + 100, 0x41);
    big_client_auth[0] = static_cast<uint8_t>(FrameType::ClientAuth);
    EXPECT_TRUE(ClientAuth::decode_frame(big_client_auth).is_err());
    EXPECT_TRUE(ClientAuth::decode_postcard(big_client_auth).is_err());

    // Wrong-length (non-canonical / extra bytes) ClientAuth postcard rejected.
    std::vector<uint8_t> trailing_auth(kClientAuthPostcardLength + 1, 0);
    EXPECT_TRUE(ClientAuth::decode_postcard(trailing_auth).is_err());

    // Oversized KeyMaterialClientAuth header & postcard rejected before base64 decoding.
    const std::string huge_header(65536, 'A');
    auto hdr_res = KeyMaterialClientAuth::from_header_value(huge_header);
    ASSERT_TRUE(hdr_res.is_err());
    EXPECT_EQ(hdr_res.error().kind, HandshakeErrorKind::ClientAuthHeaderInvalid);

    std::vector<uint8_t> big_km(kKeyMaterialClientAuthPostcardLength + 16, 0);
    EXPECT_TRUE(KeyMaterialClientAuth::decode_postcard(big_km).is_err());

    // Oversized ServerDeniesAuth payload rejected.
    std::vector<uint8_t> big_denial(kMaxPacketSize + 16, 'x');
    EXPECT_TRUE(ServerDeniesAuth::decode_payload(big_denial).is_err());
}

}  // namespace
}  // namespace iroh::relay
