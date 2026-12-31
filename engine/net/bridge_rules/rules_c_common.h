#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef _MSC_VER
#include <intrin.h>
#endif

static inline void bp_c_zero(void* dst, size_t n) {
  uint8_t* p = (uint8_t*)dst;
  for (size_t i = 0; i < n; ++i) p[i] = 0;
}

static inline uint64_t bp_c_mix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ULL;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
  return x ^ (x >> 31);
}

static inline int bp_c_popcnt64(uint64_t x) {
#if defined(__GNUC__) || defined(__clang__)
  return __builtin_popcountll(x);
#else
  x = x - ((x >> 1) & 0x5555555555555555ULL);
  x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
  x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
  return (int)((x * 0x0101010101010101ULL) >> 56);
#endif
}

static inline int bp_c_ctz64(uint64_t x) {
  if (x == 0ULL) return 64;
#if defined(__GNUC__) || defined(__clang__)
  return __builtin_ctzll(x);
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_ARM64))
  unsigned long idx = 0;
  _BitScanForward64(&idx, x);
  return (int)idx;
#else
  int n = 0;
  while ((x & 1ULL) == 0ULL) {
    x >>= 1;
    ++n;
  }
  return n;
#endif
}
