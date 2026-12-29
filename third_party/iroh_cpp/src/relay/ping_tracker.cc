#include "iroh/relay/ping_tracker.hpp"

#include <openssl/rand.h>

#include <algorithm>
#include <cstdint>

namespace iroh::relay {
namespace {

std::array<uint8_t, 8> generate_ping_payload() {
    std::array<uint8_t, 8> payload{};
    if (RAND_bytes(payload.data(), static_cast<int>(payload.size())) != 1) {
        // Fallback deterministic counter if CSPRNG unexpectedly fails (should never happen).
        static uint64_t counter = 1;
        const uint64_t v = counter++;
        for (size_t i = 0; i < 8; ++i) {
            payload[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFFU);
        }
    }
    return payload;
}

}  // namespace

PingTracker::PingTracker(std::chrono::microseconds max_timeout) noexcept
    : max_timeout_(max_timeout) {}

std::chrono::microseconds PingTracker::ping_timeout() const noexcept {
    if (!last_rtt_.has_value()) {
        return max_timeout_;
    }
    const std::chrono::microseconds min_bound =
        std::min(std::chrono::microseconds{kMinHealthCheckTimeout}, max_timeout_);
    const std::chrono::microseconds triple = *last_rtt_ * 3;
    return std::clamp(triple, min_bound, max_timeout_);
}

std::array<uint8_t, 8> PingTracker::new_ping(std::chrono::microseconds now) {
    return new_ping_with_timeout(now, ping_timeout());
}

std::array<uint8_t, 8> PingTracker::new_ping_with_timeout(std::chrono::microseconds now,
                                                          std::chrono::microseconds timeout) {
    auto payload = generate_ping_payload();
    start_ping_with_payload(now, payload, timeout);
    return payload;
}

void PingTracker::start_ping_with_payload(std::chrono::microseconds now,
                                          std::array<uint8_t, 8> payload,
                                          std::chrono::microseconds timeout) noexcept {
    inner_ = PingInner{
        .data = payload,
        .deadline = now + timeout,
        .sent_at = now,
    };
}

bool PingTracker::pong_received(std::array<uint8_t, 8> data,
                                std::chrono::microseconds now) noexcept {
    if (!inner_.has_value() || inner_->data != data) {
        return false;
    }
    const auto elapsed = (now >= inner_->sent_at)
                             ? (now - inner_->sent_at)
                             : std::chrono::microseconds{0};
    last_rtt_ = elapsed;
    ++matched_pongs_;
    inner_.reset();
    return true;
}

bool PingTracker::check_timeout(std::chrono::microseconds now) noexcept {
    if (!inner_.has_value()) {
        return false;
    }
    if (now >= inner_->deadline) {
        inner_.reset();
        return true;
    }
    return false;
}

std::optional<std::chrono::microseconds> PingTracker::deadline() const noexcept {
    if (!inner_.has_value()) {
        return std::nullopt;
    }
    return inner_->deadline;
}

std::optional<std::array<uint8_t, 8>> PingTracker::pending_payload() const noexcept {
    if (!inner_.has_value()) {
        return std::nullopt;
    }
    return inner_->data;
}

}  // namespace iroh::relay
