#include "iroh/relay/protos/relay.hpp"

#include <algorithm>
#include <limits>

#include "iroh/base/postcard.hpp"

namespace iroh::relay {
namespace {

void put_u16_be(std::vector<uint8_t>& dst, uint16_t v) {
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
    dst.push_back(static_cast<uint8_t>(v & 0xFFU));
}

void put_u32_be(std::vector<uint8_t>& dst, uint32_t v) {
    dst.push_back(static_cast<uint8_t>((v >> 24) & 0xFFU));
    dst.push_back(static_cast<uint8_t>((v >> 16) & 0xFFU));
    dst.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
    dst.push_back(static_cast<uint8_t>(v & 0xFFU));
}

uint16_t get_u16_be(std::span<const uint8_t> src) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) |
                                 static_cast<uint16_t>(src[1]));
}

uint32_t get_u32_be(std::span<const uint8_t> src) noexcept {
    return (static_cast<uint32_t>(src[0]) << 24) | (static_cast<uint32_t>(src[1]) << 16) |
           (static_cast<uint32_t>(src[2]) << 8) | static_cast<uint32_t>(src[3]);
}

uint32_t duration_ms_to_u32(std::chrono::milliseconds d) noexcept {
    const auto count = d.count();
    if (count <= 0) {
        return 0;
    }
    if (count >= static_cast<int64_t>(std::numeric_limits<uint32_t>::max())) {
        return std::numeric_limits<uint32_t>::max();
    }
    return static_cast<uint32_t>(count);
}

}  // namespace

// -----------------------------------------------------------------------------
// Datagrams
// -----------------------------------------------------------------------------

Datagrams Datagrams::take_segments(size_t num_segments) {
    if (!is_batch()) {
        std::vector<uint8_t> taken = std::move(contents);
        contents.clear();
        segment_size.reset();
        return Datagrams(ecn, std::nullopt, std::move(taken));
    }

    const uint16_t seg_u16 = *segment_size;
    const size_t seg = static_cast<size_t>(seg_u16);

    // Overflow-safe min(num_segments * seg, contents.size()).
    size_t split_at = 0;
    if (num_segments == 0) {
        split_at = 0;
    } else if (num_segments > contents.size() / seg) {
        split_at = contents.size();
    } else {
        split_at = num_segments * seg;
    }

    std::vector<uint8_t> taken(contents.begin(),
                               contents.begin() + static_cast<std::ptrdiff_t>(split_at));
    contents.erase(contents.begin(), contents.begin() + static_cast<std::ptrdiff_t>(split_at));

    const bool out_is_batch = (num_segments > 1) && (seg < taken.size());

    // Uphold invariant: single-datagram remainder clears segment_size.
    if (contents.size() <= seg) {
        segment_size.reset();
    }

    return Datagrams(ecn, out_is_batch ? std::optional<uint16_t>(seg_u16) : std::nullopt,
                     std::move(taken));
}

size_t Datagrams::encoded_len() const noexcept {
    return 1 + (is_batch() ? 2 : 0) + contents.size();
}

void Datagrams::write_to(std::vector<uint8_t>& dst) const {
    dst.push_back(static_cast<uint8_t>(ecn));
    if (is_batch()) {
        put_u16_be(dst, *segment_size);
    }
    dst.insert(dst.end(), contents.begin(), contents.end());
}

Result<Datagrams, RelayProtoError> Datagrams::decode(std::span<const uint8_t> bytes,
                                                     bool is_batch) {
    if (is_batch) {
        if (bytes.size() < 3) {
            return Err(RelayProtoError{
                RelayProtoErrorKind::InvalidFrame,
                "Invalid datagram batch frame: fewer than 3 bytes",
                bytes.size(),
                std::nullopt,
            });
        }
    } else {
        if (bytes.size() < 1) {
            return Err(RelayProtoError{
                RelayProtoErrorKind::InvalidFrame,
                "Invalid datagram frame: missing ECN byte",
                bytes.size(),
                std::nullopt,
            });
        }
    }

    const EcnCodepoint ecn = ecn_from_byte(bytes[0]);
    std::optional<uint16_t> seg_size;
    std::span<const uint8_t> payload;
    if (is_batch) {
        const uint16_t ss = get_u16_be(bytes.subspan(1, 2));
        if (ss != 0) {
            seg_size = ss;
        }
        payload = bytes.subspan(3);
    } else {
        payload = bytes.subspan(1);
    }

    return Datagrams(ecn, seg_size, std::vector<uint8_t>(payload.begin(), payload.end()));
}

