#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "iroh/base/key.hpp"
#include "iroh/base/result.hpp"
#include "iroh/relay/http.hpp"
#include "iroh/relay/key_cache.hpp"
#include "iroh/relay/protos/common.hpp"

namespace iroh::relay {

enum class RelayProtoErrorKind {
    UnexpectedFrame,
    FrameTooLarge,
    FrameTypeError,
    InvalidPublicKey,
    InvalidFrame,
    InvalidFrameType,
    InvalidProtocolMessageEncoding,
    FrameNotAllowedInVersion,
    TooSmall,
};

struct RelayProtoError {
    RelayProtoErrorKind kind;
    std::string message;
    size_t frame_len = 0;
    std::optional<FrameType> frame_type;

    bool operator==(const RelayProtoError& other) const = default;
};

/// One or multiple UDP/QUIC datagrams transferred via the relay.
struct Datagrams {
    EcnCodepoint ecn = EcnCodepoint::None;
    /// Segment size when batched (`std::nullopt` for a single datagram; non-zero when set).
    std::optional<uint16_t> segment_size;
    std::vector<uint8_t> contents;

    Datagrams() = default;
    Datagrams(EcnCodepoint ecn_val,
              std::optional<uint16_t> seg_size,
              std::vector<uint8_t> data)
        : ecn(ecn_val),
          segment_size((seg_size.has_value() && *seg_size != 0) ? seg_size : std::nullopt),
          contents(std::move(data)) {}

    [[nodiscard]] static Datagrams from_bytes(std::span<const uint8_t> bytes) {
        return Datagrams(EcnCodepoint::None, std::nullopt,
                         std::vector<uint8_t>(bytes.begin(), bytes.end()));
    }

    [[nodiscard]] static Datagrams from_string(std::string_view text) {
        return Datagrams(EcnCodepoint::None, std::nullopt,
                         std::vector<uint8_t>(text.begin(), text.end()));
    }

    /// Splits at most `num_segments` segments off the front, returning the split batch
    /// and leaving any remaining bytes in `*this`. Clears `segment_size` to `std::nullopt`
    /// when `<= 1` segment remains or is returned (matching `iroh_relay::protos::relay::Datagrams::take_segments`).
    [[nodiscard]] Datagrams take_segments(size_t num_segments);

    /// Returns whether this represents a multi-datagram batch (`segment_size` is set and non-zero).
    [[nodiscard]] bool is_batch() const noexcept {
        return segment_size.has_value() && *segment_size != 0;
    }

    [[nodiscard]] size_t encoded_len() const noexcept;
    void write_to(std::vector<uint8_t>& dst) const;

    [[nodiscard]] static Result<Datagrams, RelayProtoError> decode(std::span<const uint8_t> bytes,
                                                                   bool is_batch);

    bool operator==(const Datagrams& other) const = default;
};

/// Frame sent from client to relay server.
struct ClientToRelayFrame {
    struct DatagramsMsg {
        base::EndpointId dst_endpoint_id;
        Datagrams datagrams;

        bool operator==(const DatagramsMsg& other) const = default;
    };

    struct PingMsg {
        std::array<uint8_t, 8> payload{};

        bool operator==(const PingMsg& other) const = default;
    };

    struct PongMsg {
        std::array<uint8_t, 8> payload{};

        bool operator==(const PongMsg& other) const = default;
    };

    std::variant<DatagramsMsg, PingMsg, PongMsg> body;

    [[nodiscard]] static ClientToRelayFrame make_datagrams(base::EndpointId dst_endpoint_id,
                                                           Datagrams datagrams) {
        return ClientToRelayFrame{DatagramsMsg{std::move(dst_endpoint_id), std::move(datagrams)}};
    }

    [[nodiscard]] static ClientToRelayFrame make_ping(std::array<uint8_t, 8> payload) {
        return ClientToRelayFrame{PingMsg{payload}};
    }

    [[nodiscard]] static ClientToRelayFrame make_pong(std::array<uint8_t, 8> payload) {
        return ClientToRelayFrame{PongMsg{payload}};
    }

    [[nodiscard]] FrameType frame_type() const noexcept;
    [[nodiscard]] size_t encoded_len() const noexcept;
    void write_to(std::vector<uint8_t>& dst) const;
    [[nodiscard]] std::vector<uint8_t> encode() const;

