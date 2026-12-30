#pragma once
// =============================================================================
// Exact 128-bit SplitMix64 Zobrist Hashing for Hex 11x11 (shared by CPU MCTS,
// GPU MCTS, and DFPN Endgame Solver).
//
// Hex is strictly monotonic (stone count increases by +1 on every move), so
// transpositions form a pure acyclic DAG keyed uniquely by (cell[0..120], to_move).
// =============================================================================
#include <cstdint>

#include "hex_core.h"

namespace hexm {

struct Hash128 {
  uint64_t h0 = 0;
  uint64_t h1 = 0;

  bool operator==(const Hash128& o) const { return h0 == o.h0 && h1 == o.h1; }
  bool operator!=(const Hash128& o) const { return h0 != o.h0 || h1 != o.h1; }
  Hash128 operator^(const Hash128& o) const { return {h0 ^ o.h0, h1 ^ o.h1}; }
  Hash128& operator^=(const Hash128& o) {
    h0 ^= o.h0;
    h1 ^= o.h1;
    return *this;
  }
};

struct ZobristTable {
  // stone[color][sq]: color in {1=Black, 2=White}, sq in 0..120
  Hash128 stone[3][kHN]{};
  // stm[color]: side to move in {1=Black, 2=White}
  Hash128 stm[3]{};
  Hash128 stm_flip{};

  static constexpr uint64_t SplitMix64(uint64_t& x) {
    uint64_t z = (x += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
  }

  ZobristTable() {
    uint64_t s = 0x51f15e5a7c9b3d17ULL;
    for (int c = 1; c <= 2; ++c) {
      for (int sq = 0; sq < kHN; ++sq) {
        stone[c][sq].h0 = SplitMix64(s);
        stone[c][sq].h1 = SplitMix64(s);
      }
      stm[c].h0 = SplitMix64(s);
      stm[c].h1 = SplitMix64(s);
    }
    stm_flip = stm[kBlack] ^ stm[kWhite];
  }
};

inline const ZobristTable& Zobrist() {
  static const ZobristTable kTable;
  return kTable;
}

inline Hash128 ComputeBoardHash(const HexBoard& b) {
  const auto& z = Zobrist();
  Hash128 h = z.stm[b.to_move];
  for (int sq = 0; sq < kHN; ++sq) {
    const uint8_t c = b.cell[sq];
    if (c != kEmpty) h ^= z.stone[c][sq];
  }
  return h;
}

// Compute hash after `mover` places at `sq` and turn flips to `3 - mover`.
inline Hash128 HashAfterPlay(Hash128 h, uint8_t mover, int sq) {
  const auto& z = Zobrist();
  return h ^ z.stone[mover][sq] ^ z.stm_flip;
}

// Compute canonical 128-bit hash for `ct[121]` (0=me, 1=opp, 2=empty).
// Used by cross-move nnCache (canonical frame is color-symmetric!).
inline Hash128 ComputeCanonHash(const uint8_t ct[kHN]) {
  const auto& z = Zobrist();
  Hash128 h = z.stm[kBlack];
  for (int sq = 0; sq < kHN; ++sq) {
    const uint8_t v = ct[sq];
    if (v == 0) h ^= z.stone[kBlack][sq];
    else if (v == 1) h ^= z.stone[kWhite][sq];
  }
  return h;
}

}  // namespace hexm
