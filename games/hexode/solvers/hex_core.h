#pragma once
// =============================================================================
// Hex 11x11 exact rules engine (hex-fast-mcts)
//
// ABSOLUTE frame: cell[r*11+c] in {0 empty, 1 BLACK, 2 WHITE}. Black moves first.
//   BLACK connects Top <->Bottom (r=0 .. r=10)   (no transpose for Black-to-move)
//   WHITE connects Left<->Right (c=0 .. c=10)
// CANONICAL frame (side-to-move normalized): side-to-move stones = 0
//   ("my"), connects Top<->Bottom; opponent = 1 connects Left<->Right; empty = 2.
//   Black to move: canon = raw.  White to move: canon(r,c) = raw(c,r) (transpose),
//   which maps White's Left-Right goal onto Top-Bottom. Transpose is an involution
//   and maps the hex neighbour set {(-1,0),(1,0),(0,-1),(0,1),(-1,1),(1,-1)} onto
//   itself, so adjacency is preserved exactly.
// Win detection: incremental union-find with 4 virtual edge nodes; plus an
// independent BFS checker (used by the verifier / tests).
// =============================================================================
#include <array>
#include <cstdint>
#include <cstring>

namespace hexm {

constexpr int kHS = 11;
constexpr int kHN = kHS * kHS;
constexpr int kDR[6] = {-1, 1, 0, 0, -1, 1};
constexpr int kDC[6] = {0, 0, -1, 1, 1, -1};

enum : uint8_t { kEmpty = 0, kBlack = 1, kWhite = 2 };

inline int Transpose(int sq) { return (sq % kHS) * kHS + (sq / kHS); }

struct HexBoard {
  uint8_t cell[kHN];
  uint8_t parent[kHN + 4];   // virtual: 121=T, 122=B (Black), 123=L, 124=R (White)
  uint8_t to_move;           // kBlack / kWhite
  uint8_t winner;            // 0 none, else kBlack / kWhite
  uint8_t n_stones;

  static constexpr int kT = kHN, kB = kHN + 1, kL = kHN + 2, kR = kHN + 3;

  void Reset() {
    std::memset(cell, 0, sizeof(cell));
    for (int i = 0; i < kHN + 4; ++i) parent[i] = uint8_t(i);
    to_move = kBlack; winner = 0; n_stones = 0;
  }
  int Find(int a) {
    while (parent[a] != a) { parent[a] = parent[parent[a]]; a = parent[a]; }
    return a;
  }
  int FindConst(int a) const {
    while (parent[a] != a) a = parent[a];
    return a;
  }
  void Unite(int a, int b) {
    a = Find(a); b = Find(b);
    if (a != b) parent[a] = uint8_t(b);
  }
  bool Legal(int sq) const { return winner == 0 && sq >= 0 && sq < kHN && cell[sq] == kEmpty; }

  // Exact zero-copy 1-ply win detector: returns lowest empty square that wins immediately
  // for `to_move`, or -1 if none exists. Mathematically iff: placing at sq merges comp(e1)
  // and comp(e2) iff sq is adjacent to both comp(e1) and comp(e2).
  int FindWinningMove() const {
    if (winner != 0) return -1;
    const uint8_t p = to_move;
    const int rA = FindConst(p == kBlack ? kT : kL);
    const int rB = FindConst(p == kBlack ? kB : kR);
    for (int sq = 0; sq < kHN; ++sq) {
      if (cell[sq] != kEmpty) continue;
      const int r = sq / kHS, c = sq % kHS;
      bool hitA = (p == kBlack) ? (r == 0) : (c == 0);
      bool hitB = (p == kBlack) ? (r == kHS - 1) : (c == kHS - 1);
      for (int d = 0; d < 6; ++d) {
        const int nr = r + kDR[d], nc = c + kDC[d];
        if (nr < 0 || nr >= kHS || nc < 0 || nc >= kHS) continue;
        const int u = nr * kHS + nc;
        if (cell[u] == p) {
          const int ru = FindConst(u);
          if (ru == rA) hitA = true;
          if (ru == rB) hitB = true;
        }
      }
      if (hitA && hitB) return sq;
    }
    return -1;
  }

  // Play raw (absolute) square for side to move. Returns false if illegal.
  bool Play(int sq) {
    if (!Legal(sq)) return false;
    const uint8_t p = to_move;
    cell[sq] = p;
    ++n_stones;
    const int r = sq / kHS, c = sq % kHS;
    if (p == kBlack) {
      if (r == 0) Unite(sq, kT);
      if (r == kHS - 1) Unite(sq, kB);
    } else {
      if (c == 0) Unite(sq, kL);
      if (c == kHS - 1) Unite(sq, kR);
    }
    for (int d = 0; d < 6; ++d) {
      const int nr = r + kDR[d], nc = c + kDC[d];
      if (nr < 0 || nr >= kHS || nc < 0 || nc >= kHS) continue;
      const int u = nr * kHS + nc;
      if (cell[u] == p) Unite(sq, u);
    }
    if (p == kBlack ? (Find(kT) == Find(kB)) : (Find(kL) == Find(kR))) winner = p;
    to_move = uint8_t(3 - p);
    return true;
  }

  // Canonical cell types (0 my / 1 opp / 2 empty) for the side to move.
  void Canon(uint8_t* ct) const {
    const uint8_t me = to_move;
    if (me == kBlack) {
      for (int sq = 0; sq < kHN; ++sq) ct[sq] = cell[sq] == kEmpty ? 2 : (cell[sq] == me ? 0 : 1);
    } else {
      for (int sq = 0; sq < kHN; ++sq) {
        const uint8_t v = cell[sq];
        ct[Transpose(sq)] = v == kEmpty ? 2 : (v == me ? 0 : 1);
      }
    }
  }
  int CanonToRaw(int csq) const { return to_move == kBlack ? csq : Transpose(csq); }
  int RawToCanon(int sq) const { return to_move == kBlack ? sq : Transpose(sq); }
};

// Independent BFS connectivity check on a CANONICAL board: does `who` (0 = my,
// Top-Bottom; 1 = opp, Left-Right) have a winning chain?
inline bool CanonConnectedBfs(const uint8_t* ct, int who) {
  bool seen[kHN] = {};
  int q[kHN], qh = 0, qt = 0;
  for (int k = 0; k < kHS; ++k) {
    const int sq = (who == 0) ? (0 * kHS + k) : (k * kHS + 0);
    if (ct[sq] == who) { seen[sq] = true; q[qt++] = sq; }
  }
  while (qh < qt) {
    const int sq = q[qh++];
    const int r = sq / kHS, c = sq % kHS;
    if (who == 0 ? (r == kHS - 1) : (c == kHS - 1)) return true;
    for (int d = 0; d < 6; ++d) {
      const int nr = r + kDR[d], nc = c + kDC[d];
      if (nr < 0 || nr >= kHS || nc < 0 || nc >= kHS) continue;
      const int u = nr * kHS + nc;
      if (!seen[u] && ct[u] == who) { seen[u] = true; q[qt++] = u; }
    }
  }
  return false;
}

}  // namespace hexm
