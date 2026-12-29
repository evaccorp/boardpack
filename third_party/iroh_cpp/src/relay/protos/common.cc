#include "iroh/relay/protos/common.hpp"

#include "iroh/base/varint.hpp"

namespace iroh::relay {

void frame_type_encode(FrameType type, std::vector<uint8_t>& out) {
    const auto res = base::quic_varint_encode(static_cast<uint64_t>(type), out);
    (void)res;  // FrameType values (0..13) are always well within kQuicVarIntMax.
}

Result<FrameType, FrameTypeError> frame_type_decode(std::span<const uint8_t>& buf) {
    auto tag_res = base::quic_varint_decode(buf);
    if (tag_res.is_err()) {
        return Err(FrameTypeError{
            FrameTypeErrorKind::UnexpectedEnd,
            0,
            "not enough bytes to parse frame type",
        });
    }
    const uint64_t tag = tag_res.value();
    if (tag > static_cast<uint64_t>(FrameType::Status)) {
        return Err(FrameTypeError{
            FrameTypeErrorKind::UnknownFrameType,
            tag,
            "frame type unknown: " + std::to_string(tag),
        });
    }
    return static_cast<FrameType>(static_cast<uint32_t>(tag));
}

std::string_view frame_type_name(FrameType type) noexcept {
    switch (type) {
        case FrameType::ServerChallenge:
            return "ServerChallenge";
        case FrameType::ClientAuth:
            return "ClientAuth";
        case FrameType::ServerConfirmsAuth:
            return "ServerConfirmsAuth";
        case FrameType::ServerDeniesAuth:
            return "ServerDeniesAuth";
        case FrameType::ClientToRelayDatagram:
            return "ClientToRelayDatagram";
        case FrameType::ClientToRelayDatagramBatch:
            return "ClientToRelayDatagramBatch";
        case FrameType::RelayToClientDatagram:
            return "RelayToClientDatagram";
        case FrameType::RelayToClientDatagramBatch:
            return "RelayToClientDatagramBatch";
        case FrameType::EndpointGone:
            return "EndpointGone";
        case FrameType::Ping:
            return "Ping";
        case FrameType::Pong:
            return "Pong";
        case FrameType::Health:
            return "Health";
        case FrameType::Restarting:
            return "Restarting";
        case FrameType::Status:
            return "Status";
    }
    return "Unknown";
}

std::ostream& operator<<(std::ostream& os, FrameType type) {
    return os << frame_type_name(type);
}

std::string StatusCode::to_string() const {
    switch (kind_) {
        case Kind::Healthy:
            return "The connection is healthy and has recovered from previous problems";
        case Kind::SameEndpointIdConnected:
            return "Another endpoint connected with the same endpoint id. No more messages will be received.";
        case Kind::RateLimited:
            return "The relay is rate-limiting this endpoint; outbound relay traffic is being throttled.";
        case Kind::Unknown:
            return "Unsupported health message (" + std::to_string(raw_) + ")";
    }
    return "Unsupported health message";
}

std::ostream& operator<<(std::ostream& os, const StatusCode& status) {
    return os << status.to_string();
}

}  // namespace iroh::relay
