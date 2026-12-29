#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>

namespace iroh::relay {

/// Maximum time for a ping response in the relay protocol (5000ms).
inline constexpr std::chrono::milliseconds kPingTimeout{5000};

/// Minimum timeout for an RTT-based health check ping (500ms).
inline constexpr std::chrono::milliseconds kMinHealthCheckTimeout{500};

/// Default periodic relay keep-alive ping interval (15000ms).
inline constexpr std::chrono::milliseconds kPingInterval{15000};

/// Sans-I/O tracker for pings on a single relay connection.
///
/// Only tracks the most recently sent ping; stale or mismatched pongs are ignored.
/// Uses explicit monotonic timestamps (`std::chrono::microseconds`, accepting `milliseconds`
/// implicitly) so callers and tests control time deterministically without threads or clocks.
class PingTracker {
public:
    explicit PingTracker(std::chrono::microseconds max_timeout = kPingTimeout) noexcept;

    /// Returns the configured maximum ping timeout.
    [[nodiscard]] std::chrono::microseconds max_timeout() const noexcept { return max_timeout_; }

    /// Computes the timeout for the next ping:
    /// `clamp(last_rtt * 3, kMinHealthCheckTimeout, max_timeout)`, or `max_timeout` if no RTT yet.
    [[nodiscard]] std::chrono::microseconds ping_timeout() const noexcept;

    /// Generates an 8-byte random ping payload and starts tracking with `ping_timeout()`.
    [[nodiscard]] std::array<uint8_t, 8> new_ping(std::chrono::microseconds now);

    /// Generates an 8-byte random ping payload and starts tracking with a custom `timeout`.
    [[nodiscard]] std::array<uint8_t, 8> new_ping_with_timeout(
        std::chrono::microseconds now, std::chrono::microseconds timeout);

    /// Starts tracking a caller-supplied 8-byte payload (useful for deterministic tests).
    void start_ping_with_payload(std::chrono::microseconds now,
                                 std::array<uint8_t, 8> payload,
                                 std::chrono::microseconds timeout) noexcept;

    /// Processes a received pong at monotonic time `now`.
    /// Returns `true` iff `data` matched the active ping (updating `last_rtt` and clearing
    /// the pending ping). Stale or unknown pongs are ignored and return `false`.
    bool pong_received(std::array<uint8_t, 8> data, std::chrono::microseconds now) noexcept;

    /// Checks whether the currently pending ping has timed out (`now >= deadline`).
    /// If timed out, clears the pending ping and returns `true`.
    bool check_timeout(std::chrono::microseconds now) noexcept;

    /// Returns the monotonic deadline of the currently pending ping, if any.
    [[nodiscard]] std::optional<std::chrono::microseconds> deadline() const noexcept;

    /// Returns true if a ping is currently awaiting a pong.
    [[nodiscard]] bool has_pending_ping() const noexcept { return inner_.has_value(); }

    /// Returns the currently pending ping payload, if any.
    [[nodiscard]] std::optional<std::array<uint8_t, 8>> pending_payload() const noexcept;

    /// Returns the last measured round-trip time, if any pong has been matched.
    [[nodiscard]] std::optional<std::chrono::microseconds> last_rtt() const noexcept {
        return last_rtt_;
    }

    /// Returns the number of pongs that have matched an active pending ping.
    [[nodiscard]] uint64_t matched_pongs() const noexcept { return matched_pongs_; }

private:
    struct PingInner {
        std::array<uint8_t, 8> data{};
        std::chrono::microseconds deadline{0};
        std::chrono::microseconds sent_at{0};
    };

    std::optional<PingInner> inner_;
    std::chrono::microseconds max_timeout_;
    std::optional<std::chrono::microseconds> last_rtt_;
    uint64_t matched_pongs_ = 0;
};

}  // namespace iroh::relay