// -----------------------------------------------------------------------------
// ClientToRelayFrame
// -----------------------------------------------------------------------------

FrameType ClientToRelayFrame::frame_type() const noexcept {
    if (const auto* d = std::get_if<DatagramsMsg>(&body)) {
        return d->datagrams.is_batch() ? FrameType::ClientToRelayDatagramBatch
                                       : FrameType::ClientToRelayDatagram;
    }
    if (std::holds_alternative<PingMsg>(body)) {
        return FrameType::Ping;
    }
    return FrameType::Pong;
}

size_t ClientToRelayFrame::encoded_len() const noexcept {
    const FrameType ft = frame_type();
    size_t payload_len = 0;
    if (const auto* d = std::get_if<DatagramsMsg>(&body)) {
        payload_len = base::EndpointId::kLength + d->datagrams.encoded_len();
    } else {
        payload_len = 8;  // Ping or Pong
    }
    return frame_type_encoded_len(ft) + payload_len;
}

void ClientToRelayFrame::write_to(std::vector<uint8_t>& dst) const {
    frame_type_encode(frame_type(), dst);
    if (const auto* d = std::get_if<DatagramsMsg>(&body)) {
        const auto& pk = d->dst_endpoint_id.as_bytes();
        dst.insert(dst.end(), pk.begin(), pk.end());
        d->datagrams.write_to(dst);
    } else if (const auto* p = std::get_if<PingMsg>(&body)) {
        dst.insert(dst.end(), p->payload.begin(), p->payload.end());
    } else if (const auto* q = std::get_if<PongMsg>(&body)) {
        dst.insert(dst.end(), q->payload.begin(), q->payload.end());
    }
}

std::vector<uint8_t> ClientToRelayFrame::encode() const {
    std::vector<uint8_t> out;
    out.reserve(encoded_len());
    write_to(out);
    return out;
}

Result<ClientToRelayFrame, RelayProtoError> ClientToRelayFrame::decode(
    std::span<const uint8_t> frame, const KeyCache& cache) {
    // Check total frame length (including frame type) to match `ClientToRelayMsg::from_bytes`.
    if (frame.size() > kMaxPacketSize) {
        return Err(RelayProtoError{
            RelayProtoErrorKind::FrameTooLarge,
            "Frame is too large, has " + std::to_string(frame.size()) + " bytes",
            frame.size(),
            std::nullopt,
        });
    }

    std::span<const uint8_t> content = frame;
    auto ft_res = frame_type_decode(content);
    if (ft_res.is_err()) {
        return Err(RelayProtoError{
            RelayProtoErrorKind::FrameTypeError,
            ft_res.error().message,
            frame.size(),
            std::nullopt,
        });
    }
    const FrameType ft = ft_res.value();

    switch (ft) {
        case FrameType::ClientToRelayDatagram:
        case FrameType::ClientToRelayDatagramBatch: {
            if (content.size() < base::EndpointId::kLength) {
                return Err(RelayProtoError{
                    RelayProtoErrorKind::InvalidFrame,
                    "Invalid datagram frame: fewer than 32 bytes for EndpointId",
                    content.size(),
                    ft,
                });
            }
            auto dst = cache.key_from_slice(content.subspan(0, base::EndpointId::kLength));
            if (dst.is_err()) {
                return Err(RelayProtoError{
                    RelayProtoErrorKind::InvalidPublicKey,
                    "Invalid public key: " + dst.error().message,
                    content.size(),
                    ft,
                });
            }
            auto dgrams = Datagrams::decode(content.subspan(base::EndpointId::kLength),
                                            ft == FrameType::ClientToRelayDatagramBatch);
            if (dgrams.is_err()) {
                return Err(std::move(dgrams).error());
            }
            return make_datagrams(dst.value(), std::move(dgrams).value());
        }
        case FrameType::Ping: {
            if (content.size() != 8) {
                return Err(RelayProtoError{
                    RelayProtoErrorKind::InvalidFrame,
                    "Invalid Ping frame length",
                    content.size(),
                    ft,
                });
            }
            std::array<uint8_t, 8> payload{};
            std::copy_n(content.begin(), 8, payload.begin());
            return make_ping(payload);
        }
        case FrameType::Pong: {
            if (content.size() != 8) {
                return Err(RelayProtoError{
                    RelayProtoErrorKind::InvalidFrame,
                    "Invalid Pong frame length",
                    content.size(),
                    ft,
                });
            }
            std::array<uint8_t, 8> payload{};
            std::copy_n(content.begin(), 8, payload.begin());
            return make_pong(payload);
        }
        default:
            return Err(RelayProtoError{
                RelayProtoErrorKind::InvalidFrameType,
                std::string("Invalid client-to-relay frame type: ") +
                    std::string(frame_type_name(ft)),
                content.size(),
                ft,
            });
    }
}

