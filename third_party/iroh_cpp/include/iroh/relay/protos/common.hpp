#pragma once

#include <cstddef>
#include <cstdint>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "iroh/base/result.hpp"

namespace iroh::relay {

/// Maximum size of a relay packet / frame payload (64 KiB, matching `iroh_relay::MAX_PACKET_SIZE`).
inline constexpr size_t kMaxPacketSize = 64 * 1024;

/// Maximum WebSocket binary frame size (1 MiB, matching `iroh_relay::protos::relay::MAX_FRAME_SIZE`).
inline constexpr size_t kMaxWsFrameSize = 1024 * 1024;

/// Default server per-client packet send queue depth.
inline constexpr size_t kPerClientSendQueueDepth = 512;

/// Frame type tags encoded as RFC 9000 QUIC VarInts at the start of every WS binary frame.
enum class FrameType : uint32_t {
    ServerChallenge = 0x00,
    ClientAuth = 0x01,
    ServerConfirmsAuth = 0x02,
    ServerDeniesAuth = 0x03,
    ClientToRelayDatagram = 0x04,
    ClientToRelayDatagramBatch = 0x05,
    RelayToClientDatagram = 0x06,
    RelayToClientDatagramBatch = 0x07,
    EndpointGone = 0x08,
    Ping = 0x09,
    Pong = 0x0a,
    Health = 0x0b,
    Restarting = 0x0c,
    Status = 0x0d,
};

enum class FrameTypeErrorKind {
    UnexpectedEnd,
    UnknownFrameType,
};

struct FrameTypeError {
    FrameTypeErrorKind kind;
    uint64_t tag = 0;
    std::string message;

    bool operator==(const FrameTypeError& other) const = default;
};

/// Returns the encoded byte length of `type` as a QUIC VarInt.
[[nodiscard]] constexpr size_t frame_type_encoded_len(FrameType type) noexcept {
    const uint32_t x = static_cast<uint32_t>(type);
    if (x < (uint32_t{1} << 6)) {
        return 1;
    }
    if (x < (uint32_t{1} << 14)) {
        return 2;
    }
    return 4;
}

/// Appends `type` as a QUIC VarInt to `out`.
void frame_type_encode(FrameType type, std::vector<uint8_t>& out);

/// Decodes a QUIC VarInt `FrameType` from the front of `buf`, advancing `buf`.
[[nodiscard]] Result<FrameType, FrameTypeError> frame_type_decode(std::span<const uint8_t>& buf);

/// Returns a human-readable debug name for `FrameType`.
[[nodiscard]] std::string_view frame_type_name(FrameType type) noexcept;

std::ostream& operator<<(std::ostream& os, FrameType type);

/// Explicit Congestion Notification codepoint on the wire (RFC 3168 / `noq_proto::EcnCodepoint`).
enum class EcnCodepoint : uint8_t {
    None = 0,
    Ect1 = 1,
    Ect0 = 2,
    Ce = 3,
};

/// Decodes an ECN wire byte (`0=None, 1=Ect1, 2=Ect0, 3=Ce`; any other value -> `None`).
[[nodiscard]] constexpr EcnCodepoint ecn_from_byte(uint8_t b) noexcept {
    switch (b) {
        case 1:
            return EcnCodepoint::Ect1;
        case 2:
            return EcnCodepoint::Ect0;
        case 3:
            return EcnCodepoint::Ce;
        default:
            return EcnCodepoint::None;
    }
}

/// Connection health status carried in `FrameType::Status` (`>= V2`).
class StatusCode {
public:
    enum class Kind : uint8_t {
        Healthy = 0,
        SameEndpointIdConnected = 1,
        RateLimited = 2,
        Unknown = 255,
    };

    constexpr StatusCode() noexcept : kind_(Kind::Healthy), raw_(0) {}

    [[nodiscard]] static constexpr StatusCode healthy() noexcept {
        return StatusCode(Kind::Healthy, 0);
    }
    [[nodiscard]] static constexpr StatusCode same_endpoint_id_connected() noexcept {
        return StatusCode(Kind::SameEndpointIdConnected, 1);
    }
    [[nodiscard]] static constexpr StatusCode rate_limited() noexcept {
        return StatusCode(Kind::RateLimited, 2);
    }
    [[nodiscard]] static constexpr StatusCode unknown(uint8_t code) noexcept {
        return StatusCode(Kind::Unknown, code);
    }

    /// Decodes a wire discriminant byte (`0=Healthy, 1=SameEndpointIdConnected, 2=RateLimited, else Unknown(n)`).
    [[nodiscard]] static constexpr StatusCode from_byte(uint8_t byte) noexcept {
        switch (byte) {
            case 0:
                return healthy();
            case 1:
                return same_endpoint_id_connected();
            case 2:
                return rate_limited();
            default:
                return unknown(byte);
        }
    }

    [[nodiscard]] constexpr Kind kind() const noexcept { return kind_; }
    [[nodiscard]] constexpr uint8_t wire_byte() const noexcept { return raw_; }

    [[nodiscard]] constexpr bool is_healthy() const noexcept { return kind_ == Kind::Healthy; }
    [[nodiscard]] constexpr bool is_same_endpoint_id_connected() const noexcept {
        return kind_ == Kind::SameEndpointIdConnected;
    }
    [[nodiscard]] constexpr bool is_rate_limited() const noexcept {
        return kind_ == Kind::RateLimited;
    }
    [[nodiscard]] constexpr bool is_unknown() const noexcept { return kind_ == Kind::Unknown; }

    [[nodiscard]] std::string to_string() const;

    constexpr bool operator==(const StatusCode& other) const noexcept {
        return kind_ == other.kind_ && raw_ == other.raw_;
    }

private:
    constexpr StatusCode(Kind kind, uint8_t raw) noexcept : kind_(kind), raw_(raw) {}

    Kind kind_;
    uint8_t raw_;
};

std::ostream& operator<<(std::ostream& os, const StatusCode& status);

namespace protos {
using ::iroh::relay::EcnCodepoint;
using ::iroh::relay::FrameType;
using ::iroh::relay::FrameTypeError;
using ::iroh::relay::FrameTypeErrorKind;
using ::iroh::relay::StatusCode;
using ::iroh::relay::ecn_from_byte;
using ::iroh::relay::frame_type_decode;
using ::iroh::relay::frame_type_encode;
using ::iroh::relay::frame_type_encoded_len;
using ::iroh::relay::frame_type_name;
using ::iroh::relay::kMaxPacketSize;
using ::iroh::relay::kMaxWsFrameSize;
using ::iroh::relay::kPerClientSendQueueDepth;
}  // namespace protos

}  // namespace iroh::relay
