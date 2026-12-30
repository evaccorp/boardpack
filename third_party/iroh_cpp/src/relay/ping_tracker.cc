#include "iroh/relay/ping_tracker.hpp"

#include <openssl/rand.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>

namespace iroh::relay {
namespace {

std::array<uint8_t, 8> generate_ping_payload() {
    std::array<uint8_t, 8> payload{};
    if (RAND_bytes(payload.data(), static_cast<int>(payload.size())) != 1) {
        // Fallback deterministic counter if CSPRNG unexpectedly fails (should never happen).
        static std::atomic<uint64_t> counter{1};
        const uint64_t v = counter.fetch_add(1, std::memory_order_relaxed);
        payload[0] = 0x01U;  // Domain tag distinguishing PingTracker fallback.
        for (size_t i = 1; i < 8; ++i) {
            payload[i] = static_cast<uint8_t>((v >> ((i - 1) * 8)) & 0xFFU);
        }
    }
    return payload;
}

int64_t saturating_add_i64(int64_t a, int64_t b) noexcept {
    if (b > 0 && a > std::numeric_limits<int64_t>::max() - b) {
        return std::numeric_limits<int64_t>::max();
    }
    if (b < 0 && a < std::numeric_limits<int64_t>::min() - b) {
        return std::numeric_limits<int64_t>::min();
    }
    return a + b;
}

int64_t saturating_sub_nonneg(int64_t a, int64_t b) noexcept {
    if (a <= b) {
        return 0;
    }
    if (b < 0 && a > std::numeric_limits<int64_t>::max() + b) {
        return std::numeric_limits<int64_t>::max();
    }
    return a - b;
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
    const int64_t rtt_us = last_rtt_->count();
    if (rtt_us <= 0) {
        return min_bound;
    }
    const int64_t triple_us = (rtt_us > std::numeric_limits<int64_t>::max() / 3)
                                  ? std::numeric_limits<int64_t>::max()
                                  : (rtt_us * 3);
    const std::chrono::microseconds triple{triple_us};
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
        .deadline = std::chrono::microseconds{saturating_add_i64(now.count(), timeout.count())},
        .sent_at = now,
    };
}

bool PingTracker::pong_received(std::array<uint8_t, 8> data,
                                std::chrono::microseconds now) noexcept {
    if (!inner_.has_value() || inner_->data != data) {
        return false;
    }
    const auto elapsed =
        std::chrono::microseconds{saturating_sub_nonneg(now.count(), inner_->sent_at.count())};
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