// -----------------------------------------------------------------------------
// RelayToClientFrame
// -----------------------------------------------------------------------------

FrameType RelayToClientFrame::frame_type() const noexcept {
    if (const auto* d = std::get_if<DatagramsMsg>(&body)) {
        return d->datagrams.is_batch() ? FrameType::RelayToClientDatagramBatch
                                       : FrameType::RelayToClientDatagram;
    }
    if (std::holds_alternative<EndpointGoneMsg>(body)) {
        return FrameType::EndpointGone;
    }
    if (std::holds_alternative<PingMsg>(body)) {
        return FrameType::Ping;
    }
    if (std::holds_alternative<PongMsg>(body)) {
        return FrameType::Pong;
    }
    if (std::holds_alternative<HealthMsg>(body)) {
        return FrameType::Health;
    }
    if (std::holds_alternative<RestartingMsg>(body)) {
        return FrameType::Restarting;
    }
    return FrameType::Status;
}

size_t RelayToClientFrame::encoded_len() const noexcept {
    const FrameType ft = frame_type();
    size_t payload_len = 0;
    if (const auto* d = std::get_if<DatagramsMsg>(&body)) {
        payload_len = base::EndpointId::kLength + d->datagrams.encoded_len();
    } else if (std::holds_alternative<EndpointGoneMsg>(body)) {
        payload_len = base::EndpointId::kLength;
    } else if (std::holds_alternative<PingMsg>(body) || std::holds_alternative<PongMsg>(body)) {
        payload_len = 8;
    } else if (const auto* h = std::get_if<HealthMsg>(&body)) {
        payload_len = h->problem.size();
    } else if (std::holds_alternative<RestartingMsg>(body)) {
        payload_len = 8;
    } else if (std::holds_alternative<StatusMsg>(body)) {
        payload_len = 1;
    }
    return frame_type_encoded_len(ft) + payload_len;
}

void RelayToClientFrame::write_to(std::vector<uint8_t>& dst) const {
    frame_type_encode(frame_type(), dst);
    if (const auto* d = std::get_if<DatagramsMsg>(&body)) {
        const auto& pk = d->remote_endpoint_id.as_bytes();
        dst.insert(dst.end(), pk.begin(), pk.end());
        d->datagrams.write_to(dst);
    } else if (const auto* g = std::get_if<EndpointGoneMsg>(&body)) {
        const auto& pk = g->endpoint_id.as_bytes();
        dst.insert(dst.end(), pk.begin(), pk.end());
    } else if (const auto* p = std::get_if<PingMsg>(&body)) {
        dst.insert(dst.end(), p->payload.begin(), p->payload.end());
    } else if (const auto* q = std::get_if<PongMsg>(&body)) {
        dst.insert(dst.end(), q->payload.begin(), q->payload.end());
    } else if (const auto* h = std::get_if<HealthMsg>(&body)) {
        dst.insert(dst.end(), h->problem.begin(), h->problem.end());
    } else if (const auto* r = std::get_if<RestartingMsg>(&body)) {
        put_u32_be(dst, duration_ms_to_u32(r->reconnect_in));
        put_u32_be(dst, duration_ms_to_u32(r->try_for));
    } else if (const auto* s = std::get_if<StatusMsg>(&body)) {
        dst.push_back(s->status.wire_byte());
    }
}

std::vector<uint8_t> RelayToClientFrame::encode() const {
    std::vector<uint8_t> out;
    out.reserve(encoded_len());
    write_to(out);
    return out;
}

