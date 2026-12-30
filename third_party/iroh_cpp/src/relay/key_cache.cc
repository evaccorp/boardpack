#include "iroh/relay/key_cache.hpp"

#include <blake3.h>
#include <openssl/crypto.h>
#include <openssl/rand.h>

#include <cstdlib>
#include <cstring>

namespace iroh::relay {

KeyCache::RawKeyHash KeyCache::make_seeded_hasher(size_t capacity) {
    RawKeyHash hasher{};
    if (capacity > 0) {
        if (RAND_bytes(hasher.seed.data(), static_cast<int>(hasher.seed.size())) != 1) {
            OPENSSL_cleanse(hasher.seed.data(), hasher.seed.size());
            std::abort();
        }
    }
    return hasher;
}

size_t KeyCache::RawKeyHash::operator()(const RawKey& k) const noexcept {
    // Per-instance CSPRNG-keyed BLAKE3 PRF prevents offline hash-flooding collision DoS.
    blake3_hasher hasher;
    blake3_hasher_init_keyed(&hasher, seed.data());
    blake3_hasher_update(&hasher, k.data(), k.size());
    uint64_t out = 0;
    blake3_hasher_finalize(&hasher, reinterpret_cast<uint8_t*>(&out), sizeof(out));
    return static_cast<size_t>(out);
}

KeyCache::KeyCache(size_t capacity)
    : capacity_(capacity), map_(0, make_seeded_hasher(capacity)) {
    if (capacity_ > 0 && capacity_ <= 4096) {
        map_.reserve(capacity_);
    }
}

KeyCache::KeyCache(KeyCache&& other) noexcept
    : capacity_(other.capacity_),
      map_(std::move(other.map_)),
      hits_(other.hits_),
      misses_(other.misses_) {
    lru_.splice(lru_.end(), other.lru_);
    other.map_.clear();
    other.hits_ = 0;
    other.misses_ = 0;
}

KeyCache& KeyCache::operator=(KeyCache&& other) noexcept {
    if (this != &other) {
        map_.clear();
        lru_.clear();
        capacity_ = other.capacity_;
        map_ = std::move(other.map_);
        lru_.splice(lru_.end(), other.lru_);
        hits_ = other.hits_;
        misses_ = other.misses_;
        other.map_.clear();
        other.hits_ = 0;
        other.misses_ = 0;
    }
    return *this;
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
    struct LruRollback {
        LruList& list;
        bool committed = false;
        ~LruRollback() {
            if (!committed) {
                list.pop_front();
            }
        }
    } rollback{lru_};
    base::EndpointId key = parsed.value();
    auto [ins_it, inserted] = map_.emplace(raw, CacheEntry{key, lru_.begin()});
    (void)ins_it;
    if (inserted) {
        rollback.committed = true;
    }
    return key;
}

void KeyCache::clear() noexcept {
    map_.clear();
    lru_.clear();
    hits_ = 0;
    misses_ = 0;
}

}  // namespace iroh::relay
