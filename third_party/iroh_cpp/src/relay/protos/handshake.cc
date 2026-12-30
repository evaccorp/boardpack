#include "iroh/relay/protos/handshake.hpp"

#include <blake3.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "iroh/base/encoding.hpp"
#include "iroh/base/postcard.hpp"

namespace iroh::relay {
namespace {

// Exact BASE64URL_NOPAD encoded character length of `kKeyMaterialClientAuthPostcardLength` (113B).
inline constexpr size_t kKeyMaterialClientAuthHeaderLength =
    ((kKeyMaterialClientAuthPostcardLength * 4) + 2) / 3;  // 151

struct ScopedCleanseVec {
    std::vector<uint8_t>* vec = nullptr;
    ~ScopedCleanseVec() {
        if (vec != nullptr && !vec->empty()) {
            OPENSSL_cleanse(vec->data(), vec->size());
        }
    }
};

HandshakeError make_frame_type_error(const FrameTypeError& err) {
    return HandshakeError{
        HandshakeErrorKind::FrameType,
        err.message,
        {},
        std::nullopt,
        {},
    };
}

HandshakeError make_unexpected_frame_error(FrameType got,
                                           std::initializer_list<FrameType> expected) {
    std::vector<FrameType> exp(expected.begin(), expected.end());
    std::string msg = "Unexpected tag, got ";
    msg += frame_type_name(got);
    msg += ", expected one of [";
    for (size_t i = 0; i < exp.size(); ++i) {
        if (i > 0) msg += ", ";
        msg += frame_type_name(exp[i]);
    }
    msg += "]";
    return HandshakeError{
        HandshakeErrorKind::UnexpectedFrameType,
        std::move(msg),
        {},
        got,
        std::move(exp),
    };
}

HandshakeError make_deser_error(FrameType ft, std::string_view detail) {
    std::string msg = "Handshake failed while deserializing ";
    msg += frame_type_name(ft);
    msg += " frame: ";
    msg += detail;
    return HandshakeError{
        HandshakeErrorKind::Deserialization,
        std::move(msg),
        {},
        ft,
        {},
    };
}

Result<std::pair<FrameType, std::span<const uint8_t>>, HandshakeError> decode_tagged_frame(
    std::span<const uint8_t> frame, std::initializer_list<FrameType> expected) {
    std::span<const uint8_t> cursor = frame;
    auto ft_res = frame_type_decode(cursor);
    if (ft_res.is_err()) {
        return Err(make_frame_type_error(ft_res.error()));
    }
    const FrameType ft = ft_res.value();
    const bool ok = std::find(expected.begin(), expected.end(), ft) != expected.end();
    if (!ok) {
        return Err(make_unexpected_frame_error(ft, expected));
    }
    return std::make_pair(ft, cursor);
}

}  // namespace

// -----------------------------------------------------------------------------
// ServerChallenge
// -----------------------------------------------------------------------------

Result<ServerChallenge, HandshakeError> ServerChallenge::try_generate() {
    ServerChallenge sc{};
    if (RAND_bytes(sc.challenge.data(), static_cast<int>(sc.challenge.size())) != 1) {
        OPENSSL_cleanse(sc.challenge.data(), sc.challenge.size());
        return Err(HandshakeError{
            HandshakeErrorKind::InvalidState,
            "CSPRNG failure generating relay server challenge",
            {},
            std::nullopt,
            {},
        });
    }
    return sc;
}

ServerChallenge ServerChallenge::generate() {
    auto res = try_generate();
    if (res.is_err()) {
        std::abort();
    }
    return res.value();
}

std::array<uint8_t, 32> ServerChallenge::message_to_sign(
    std::optional<std::string_view> canonical_relay_url) const {
    std::array<uint8_t, 32> out{};
    blake3_hasher hasher;
    if (!canonical_relay_url.has_value()) {
        blake3_hasher_init_derive_key_raw(&hasher, kDomainSepChallengeV1.data(),
                                          kDomainSepChallengeV1.size());
        blake3_hasher_update(&hasher, challenge.data(), challenge.size());
    } else {
        blake3_hasher_init_derive_key_raw(&hasher, kDomainSepChallengeV3.data(),
                                          kDomainSepChallengeV3.size());
        blake3_hasher_update(&hasher, challenge.data(), challenge.size());
        blake3_hasher_update(&hasher, canonical_relay_url->data(), canonical_relay_url->size());
    }
    blake3_hasher_finalize(&hasher, out.data(), out.size());
    return out;
}

std::vector<uint8_t> ServerChallenge::encode_postcard() const {
    base::PostcardEncoder enc(kChallengeLength);
    enc.write_fixed_bytes(challenge);
    return std::move(enc).finish();
}

std::vector<uint8_t> ServerChallenge::encode_frame() const {
    std::vector<uint8_t> out;
    out.reserve(1 + kChallengeLength);
    frame_type_encode(FrameType::ServerChallenge, out);
    out.insert(out.end(), challenge.begin(), challenge.end());
    return out;
}

Result<ServerChallenge, HandshakeError> ServerChallenge::decode_payload(
    std::span<const uint8_t> payload) {
    base::PostcardDecoder dec(payload);
    auto arr = dec.read_fixed_array<kChallengeLength>();
    if (arr.is_err()) {
        return Err(make_deser_error(FrameType::ServerChallenge, arr.error().message));
    }
    if (auto fin = dec.finish(); fin.is_err()) {
        return Err(make_deser_error(FrameType::ServerChallenge, fin.error().message));
    }
    return ServerChallenge{arr.value()};
}

Result<ServerChallenge, HandshakeError> ServerChallenge::decode_frame(
    std::span<const uint8_t> frame) {
    auto tagged = decode_tagged_frame(frame, {FrameType::ServerChallenge});
    if (tagged.is_err()) {
        return Err(std::move(tagged).error());
    }
    return decode_payload(tagged.value().second);
}

// -----------------------------------------------------------------------------
// ClientAuth
// -----------------------------------------------------------------------------

ClientAuth ClientAuth::create(const base::SecretKey& secret_key,
                              const ServerChallenge& challenge,
                              std::optional<std::string_view> canonical_relay_url) {
    const auto msg = challenge.message_to_sign(canonical_relay_url);
    return ClientAuth{
        .public_key = secret_key.public_key(),
        .signature = secret_key.sign(msg),
    };
}

Result<void, VerificationError> ClientAuth::verify(
    const ServerChallenge& challenge,
    std::optional<std::string_view> canonical_relay_url) const {
    const auto msg = challenge.message_to_sign(canonical_relay_url);
    auto res = public_key.verify(msg, signature);
    if (res.is_err()) {
        return Err(VerificationError{
            VerificationErrorKind::SignatureInvalid,
            "Client signature invalid for public key " + public_key.to_string() + ": " +
                res.error().message,
            {},
            {},
        });
    }
    return Result<void, VerificationError>::ok();
}

std::vector<uint8_t> ClientAuth::encode_postcard() const {
    base::PostcardEncoder enc(kClientAuthPostcardLength);
    public_key.encode_postcard(enc);
    // Rust ClientAuth uses `#[serde(with = "serde_bytes")] signature: [u8; 64]`,
    // which writes ULEB128 length (0x40 = 64) followed by 64 raw signature bytes.
    enc.write_bytes(signature.as_span());
    return std::move(enc).finish();
}

std::vector<uint8_t> ClientAuth::encode_frame() const {
    std::vector<uint8_t> out;
    out.reserve(kClientAuthFrameLength);
    frame_type_encode(FrameType::ClientAuth, out);
    auto body = encode_postcard();
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

Result<ClientAuth, HandshakeError> ClientAuth::decode_postcard(std::span<const uint8_t> payload) {
    if (payload.size() != kClientAuthPostcardLength) {
        return Err(make_deser_error(FrameType::ClientAuth, "invalid ClientAuth payload length"));
    }
    base::PostcardDecoder dec(payload);
    auto pk = base::PublicKey::decode_postcard(dec);
    if (pk.is_err()) {
        return Err(make_deser_error(FrameType::ClientAuth, pk.error().message));
    }
    auto sig_bytes = dec.read_bytes();
    if (sig_bytes.is_err()) {
        return Err(make_deser_error(FrameType::ClientAuth, sig_bytes.error().message));
    }
    if (sig_bytes.value().size() != base::Signature::kLength) {
        return Err(make_deser_error(FrameType::ClientAuth, "signature must be 64 bytes"));
    }
    auto sig = base::Signature::try_from(sig_bytes.value());
    if (sig.is_err()) {
        return Err(make_deser_error(FrameType::ClientAuth, sig.error().message));
    }
    if (auto fin = dec.finish(); fin.is_err()) {
        return Err(make_deser_error(FrameType::ClientAuth, fin.error().message));
    }
    return ClientAuth{pk.value(), sig.value()};
}

Result<ClientAuth, HandshakeError> ClientAuth::decode_frame(std::span<const uint8_t> frame) {
    if (frame.size() > kMaxPacketSize) {
        return Err(make_deser_error(FrameType::ClientAuth, "ClientAuth frame exceeds max size"));
    }
    auto tagged = decode_tagged_frame(frame, {FrameType::ClientAuth});
    if (tagged.is_err()) {
        return Err(std::move(tagged).error());
    }
    return decode_postcard(tagged.value().second);
}

// -----------------------------------------------------------------------------
// KeyMaterialClientAuth
// -----------------------------------------------------------------------------

std::optional<KeyMaterialClientAuth> KeyMaterialClientAuth::create(
    const base::SecretKey& secret_key, const KeyingMaterialExporter& exporter) {
    const base::PublicKey pk = secret_key.public_key();
    const std::span<const uint8_t> label(
        reinterpret_cast<const uint8_t*>(kDomainSepTlsExportLabel.data()),
        kDomainSepTlsExportLabel.size());
    const std::span<const uint8_t> context(pk.as_bytes().data(), pk.as_bytes().size());

    auto km = exporter.export_keying_material(32, label, context);
    ScopedCleanseVec cleanse_km{km.has_value() ? &(*km) : nullptr};
    if (!km.has_value() || km->size() != 32) {
        return std::nullopt;
    }

    std::span<const uint8_t> message(km->data(), 16);
    std::array<uint8_t, 16> suffix{};
    std::memcpy(suffix.data(), km->data() + 16, 16);

    return KeyMaterialClientAuth{
        .public_key = pk,
        .signature = secret_key.sign(message),
        .key_material_suffix = suffix,
    };
}

Result<void, VerificationError> KeyMaterialClientAuth::verify(
    const KeyingMaterialExporter& exporter) const {
    const std::span<const uint8_t> label(
        reinterpret_cast<const uint8_t*>(kDomainSepTlsExportLabel.data()),
        kDomainSepTlsExportLabel.size());
    const std::span<const uint8_t> context(public_key.as_bytes().data(),
                                           public_key.as_bytes().size());

    auto km = exporter.export_keying_material(32, label, context);
    ScopedCleanseVec cleanse_km{km.has_value() ? &(*km) : nullptr};
    if (!km.has_value() || km->size() != 32) {
        return Err(VerificationError{
            VerificationErrorKind::NoKeyingMaterial,
            "Couldn't export TLS keying material on our end",
            {},
            {},
        });
    }

    std::span<const uint8_t> message(km->data(), 16);
    std::array<uint8_t, 16> actual_suffix{};
    std::memcpy(actual_suffix.data(), km->data() + 16, 16);

    if (CRYPTO_memcmp(actual_suffix.data(), key_material_suffix.data(),
                      actual_suffix.size()) != 0) {
        return Err(VerificationError{
            VerificationErrorKind::MismatchedSuffix,
            "Client didn't extract the same keying material (suffix mismatch)",
            key_material_suffix,
            actual_suffix,
        });
    }

    auto res = public_key.verify(message, signature);
    if (res.is_err()) {
        return Err(VerificationError{
            VerificationErrorKind::SignatureInvalid,
            "Client key-material signature invalid for public key " + public_key.to_string(),
            {},
            {},
        });
    }
    return Result<void, VerificationError>::ok();
}

std::vector<uint8_t> KeyMaterialClientAuth::encode_postcard() const {
    base::PostcardEncoder enc(kKeyMaterialClientAuthPostcardLength);
    public_key.encode_postcard(enc);
    enc.write_bytes(signature.as_span());
    enc.write_fixed_bytes(key_material_suffix);
    return std::move(enc).finish();
}

Result<KeyMaterialClientAuth, HandshakeError> KeyMaterialClientAuth::decode_postcard(
    std::span<const uint8_t> bytes) {
    if (bytes.size() != kKeyMaterialClientAuthPostcardLength) {
        return Err(HandshakeError{
            HandshakeErrorKind::ClientAuthHeaderInvalid,
            "Invalid KeyMaterialClientAuth payload length",
            {},
            std::nullopt,
            {},
        });
    }
    base::PostcardDecoder dec(bytes);
    auto pk = base::PublicKey::decode_postcard(dec);
    if (pk.is_err()) {
        return Err(HandshakeError{
            HandshakeErrorKind::ClientAuthHeaderInvalid,
            "Failed to decode KeyMaterialClientAuth public_key: " + pk.error().message,
            {},
            std::nullopt,
            {},
        });
    }
    auto sig_bytes = dec.read_bytes();
    if (sig_bytes.is_err() || sig_bytes.value().size() != base::Signature::kLength) {
        return Err(HandshakeError{
            HandshakeErrorKind::ClientAuthHeaderInvalid,
            "Failed to decode KeyMaterialClientAuth signature",
            {},
            std::nullopt,
            {},
        });
    }
    auto sig = base::Signature::try_from(sig_bytes.value());
    if (sig.is_err()) {
        return Err(HandshakeError{
            HandshakeErrorKind::ClientAuthHeaderInvalid,
            "Invalid KeyMaterialClientAuth signature bytes",
            {},
            std::nullopt,
            {},
        });
    }
    auto suffix = dec.read_fixed_array<16>();
    if (suffix.is_err()) {
        return Err(HandshakeError{
            HandshakeErrorKind::ClientAuthHeaderInvalid,
            "Failed to decode KeyMaterialClientAuth suffix: " + suffix.error().message,
            {},
            std::nullopt,
            {},
        });
    }
    if (auto fin = dec.finish(); fin.is_err()) {
        return Err(HandshakeError{
            HandshakeErrorKind::ClientAuthHeaderInvalid,
            "Trailing bytes in KeyMaterialClientAuth",
            {},
            std::nullopt,
            {},
        });
    }
    return KeyMaterialClientAuth{pk.value(), sig.value(), suffix.value()};
}

std::string KeyMaterialClientAuth::to_header_value() const {
    auto encoded = encode_postcard();
    return base::base64url_encode_nopad(encoded);
}

Result<KeyMaterialClientAuth, HandshakeError> KeyMaterialClientAuth::from_header_value(
    std::string_view header_value) {
    if (header_value.size() != kKeyMaterialClientAuthHeaderLength) {
        return Err(HandshakeError{
            HandshakeErrorKind::ClientAuthHeaderInvalid,
            "Invalid length for client auth header",
            {},
            std::nullopt,
            {},
        });
    }
    auto raw = base::base64url_decode_nopad(header_value);
    if (raw.is_err()) {
        return Err(HandshakeError{
            HandshakeErrorKind::ClientAuthHeaderInvalid,
            "Invalid base64url in client auth header: " + raw.error().message,
            {},
            std::nullopt,
            {},
        });
    }
    return decode_postcard(raw.value());
}

// -----------------------------------------------------------------------------
// ServerConfirmsAuth & ServerDeniesAuth
// -----------------------------------------------------------------------------

std::vector<uint8_t> ServerConfirmsAuth::encode_frame() const {
    std::vector<uint8_t> out;
    out.reserve(1);
    frame_type_encode(FrameType::ServerConfirmsAuth, out);
    return out;
}

Result<ServerConfirmsAuth, HandshakeError> ServerConfirmsAuth::decode_payload(
    std::span<const uint8_t> payload) {
    if (!payload.empty()) {
        return Err(make_deser_error(FrameType::ServerConfirmsAuth, "unexpected payload bytes"));
    }
    return ServerConfirmsAuth{};
}

Result<ServerConfirmsAuth, HandshakeError> ServerConfirmsAuth::decode_frame(
    std::span<const uint8_t> frame) {
    auto tagged = decode_tagged_frame(frame, {FrameType::ServerConfirmsAuth});
    if (tagged.is_err()) {
        return Err(std::move(tagged).error());
    }
    return decode_payload(tagged.value().second);
}

std::vector<uint8_t> ServerDeniesAuth::encode_frame() const {
    std::vector<uint8_t> out;
    frame_type_encode(FrameType::ServerDeniesAuth, out);
    base::PostcardEncoder enc(reason.size() + 4);
    enc.write_string(reason);
    auto body = std::move(enc).finish();
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

Result<ServerDeniesAuth, HandshakeError> ServerDeniesAuth::decode_payload(
    std::span<const uint8_t> payload) {
    if (payload.size() > kMaxPacketSize) {
        return Err(make_deser_error(FrameType::ServerDeniesAuth, "denial payload too large"));
    }
    base::PostcardDecoder dec(payload);
    auto s = dec.read_string();
    if (s.is_err()) {
        return Err(make_deser_error(FrameType::ServerDeniesAuth, s.error().message));
    }
    if (auto fin = dec.finish(); fin.is_err()) {
        return Err(make_deser_error(FrameType::ServerDeniesAuth, fin.error().message));
    }
    return ServerDeniesAuth{std::move(s).value()};
}

Result<ServerDeniesAuth, HandshakeError> ServerDeniesAuth::decode_frame(
    std::span<const uint8_t> frame) {
    auto tagged = decode_tagged_frame(frame, {FrameType::ServerDeniesAuth});
    if (tagged.is_err()) {
        return Err(std::move(tagged).error());
    }
    return decode_payload(tagged.value().second);
}

// -----------------------------------------------------------------------------
// RelayUrls
// -----------------------------------------------------------------------------

Result<RelayUrls, InvalidRelayUrls> RelayUrls::create(std::span<const base::RelayUrl> urls) {
    std::vector<std::string> canonical;
    canonical.reserve(urls.size());
    for (const auto& url : urls) {
        auto canon = url.signature_canonical();
        if (!canon.has_value()) {
            return Err(InvalidRelayUrls{
                InvalidRelayUrlsKind::Unsupported,
                "Unsupported relay URL: " + url.as_str(),
                url,
            });
        }
        if (std::find(canonical.begin(), canonical.end(), *canon) == canonical.end()) {
            canonical.push_back(std::move(*canon));
        }
    }
    if (canonical.empty()) {
        return Err(InvalidRelayUrls{
            InvalidRelayUrlsKind::Empty,
            "No relay URLs given",
            std::nullopt,
        });
    }
    return RelayUrls(std::move(canonical));
}

Result<RelayUrls, InvalidRelayUrls> RelayUrls::parse(std::span<const std::string_view> urls) {
    std::vector<base::RelayUrl> parsed;
    parsed.reserve(urls.size());
    for (std::string_view s : urls) {
        auto u = base::RelayUrl::parse(s);
        if (u.is_err()) {
            return Err(InvalidRelayUrls{
                InvalidRelayUrlsKind::Unsupported,
                "Invalid relay URL '" + std::string(s) + "': " + u.error().message,
                std::nullopt,
            });
        }
        parsed.push_back(std::move(u).value());
    }
    return create(parsed);
}

Result<void, VerificationError> RelayUrls::verify(const ClientAuth& client_auth,
                                                  const ServerChallenge& challenge) const {
    auto first = client_auth.verify(challenge, urls_[0]);
    if (first.is_ok()) {
        return first;
    }
    for (size_t i = 1; i < urls_.size(); ++i) {
        auto res = client_auth.verify(challenge, urls_[i]);
        if (res.is_ok()) {
            return res;
        }
    }
    return first;
}

// -----------------------------------------------------------------------------
// ClientHandshake
// -----------------------------------------------------------------------------

ClientHandshake::ClientHandshake(base::SecretKey secret_key,
                                 std::optional<std::string> canonical_relay_url)
    : secret_key_(std::move(secret_key)),
      canonical_relay_url_(std::move(canonical_relay_url)) {}

Result<std::optional<std::vector<uint8_t>>, HandshakeError> ClientHandshake::on_frame(
    std::span<const uint8_t> frame) {
    if (state_ == State::AwaitingChallengeOrResponse) {
        auto tagged = decode_tagged_frame(
            frame, {FrameType::ServerChallenge, FrameType::ServerConfirmsAuth,
                    FrameType::ServerDeniesAuth});
        if (tagged.is_err()) {
            state_ = State::Failed;
            return Err(std::move(tagged).error());
        }
        const auto [ft, payload] = tagged.value();
        if (ft == FrameType::ServerChallenge) {
            auto challenge = ServerChallenge::decode_payload(payload);
            if (challenge.is_err()) {
                state_ = State::Failed;
                return Err(std::move(challenge).error());
            }
            std::optional<std::string_view> url_view =
                canonical_relay_url_.has_value()
                    ? std::optional<std::string_view>(*canonical_relay_url_)
                    : std::nullopt;
            const auto auth = ClientAuth::create(secret_key_, challenge.value(), url_view);
            signed_challenge_ = true;
            state_ = State::AwaitingConfirmation;
            return std::optional<std::vector<uint8_t>>(auth.encode_frame());
        }
        if (ft == FrameType::ServerConfirmsAuth) {
            auto conf = ServerConfirmsAuth::decode_payload(payload);
            if (conf.is_err()) {
                state_ = State::Failed;
                return Err(std::move(conf).error());
            }
            state_ = State::Completed;
            return std::optional<std::vector<uint8_t>>(std::nullopt);
        }
        // ServerDeniesAuth
        auto denial = ServerDeniesAuth::decode_payload(payload);
        state_ = State::Failed;
        if (denial.is_err()) {
            return Err(std::move(denial).error());
        }
        return Err(HandshakeError{
            HandshakeErrorKind::ServerDeniedAuth,
            "The relay denied our authentication (" + denial.value().reason + ")",
            denial.value().reason,
            FrameType::ServerDeniesAuth,
            {},
        });
    }

    if (state_ == State::AwaitingConfirmation) {
        auto tagged =
            decode_tagged_frame(frame, {FrameType::ServerConfirmsAuth, FrameType::ServerDeniesAuth});
        if (tagged.is_err()) {
            state_ = State::Failed;
            return Err(std::move(tagged).error());
        }
        const auto [ft, payload] = tagged.value();
        if (ft == FrameType::ServerConfirmsAuth) {
            auto conf = ServerConfirmsAuth::decode_payload(payload);
            if (conf.is_err()) {
                state_ = State::Failed;
                return Err(std::move(conf).error());
            }
            state_ = State::Completed;
            return std::optional<std::vector<uint8_t>>(std::nullopt);
        }
        auto denial = ServerDeniesAuth::decode_payload(payload);
        state_ = State::Failed;
        if (denial.is_err()) {
            return Err(std::move(denial).error());
        }
        return Err(HandshakeError{
            HandshakeErrorKind::ServerDeniedAuth,
            "The relay denied our authentication (" + denial.value().reason + ")",
            denial.value().reason,
            FrameType::ServerDeniesAuth,
            {},
        });
    }

    return Err(HandshakeError{
        HandshakeErrorKind::InvalidState,
        "ClientHandshake received frame after completion or failure",
        {},
        std::nullopt,
        {},
    });
}

// -----------------------------------------------------------------------------
// ServerHandshake
// -----------------------------------------------------------------------------

ServerHandshake::ServerHandshake(std::optional<RelayUrls> relay_urls)
    : relay_urls_(std::move(relay_urls)) {}

Result<ServerHandshake::StartResult, HandshakeError> ServerHandshake::start(
    std::optional<std::string_view> client_auth_header,
    const KeyingMaterialExporter* exporter,
    std::optional<std::array<uint8_t, kChallengeLength>> deterministic_challenge) {
    if (state_ != State::Initial) {
        return Err(HandshakeError{
            HandshakeErrorKind::InvalidState,
            "ServerHandshake::start called more than once",
            {},
            std::nullopt,
            {},
        });
    }

    if (client_auth_header.has_value()) {
        auto km_auth = KeyMaterialClientAuth::from_header_value(*client_auth_header);
        if (km_auth.is_err()) {
            state_ = State::Failed;
            return Err(std::move(km_auth).error());
        }
        if (exporter != nullptr && km_auth.value().verify(*exporter).is_ok()) {
            SuccessfulAuthentication auth{
                km_auth.value().public_key,
                AuthMechanism::SignedKeyMaterial,
            };
            authenticated_ = auth;
            state_ = State::Authenticated;
            return StartResult{
                .outgoing_frame = std::nullopt,
                .authenticated = auth,
            };
        }
        // Verification failure on TLS keying material falls back to challenge-response.
    }

    if (deterministic_challenge.has_value()) {
        challenge_ = ServerChallenge::from_bytes(*deterministic_challenge);
    } else {
        auto gen = ServerChallenge::try_generate();
        if (gen.is_err()) {
            state_ = State::Failed;
            return Err(std::move(gen).error());
        }
        challenge_ = gen.value();
    }
    state_ = State::AwaitingClientAuth;
    return StartResult{
        .outgoing_frame = challenge_->encode_frame(),
        .authenticated = std::nullopt,
    };
}

Result<SuccessfulAuthentication, HandshakeError> ServerHandshake::on_client_frame(
    std::span<const uint8_t> frame, std::optional<std::vector<uint8_t>>& out_denial_frame) {
    out_denial_frame.reset();
    if (state_ != State::AwaitingClientAuth || !challenge_.has_value()) {
        return Err(HandshakeError{
            HandshakeErrorKind::InvalidState,
            "ServerHandshake is not awaiting ClientAuth",
            {},
            std::nullopt,
            {},
        });
    }

    auto auth_res = ClientAuth::decode_frame(frame);
    if (auth_res.is_err()) {
        state_ = State::Failed;
        return Err(std::move(auth_res).error());
    }

    const ClientAuth& client_auth = auth_res.value();
    auto verified = relay_urls_.has_value() ? relay_urls_->verify(client_auth, *challenge_)
                                            : client_auth.verify(*challenge_, std::nullopt);
    if (verified.is_err()) {
        state_ = State::Failed;
        ServerDeniesAuth denial{"signature invalid"};
        out_denial_frame = denial.encode_frame();
        return Err(HandshakeError{
            HandshakeErrorKind::ServerDeniedAuth,
            "The relay denied authentication (" + denial.reason + ")",
            denial.reason,
            FrameType::ServerDeniesAuth,
            {},
        });
    }

    SuccessfulAuthentication auth{
        client_auth.public_key,
        AuthMechanism::SignedChallenge,
    };
    authenticated_ = auth;
    state_ = State::Authenticated;
    return auth;
}

Result<ServerHandshake::AuthorizeResult, HandshakeError> ServerHandshake::authorize(
    const AccessDecision& decision) {
    if (state_ != State::Authenticated || !authenticated_.has_value()) {
        return Err(HandshakeError{
            HandshakeErrorKind::InvalidState,
            "ServerHandshake::authorize called before authentication succeeded",
            {},
            std::nullopt,
            {},
        });
    }

    const SuccessfulAuthentication auth = *authenticated_;
    if (decision.allow) {
        state_ = State::Completed;
        return AuthorizeResult{
            .allowed = true,
            .outgoing_frame = ServerConfirmsAuth{}.encode_frame(),
            .client_key = auth.client_key,
            .mechanism = auth.mechanism,
            .deny_reason = {},
        };
    }

    state_ = State::Failed;
    const std::string reason = decision.deny_reason.value_or("not authorized");
    return AuthorizeResult{
        .allowed = false,
        .outgoing_frame = ServerDeniesAuth{reason}.encode_frame(),
        .client_key = auth.client_key,
        .mechanism = auth.mechanism,
        .deny_reason = reason,
    };
}

}  // namespace iroh::relay