    /// Decodes a binary WebSocket message sent from client to relay.
    /// Enforces `frame.size() <= kMaxPacketSize` (including tag), valid Ed25519 `EndpointId`,
    /// and never crashes or OOMs on arbitrary bytes.
    [[nodiscard]] static Result<ClientToRelayFrame, RelayProtoError> decode(
        std::span<const uint8_t> frame, const KeyCache& cache);

    bool operator==(const ClientToRelayFrame& other) const = default;
};

/// Frame sent from relay server to client.
struct RelayToClientFrame {
    struct DatagramsMsg {
        base::EndpointId remote_endpoint_id;
        Datagrams datagrams;

        bool operator==(const DatagramsMsg& other) const = default;
    };

    struct EndpointGoneMsg {
        base::EndpointId endpoint_id;

        bool operator==(const EndpointGoneMsg& other) const = default;
    };

    struct PingMsg {
        std::array<uint8_t, 8> payload{};

        bool operator==(const PingMsg& other) const = default;
    };

    struct PongMsg {
        std::array<uint8_t, 8> payload{};

        bool operator==(const PongMsg& other) const = default;
    };

    struct HealthMsg {
        std::string problem;

        bool operator==(const HealthMsg& other) const = default;
    };

    struct RestartingMsg {
        std::chrono::milliseconds reconnect_in{0};
        std::chrono::milliseconds try_for{0};

        bool operator==(const RestartingMsg& other) const = default;
    };

    struct StatusMsg {
        StatusCode status;

        bool operator==(const StatusMsg& other) const = default;
    };

    std::variant<DatagramsMsg,
                 EndpointGoneMsg,
                 PingMsg,
                 PongMsg,
                 HealthMsg,
                 RestartingMsg,
                 StatusMsg>
        body;

    [[nodiscard]] static RelayToClientFrame make_datagrams(base::EndpointId remote_endpoint_id,
                                                           Datagrams datagrams) {
        return RelayToClientFrame{
            DatagramsMsg{std::move(remote_endpoint_id), std::move(datagrams)}};
    }

    [[nodiscard]] static RelayToClientFrame make_endpoint_gone(base::EndpointId endpoint_id) {
        return RelayToClientFrame{EndpointGoneMsg{std::move(endpoint_id)}};
    }

    [[nodiscard]] static RelayToClientFrame make_ping(std::array<uint8_t, 8> payload) {
        return RelayToClientFrame{PingMsg{payload}};
    }

    [[nodiscard]] static RelayToClientFrame make_pong(std::array<uint8_t, 8> payload) {
        return RelayToClientFrame{PongMsg{payload}};
    }

    [[nodiscard]] static RelayToClientFrame make_health(std::string problem) {
        return RelayToClientFrame{HealthMsg{std::move(problem)}};
    }

    [[nodiscard]] static RelayToClientFrame make_restarting(std::chrono::milliseconds reconnect_in,
                                                            std::chrono::milliseconds try_for) {
        return RelayToClientFrame{RestartingMsg{reconnect_in, try_for}};
    }

    [[nodiscard]] static RelayToClientFrame make_status(StatusCode status) {
        return RelayToClientFrame{StatusMsg{status}};
    }

    [[nodiscard]] FrameType frame_type() const noexcept;
    [[nodiscard]] size_t encoded_len() const noexcept;
    void write_to(std::vector<uint8_t>& dst) const;
    [[nodiscard]] std::vector<uint8_t> encode() const;

    /// Decodes a binary WebSocket message sent from relay to client under `protocol_version`.
    /// Rejects `Health` when `protocol_version >= V2` and rejects `Status` when `protocol_version == V1`.
    [[nodiscard]] static Result<RelayToClientFrame, RelayProtoError> decode(
        std::span<const uint8_t> frame,
        const KeyCache& cache,
        ProtocolVersion protocol_version);

    bool operator==(const RelayToClientFrame& other) const = default;
};

namespace protos::relay {
using ::iroh::relay::ClientToRelayFrame;
using ::iroh::relay::Datagrams;
using ::iroh::relay::RelayProtoError;
using ::iroh::relay::RelayProtoErrorKind;
using ::iroh::relay::RelayToClientFrame;
}  // namespace protos::relay

}  // namespace iroh::relay
