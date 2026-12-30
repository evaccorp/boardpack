#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <list>
#include <span>
#include <unordered_map>
#include <utility>

#include "iroh/base/key.hpp"
#include "iroh/base/result.hpp"

namespace iroh::relay {

/// Default client-side KeyCache capacity (matching `iroh_relay::ClientBuilder::new`).
inline constexpr size_t kDefaultClientKeyCacheCapacity = 128;

/// Default server-side KeyCache capacity (matching `iroh_relay::defaults::DEFAULT_KEY_CACHE_CAPACITY`).
inline constexpr size_t kDefaultServerKeyCacheCapacity = 1024 * 1024;

/// LRU cache mapping 32-byte raw Ed25519 keys to validated `EndpointId`s.
///
/// Capacity 0 disables the cache with zero storage overhead, validating directly on each call.
/// Only successfully validated keys are stored in the cache.
class KeyCache {
public:
    explicit KeyCache(size_t capacity = kDefaultClientKeyCacheCapacity);

    KeyCache(const KeyCache&) = delete;
    KeyCache& operator=(const KeyCache&) = delete;
    KeyCache(KeyCache&& other) noexcept;
    KeyCache& operator=(KeyCache&& other) noexcept;

    [[nodiscard]] static KeyCache disabled() { return KeyCache(0); }

    /// Validates and returns an `EndpointId` from a byte slice (must be 32 bytes and on-curve).
    [[nodiscard]] Result<base::EndpointId, base::KeyParsingError> key_from_slice(
        std::span<const uint8_t> slice) const;

    [[nodiscard]] size_t capacity() const noexcept { return capacity_; }
    [[nodiscard]] bool is_enabled() const noexcept { return capacity_ > 0; }
    [[nodiscard]] size_t len() const noexcept { return map_.size(); }
    [[nodiscard]] uint64_t hits() const noexcept { return hits_; }
    [[nodiscard]] uint64_t misses() const noexcept { return misses_; }

    void clear() noexcept;

private:
    using RawKey = std::array<uint8_t, base::PublicKey::kLength>;

    struct RawKeyHash {
        std::array<uint8_t, 32> seed{};
        size_t operator()(const RawKey& k) const noexcept;
    };

    static RawKeyHash make_seeded_hasher(size_t capacity);

    using LruList = std::list<RawKey>;
    struct CacheEntry {
        base::EndpointId key;
        LruList::iterator lru_it;
    };

    size_t capacity_ = kDefaultClientKeyCacheCapacity;
    mutable LruList lru_;
    mutable std::unordered_map<RawKey, CacheEntry, RawKeyHash> map_;
    mutable uint64_t hits_ = 0;
    mutable uint64_t misses_ = 0;
};

}  // namespace iroh::relay
