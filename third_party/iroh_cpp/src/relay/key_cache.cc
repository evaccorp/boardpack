#include "iroh/relay/key_cache.hpp"

#include <cstring>

namespace iroh::relay {

size_t KeyCache::RawKeyHash::operator()(const RawKey& k) const noexcept {
    // FNV-1a 64-bit over the 32-byte key (already uniform Ed25519 bytes).
    uint64_t h = 14695981039346656037ULL;
    for (uint8_t b : k) {
        h ^= static_cast<uint64_t>(b);
        h *= 1099511628211ULL;
    }
    return static_cast<size_t>(h);
}

KeyCache::KeyCache(size_t capacity) : capacity_(capacity) {
    if (capacity_ > 0 && capacity_ <= 4096) {
        map_.reserve(capacity_);
    }
}

Result<base::EndpointId, base::KeyParsingError> KeyCache::key_from_slice(
    std::span<const uint8_t> slice) const {
    if (capacity_ == 0) {
        return base::PublicKey::try_from(slice);
    }

    if (slice.size() != base::PublicKey::kLength) {
        return base::PublicKey::try_from(slice);
    }

    RawKey raw{};
    std::memcpy(raw.data(), slice.data(), raw.size());

    auto it = map_.find(raw);
    if (it != map_.end()) {
        ++hits_;
        lru_.splice(lru_.begin(), lru_, it->second.lru_it);
        return it->second.key;
    }

    ++misses_;
    auto parsed = base::PublicKey::from_bytes(std::span<const uint8_t, 32>(raw));
    if (parsed.is_err()) {
        return Err(std::move(parsed).error());
    }

    if (map_.size() >= capacity_) {
        const RawKey& victim = lru_.back();
        map_.erase(victim);
        lru_.pop_back();
    }

    lru_.push_front(raw);
    base::EndpointId key = parsed.value();
    map_.emplace(raw, CacheEntry{key, lru_.begin()});
    return key;
}

void KeyCache::clear() noexcept {
    map_.clear();
    lru_.clear();
    hits_ = 0;
    misses_ = 0;
}

}  // namespace iroh::relay