Result<RelayToClientFrame, RelayProtoError> RelayToClientFrame::decode(
    std::span<const uint8_t> frame, const KeyCache& cache, ProtocolVersion protocol_version) {
    std::span<const uint8_t> content = frame;
    auto ft_res = frame_type_decode(content);
    if (ft_res.is_err()) {
        return Err(RelayProtoError{
            RelayProtoErrorKind::FrameTypeError,
            ft_res.error().message,
            frame.size(),
            std::nullopt,
        });
    }
    const FrameType ft = ft_res.value();

    // Matches `RelayToClientMsg::from_bytes`: payload length checked against MAX_PACKET_SIZE.
    if (content.size() > kMaxPacketSize) {
        return Err(RelayProtoError{
            RelayProtoErrorKind::FrameTooLarge,
            "Frame is too large, has " + std::to_string(content.size()) + " bytes",
            content.size(),
            ft,
        });
    }

    switch (ft) {
        case FrameType::RelayToClientDatagram:
        case FrameType::RelayToClientDatagramBatch: {
            if (content.size() < base::EndpointId::kLength) {
                return Err(RelayProtoError{
                    RelayProtoErrorKind::InvalidFrame,
                    "Invalid relay datagram frame: fewer than 32 bytes for EndpointId",
                    content.size(),
                    ft,
                });
            }
            auto src = cache.key_from_slice(content.subspan(0, base::EndpointId::kLength));
            if (src.is_err()) {
                return Err(RelayProtoError{
                    RelayProtoErrorKind::InvalidPublicKey,
                    "Invalid public key: " + src.error().message,
                    content.size(),
                    ft,
                });
            }
            auto dgrams = Datagrams::decode(content.subspan(base::EndpointId::kLength),
                                            ft == FrameType::RelayToClientDatagramBatch);
            if (dgrams.is_err()) {
                return Err(std::move(dgrams).error());
            }
            return make_datagrams(src.value(), std::move(dgrams).value());
        }
        case FrameType::EndpointGone: {
            if (content.size() != base::EndpointId::kLength) {
                return Err(RelayProtoError{
                    RelayProtoErrorKind::InvalidFrame,
                    "Invalid EndpointGone frame length",
                    content.size(),
                    ft,
                });
            }
            auto peer = cache.key_from_slice(content);
            if (peer.is_err()) {
                return Err(RelayProtoError{
                    RelayProtoErrorKind::InvalidPublicKey,
                    "Invalid public key in EndpointGone: " + peer.error().message,
                    content.size(),
                    ft,
                });
            }
            return make_endpoint_gone(peer.value());
        }
        case FrameType::Ping: {
            if (content.size() != 8) {
                return Err(RelayProtoError{
                    RelayProtoErrorKind::InvalidFrame,
                    "Invalid Ping frame length",
                    content.size(),
                    ft,
                });
            }
            std::array<uint8_t, 8> payload{};
            std::copy_n(content.begin(), 8, payload.begin());
            return make_ping(payload);
        }
        case FrameType::Pong: {
            if (content.size() != 8) {
                return Err(RelayProtoError{
                    RelayProtoErrorKind::InvalidFrame,
                    "Invalid Pong frame length",
                    content.size(),
                    ft,
                });
            }
            std::array<uint8_t, 8> payload{};
            std::copy_n(content.begin(), 8, payload.begin());
            return make_pong(payload);
        }
        case FrameType::Health: {
            if (protocol_version != ProtocolVersion::V1) {
                return Err(RelayProtoError{
                    RelayProtoErrorKind::FrameNotAllowedInVersion,
                    "Received a Health frame in protocol version >= V2",
                    content.size(),
                    ft,
                });
            }
            if (!base::is_valid_utf8(content)) {
                return Err(RelayProtoError{
                    RelayProtoErrorKind::InvalidProtocolMessageEncoding,
                    "Invalid UTF-8 in Health frame",
                    content.size(),
                    ft,
                });
            }
            return make_health(
                std::string(reinterpret_cast<const char*>(content.data()), content.size()));
        }
        case FrameType::Restarting: {
            if (content.size() != 8) {
                return Err(RelayProtoError{
                    RelayProtoErrorKind::InvalidFrame,
                    "Invalid Restarting frame length",
                    content.size(),
                    ft,
                });
            }
            const uint32_t reconnect_ms = get_u32_be(content.subspan(0, 4));
            const uint32_t try_for_ms = get_u32_be(content.subspan(4, 4));
            return make_restarting(std::chrono::milliseconds(reconnect_ms),
                                   std::chrono::milliseconds(try_for_ms));
        }
        case FrameType::Status: {
            if (protocol_version < ProtocolVersion::V2) {
                return Err(RelayProtoError{
                    RelayProtoErrorKind::FrameNotAllowedInVersion,
                    "Received a Status frame in protocol version V1",
                    content.size(),
                    ft,
                });
            }
            if (content.size() != 1) {
                return Err(RelayProtoError{
                    RelayProtoErrorKind::InvalidFrame,
                    "Invalid Status frame length (expected 1 byte)",
                    content.size(),
                    ft,
                });
            }
            return make_status(StatusCode::from_byte(content[0]));
        }
        default:
            return Err(RelayProtoError{
                RelayProtoErrorKind::InvalidFrameType,
                std::string("Invalid relay-to-client frame type: ") +
                    std::string(frame_type_name(ft)),
                content.size(),
                ft,
            });
    }
}

}  // namespace iroh::relay
