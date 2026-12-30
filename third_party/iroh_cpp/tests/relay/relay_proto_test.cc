#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/encoding.hpp"
#include "iroh/base/key.hpp"
#include "iroh/relay/http.hpp"
#include "iroh/relay/key_cache.hpp"
#include "iroh/relay/protos/common.hpp"
#include "iroh/relay/protos/relay.hpp"

namespace iroh::relay {
namespace {

using base::EndpointId;
using base::SecretKey;

std::vector<uint8_t> decode_hex_whitespace(std::string_view hex_with_ws) {
    std::string stripped;
    stripped.reserve(hex_with_ws.size());
    for (char c : hex_with_ws) {
        if (c != ' ' && c != '\n' && c != '\r' && c != '\t') {
            stripped.push_back(c);
        }
    }
    auto decoded = base::hex_decode_lower(stripped);
    EXPECT_TRUE(decoded.is_ok()) << "Invalid test hex: " << stripped;
    return decoded.value();
}

void expect_bytes_match_hex(const std::vector<uint8_t>& actual, std::string_view expected_hex) {
    const auto expected = decode_hex_whitespace(expected_hex);
    EXPECT_EQ(base::hex_encode_lower(actual), base::hex_encode_lower(expected));
}

SecretKey make_key_filled(uint8_t fill) {
    std::array<uint8_t, 32> seed{};
    seed.fill(fill);
    return SecretKey::from_bytes(seed);
}

// -----------------------------------------------------------------------------
// Exact wire snapshot tests from iroh-relay/src/protos/relay.rs
// -----------------------------------------------------------------------------

TEST(RelayProtoTest, RelayClientFramesSnapshot) {
    const SecretKey client_key = make_key_filled(42);
    const EndpointId pk = client_key.public_key();
    const std::string hello = "Hello World!";
    const std::vector<uint8_t> hello_bytes(hello.begin(), hello.end());

    // Health
    expect_bytes_match_hex(
        RelayToClientFrame::make_health("Hello? Yes this is dog.").encode(),
        "0b 48 65 6c 6c 6f 3f 20 59 65 73 20 74 68 69 73 "
        "20 69 73 20 64 6f 67 2e");

    // EndpointGone
    expect_bytes_match_hex(
        RelayToClientFrame::make_endpoint_gone(pk).encode(),
        "08 19 7f 6b 23 e1 6c 85 32 c6 ab c8 38 fa cd 5e "
        "a7 89 be 0c 76 b2 92 03 34 03 9b fa 8b 3d 36 8d "
        "61");

    // Ping
    std::array<uint8_t, 8> payload{};
    payload.fill(42);
    expect_bytes_match_hex(RelayToClientFrame::make_ping(payload).encode(),
                           "09 2a 2a 2a 2a 2a 2a 2a 2a");

    // Pong
    expect_bytes_match_hex(RelayToClientFrame::make_pong(payload).encode(),
                           "0a 2a 2a 2a 2a 2a 2a 2a 2a");

    // RelayToClientDatagramBatch (CE, seg=6, "Hello World!")
    expect_bytes_match_hex(
        RelayToClientFrame::make_datagrams(pk, Datagrams(EcnCodepoint::Ce, 6, hello_bytes))
            .encode(),
        "07 "
        "19 7f 6b 23 e1 6c 85 32 c6 ab c8 38 fa cd 5e a7 "
        "89 be 0c 76 b2 92 03 34 03 9b fa 8b 3d 36 8d 61 "
        "03 "
        "00 06 "
        "48 65 6c 6c 6f 20 57 6f 72 6c 64 21");

    // RelayToClientDatagram (CE, None, "Hello World!")
    expect_bytes_match_hex(
        RelayToClientFrame::make_datagrams(pk, Datagrams(EcnCodepoint::Ce, std::nullopt, hello_bytes))
            .encode(),
        "06 "
        "19 7f 6b 23 e1 6c 85 32 c6 ab c8 38 fa cd 5e a7 "
        "89 be 0c 76 b2 92 03 34 03 9b fa 8b 3d 36 8d 61 "
        "03 "
        "48 65 6c 6c 6f 20 57 6f 72 6c 64 21");

    // Restarting(10ms, 20ms)
    expect_bytes_match_hex(
        RelayToClientFrame::make_restarting(std::chrono::milliseconds(10),
                                            std::chrono::milliseconds(20))
            .encode(),
        "0c 00 00 00 0a 00 00 00 14");

    // Status(SameEndpointIdConnected)
    expect_bytes_match_hex(
        RelayToClientFrame::make_status(StatusCode::same_endpoint_id_connected()).encode(),
        "0d 01");

    // Status(RateLimited)
    expect_bytes_match_hex(
        RelayToClientFrame::make_status(StatusCode::rate_limited()).encode(),
        "0d 02");
}

TEST(RelayProtoTest, ClientRelayFramesSnapshot) {
    const SecretKey client_key = make_key_filled(42);
    const EndpointId pk = client_key.public_key();
    const std::string hello = "Hello World!";
    const std::vector<uint8_t> hello_bytes(hello.begin(), hello.end());

    std::array<uint8_t, 8> payload{};
    payload.fill(42);

    expect_bytes_match_hex(ClientToRelayFrame::make_ping(payload).encode(),
                           "09 2a 2a 2a 2a 2a 2a 2a 2a");
    expect_bytes_match_hex(ClientToRelayFrame::make_pong(payload).encode(),
                           "0a 2a 2a 2a 2a 2a 2a 2a 2a");

    expect_bytes_match_hex(
        ClientToRelayFrame::make_datagrams(pk, Datagrams(EcnCodepoint::Ce, 6, hello_bytes))
            .encode(),
        "05 "
        "19 7f 6b 23 e1 6c 85 32 c6 ab c8 38 fa cd 5e a7 "
        "89 be 0c 76 b2 92 03 34 03 9b fa 8b 3d 36 8d 61 "
        "03 "
        "00 06 "
        "48 65 6c 6c 6f 20 57 6f 72 6c 64 21");

    expect_bytes_match_hex(
        ClientToRelayFrame::make_datagrams(pk, Datagrams(EcnCodepoint::Ce, std::nullopt, hello_bytes))
            .encode(),
        "04 "
        "19 7f 6b 23 e1 6c 85 32 c6 ab c8 38 fa cd 5e a7 "
        "89 be 0c 76 b2 92 03 34 03 9b fa 8b 3d 36 8d 61 "
        "03 "
        "48 65 6c 6c 6f 20 57 6f 72 6c 64 21");
}

TEST(RelayProtoTest, RegressionClientToRelayUndersizedDatagramRejected) {
    const KeyCache cache = KeyCache::disabled();
    for (FrameType ft : {FrameType::ClientToRelayDatagram, FrameType::ClientToRelayDatagramBatch}) {
        std::vector<uint8_t> encoded;
        frame_type_encode(ft, encoded);
        auto res = ClientToRelayFrame::decode(encoded, cache);
        ASSERT_TRUE(res.is_err());
        EXPECT_EQ(res.error().kind, RelayProtoErrorKind::InvalidFrame);
    }
}

TEST(RelayProtoTest, ClientToRelayFrameSizeLimit) {
    const KeyCache cache = KeyCache::disabled();
    const EndpointId dst = make_key_filled(1).public_key();

    for (FrameType ft : {FrameType::ClientToRelayDatagram, FrameType::ClientToRelayDatagramBatch}) {
        auto frame_of_len = [&](size_t len) {
            std::vector<uint8_t> buf;
            buf.reserve(len);
            frame_type_encode(ft, buf);
            buf.insert(buf.end(), dst.as_bytes().begin(), dst.as_bytes().end());
            buf.push_back(0);  // ECN
            if (ft == FrameType::ClientToRelayDatagramBatch) {
                buf.push_back(static_cast<uint8_t>((1200 >> 8) & 0xFFU));
                buf.push_back(static_cast<uint8_t>(1200 & 0xFFU));
            }
            buf.resize(len, 0);
            return buf;
        };

        auto ok_res = ClientToRelayFrame::decode(frame_of_len(kMaxPacketSize), cache);
        ASSERT_TRUE(ok_res.is_ok()) << ok_res.error().message;
        EXPECT_EQ(ok_res.value().encoded_len(), kMaxPacketSize);

        auto err_res = ClientToRelayFrame::decode(frame_of_len(kMaxPacketSize + 1), cache);
        ASSERT_TRUE(err_res.is_err());
        EXPECT_EQ(err_res.error().kind, RelayProtoErrorKind::FrameTooLarge);
    }
}

TEST(RelayProtoTest, V1HealthRejectedInV2AndV3) {
    const KeyCache cache = KeyCache::disabled();
    const auto encoded = RelayToClientFrame::make_health("test").encode();

    auto v1 = RelayToClientFrame::decode(encoded, cache, ProtocolVersion::V1);
    ASSERT_TRUE(v1.is_ok());

    auto v2 = RelayToClientFrame::decode(encoded, cache, ProtocolVersion::V2);
    ASSERT_TRUE(v2.is_err());
    EXPECT_EQ(v2.error().kind, RelayProtoErrorKind::FrameNotAllowedInVersion);

    auto v3 = RelayToClientFrame::decode(encoded, cache, ProtocolVersion::V3);
    ASSERT_TRUE(v3.is_err());
    EXPECT_EQ(v3.error().kind, RelayProtoErrorKind::FrameNotAllowedInVersion);
}

TEST(RelayProtoTest, StatusRejectedInV1) {
    const KeyCache cache = KeyCache::disabled();
    const auto encoded =
        RelayToClientFrame::make_status(StatusCode::same_endpoint_id_connected()).encode();

    auto v1 = RelayToClientFrame::decode(encoded, cache, ProtocolVersion::V1);
    ASSERT_TRUE(v1.is_err());
    EXPECT_EQ(v1.error().kind, RelayProtoErrorKind::FrameNotAllowedInVersion);

    auto v2 = RelayToClientFrame::decode(encoded, cache, ProtocolVersion::V2);
    ASSERT_TRUE(v2.is_ok());
    EXPECT_EQ(v2.value(),
              RelayToClientFrame::make_status(StatusCode::same_endpoint_id_connected()));

    // Unknown status code preserved in V2/V3.
    const auto unknown_encoded =
        RelayToClientFrame::make_status(StatusCode::unknown(42)).encode();
    auto v3 = RelayToClientFrame::decode(unknown_encoded, cache, ProtocolVersion::V3);
    ASSERT_TRUE(v3.is_ok());
    EXPECT_EQ(v3.value(), RelayToClientFrame::make_status(StatusCode::unknown(42)));

    // Invalid UTF-8 in V1 Health frame rejected with InvalidProtocolMessageEncoding.
    const std::vector<uint8_t> bad_utf8_health = {0x0b, 0xff, 0xfe, 0x80};
    auto bad_utf8 = RelayToClientFrame::decode(bad_utf8_health, cache, ProtocolVersion::V1);
    ASSERT_TRUE(bad_utf8.is_err());
    EXPECT_EQ(bad_utf8.error().kind, RelayProtoErrorKind::InvalidProtocolMessageEncoding);

    // KeyCache integration: repeated decode of same EndpointId hits cache.
    KeyCache lru(16);
    const EndpointId pk = make_key_filled(77).public_key();
    const auto gone_bytes = RelayToClientFrame::make_endpoint_gone(pk).encode();
    ASSERT_TRUE(RelayToClientFrame::decode(gone_bytes, lru, ProtocolVersion::V2).is_ok());
    ASSERT_TRUE(RelayToClientFrame::decode(gone_bytes, lru, ProtocolVersion::V2).is_ok());
    EXPECT_EQ(lru.misses(), 1U);
    EXPECT_EQ(lru.hits(), 1U);
}

TEST(RelayProtoTest, DatagramsTakeSegments) {
    // Batch of 3 segments of size 4 (12 bytes total).
    Datagrams batch(EcnCodepoint::Ect0, 4,
                    {'a', 'a', 'a', 'a', 'b', 'b', 'b', 'b', 'c', 'c', 'c', 'c'});

    // Take 2 segments -> returns 2-segment batch (segment_size=4), leaves 1 segment (segment_size=nullopt).
    Datagrams first = batch.take_segments(2);
    EXPECT_EQ(first.ecn, EcnCodepoint::Ect0);
    EXPECT_EQ(first.segment_size, std::optional<uint16_t>(4));
    EXPECT_EQ(first.contents.size(), 8U);

    EXPECT_EQ(batch.segment_size, std::nullopt);
    EXPECT_EQ(batch.contents.size(), 4U);

    // Take from single datagram -> empties remainder, segment_size=nullopt.
    Datagrams rest = batch.take_segments(10);
    EXPECT_EQ(rest.segment_size, std::nullopt);
    EXPECT_EQ(rest.contents, (std::vector<uint8_t>{'c', 'c', 'c', 'c'}));
    EXPECT_TRUE(batch.contents.empty());

    // Take 1 segment from 3-segment batch -> returned has segment_size=nullopt, remainder keeps segment_size=4.
    Datagrams batch2(EcnCodepoint::Ce, 4,
                     {'1', '1', '1', '1', '2', '2', '2', '2', '3', '3', '3', '3'});
    Datagrams one = batch2.take_segments(1);
    EXPECT_EQ(one.segment_size, std::nullopt);
    EXPECT_EQ(one.contents, (std::vector<uint8_t>{'1', '1', '1', '1'}));
    EXPECT_EQ(batch2.segment_size, std::optional<uint16_t>(4));
    EXPECT_EQ(batch2.contents.size(), 8U);

    // Decode batch with wire segment_size == 0 -> decoded as nullopt.
    std::vector<uint8_t> raw_zero_seg = {0x02, 0x00, 0x00, 'x', 'y'};
    auto dec = Datagrams::decode(raw_zero_seg, /*is_batch=*/true);
    ASSERT_TRUE(dec.is_ok());
    EXPECT_EQ(dec.value().ecn, EcnCodepoint::Ect0);
    EXPECT_EQ(dec.value().segment_size, std::nullopt);
    EXPECT_EQ(dec.value().contents, (std::vector<uint8_t>{'x', 'y'}));
}

// -----------------------------------------------------------------------------
// Seeded deterministic property & fuzz tests (matching relay.rs proptests)
// -----------------------------------------------------------------------------

namespace {

EndpointId random_key(std::mt19937_64& rng) {
    std::array<uint8_t, 32> seed{};
    for (size_t i = 0; i < 32; i += 8) {
        uint64_t v = rng();
        for (size_t j = 0; j < 8; ++j) {
            seed[i + j] = static_cast<uint8_t>((v >> (j * 8)) & 0xFFU);
        }
    }
    return SecretKey::from_bytes(seed).public_key();
}

EcnCodepoint random_ecn(std::mt19937_64& rng) {
    switch (rng() % 4) {
        case 1:
            return EcnCodepoint::Ce;
        case 2:
            return EcnCodepoint::Ect0;
        case 3:
            return EcnCodepoint::Ect1;
        default:
            return EcnCodepoint::None;
    }
}

Datagrams random_datagrams(std::mt19937_64& rng) {
    // Max payload size leaving room for tag(1) + EndpointId(32) + ECN(1) + segment_size(2).
    constexpr size_t kMaxPayload = kMaxPacketSize - 36;
    const size_t len = static_cast<size_t>(rng() % (kMaxPayload + 1));
    std::vector<uint8_t> data(len);
    for (size_t i = 0; i < len; ++i) {
        data[i] = static_cast<uint8_t>(rng() & 0xFFU);
    }
    std::optional<uint16_t> seg;
    if ((rng() & 1U) != 0 && len > 0) {
        const size_t raw_ss = (kMaxPayload / 20) + static_cast<size_t>(rng() % (kMaxPayload - (kMaxPayload / 20)));
        const uint16_t clamped = static_cast<uint16_t>(std::min(len, raw_ss));
        if (clamped != 0) {
            seg = clamped;
        }
    }
    return Datagrams(random_ecn(rng), seg, std::move(data));
}

std::array<uint8_t, 8> random_8b(std::mt19937_64& rng) {
    std::array<uint8_t, 8> out{};
    uint64_t v = rng();
    for (size_t i = 0; i < 8; ++i) {
        out[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFU);
    }
    return out;
}

RelayToClientFrame random_relay_client_frame(std::mt19937_64& rng) {
    switch (rng() % 7) {
        case 0:
            return RelayToClientFrame::make_datagrams(random_key(rng), random_datagrams(rng));
        case 1:
            return RelayToClientFrame::make_endpoint_gone(random_key(rng));
        case 2:
            return RelayToClientFrame::make_ping(random_8b(rng));
        case 3:
            return RelayToClientFrame::make_pong(random_8b(rng));
        case 4: {
            const size_t len = static_cast<size_t>(rng() % 2048);
            std::string s(len, '\0');
            for (size_t i = 0; i < len; ++i) {
                s[i] = static_cast<char>(0x20 + (rng() % 95));  // valid ASCII/UTF-8
            }
            return RelayToClientFrame::make_health(std::move(s));
        }
        case 5: {
            const uint32_t r = static_cast<uint32_t>(rng());
            const uint32_t t = static_cast<uint32_t>(rng());
            return RelayToClientFrame::make_restarting(std::chrono::milliseconds(r),
                                                       std::chrono::milliseconds(t));
        }
        default: {
            const uint8_t kind = static_cast<uint8_t>(rng() % 4);
            StatusCode st = StatusCode::healthy();
            if (kind == 1) st = StatusCode::same_endpoint_id_connected();
            if (kind == 2) st = StatusCode::rate_limited();
            if (kind == 3) st = StatusCode::unknown(static_cast<uint8_t>(3 + (rng() % 250)));
            return RelayToClientFrame::make_status(st);
        }
    }
}

ClientToRelayFrame random_client_relay_frame(std::mt19937_64& rng) {
    switch (rng() % 3) {
        case 0:
            return ClientToRelayFrame::make_datagrams(random_key(rng), random_datagrams(rng));
        case 1:
            return ClientToRelayFrame::make_ping(random_8b(rng));
        default:
            return ClientToRelayFrame::make_pong(random_8b(rng));
    }
}

ProtocolVersion allowed_version_for(const RelayToClientFrame& frame) {
    if (std::holds_alternative<RelayToClientFrame::HealthMsg>(frame.body)) {
        return ProtocolVersion::V1;
    }
    return ProtocolVersion::V2;
}

std::vector<uint8_t> perturb_bytes(std::mt19937_64& rng, std::vector<uint8_t> valid) {
    switch (rng() % 3) {
        case 0: {
            // Arbitrary bytes up to 100,000 bytes.
            const size_t len = static_cast<size_t>(rng() % 100000);
            std::vector<uint8_t> buf(len);
            for (size_t i = 0; i < len; ++i) {
                buf[i] = static_cast<uint8_t>(rng() & 0xFFU);
            }
            return buf;
        }
        case 1: {
            // Bit flips on valid encoding.
            if (!valid.empty()) {
                const size_t flips = static_cast<size_t>(rng() % 20);
                const uint8_t mask = static_cast<uint8_t>(rng() & 0xFFU);
                for (size_t i = 0; i < flips; ++i) {
                    const size_t pos = static_cast<size_t>(rng() % valid.size());
                    valid[pos] ^= mask;
                }
            }
            return valid;
        }
        default: {
            // Random truncations/slices.
            const size_t cuts = static_cast<size_t>(rng() % 10);
            for (size_t i = 0; i < cuts && !valid.empty(); ++i) {
                size_t a = static_cast<size_t>(rng() % (valid.size() + 1));
                size_t b = static_cast<size_t>(rng() % (valid.size() + 1));
                if (a > b) std::swap(a, b);
                valid.erase(valid.begin() + static_cast<std::ptrdiff_t>(a),
                            valid.begin() + static_cast<std::ptrdiff_t>(b));
            }
            return valid;
        }
    }
}

}  // namespace

TEST(RelayProtoPropTest, RelayClientFrameRoundtrip) {
    std::mt19937_64 rng(0x12345678ULL);
    KeyCache cache(128);
    for (int i = 0; i < 200; ++i) {
        const auto frame = random_relay_client_frame(rng);
        const ProtocolVersion ver = allowed_version_for(frame);
        const auto encoded = frame.encode();
        auto decoded = RelayToClientFrame::decode(encoded, cache, ver);
        ASSERT_TRUE(decoded.is_ok()) << "iter " << i << ": " << decoded.error().message;
        EXPECT_EQ(decoded.value(), frame) << "iter " << i;
    }
}

TEST(RelayProtoPropTest, ClientRelayFrameRoundtrip) {
    std::mt19937_64 rng(0x87654321ULL);
    KeyCache cache(128);
    for (int i = 0; i < 200; ++i) {
        const auto frame = random_client_relay_frame(rng);
        const auto encoded = frame.encode();
        auto decoded = ClientToRelayFrame::decode(encoded, cache);
        ASSERT_TRUE(decoded.is_ok()) << "iter " << i << ": " << decoded.error().message;
        EXPECT_EQ(decoded.value(), frame) << "iter " << i;
    }
}

TEST(RelayProtoPropTest, RelayClientFrameEncodedLen) {
    std::mt19937_64 rng(0xABCDEF01ULL);
    for (int i = 0; i < 200; ++i) {
        const auto frame = random_relay_client_frame(rng);
        EXPECT_EQ(frame.encoded_len(), frame.encode().size()) << "iter " << i;
    }
}

TEST(RelayProtoPropTest, ClientRelayFrameEncodedLen) {
    std::mt19937_64 rng(0x10FEDCBAULL);
    for (int i = 0; i < 200; ++i) {
        const auto frame = random_client_relay_frame(rng);
        EXPECT_EQ(frame.encoded_len(), frame.encode().size()) << "iter " << i;
    }
}

TEST(RelayProtoPropTest, DatagramsEncodedLen) {
    std::mt19937_64 rng(0xCAFEBABEULL);
    for (int i = 0; i < 200; ++i) {
        const auto d = random_datagrams(rng);
        std::vector<uint8_t> out;
        d.write_to(out);
        EXPECT_EQ(d.encoded_len(), out.size()) << "iter " << i;
    }
}

TEST(RelayProtoPropTest, ClientRelayFrameDecodeNoPanic) {
    std::mt19937_64 rng(0xDEADBEEFULL);
    const KeyCache cache = KeyCache::disabled();
    for (int i = 0; i < 300; ++i) {
        auto bytes = perturb_bytes(rng, random_client_relay_frame(rng).encode());
        auto res = ClientToRelayFrame::decode(bytes, cache);
        (void)res;  // Assert no crash, UB, or OOM.
    }
}

TEST(RelayProtoPropTest, RelayClientFrameDecodeNoPanic) {
    std::mt19937_64 rng(0xFEEDFACEULL);
    const KeyCache cache = KeyCache::disabled();
    for (int i = 0; i < 300; ++i) {
        auto bytes = perturb_bytes(rng, random_relay_client_frame(rng).encode());
        const ProtocolVersion ver = kAllProtocolVersions[static_cast<size_t>(rng() % 3)];
        auto res = RelayToClientFrame::decode(bytes, cache, ver);
        (void)res;  // Assert no crash, UB, or OOM.
    }
}

TEST(RelayProtoTest, StatusFrameRejectsTrailingBytes) {
    const KeyCache cache = KeyCache::disabled();
    std::vector<uint8_t> trailing{static_cast<uint8_t>(FrameType::Status), 0x00, 0x01};
    auto res = RelayToClientFrame::decode(trailing, cache, ProtocolVersion::V2);
    ASSERT_TRUE(res.is_err());
    EXPECT_EQ(res.error().kind, RelayProtoErrorKind::InvalidFrame);

    std::vector<uint8_t> empty{static_cast<uint8_t>(FrameType::Status)};
    auto res_empty = RelayToClientFrame::decode(empty, cache, ProtocolVersion::V2);
    ASSERT_TRUE(res_empty.is_err());
    EXPECT_EQ(res_empty.error().kind, RelayProtoErrorKind::InvalidFrame);

    std::vector<uint8_t> valid{static_cast<uint8_t>(FrameType::Status), 0x00};
    EXPECT_TRUE(RelayToClientFrame::decode(valid, cache, ProtocolVersion::V2).is_ok());
}

}  // namespace
}  // namespace iroh::relay
