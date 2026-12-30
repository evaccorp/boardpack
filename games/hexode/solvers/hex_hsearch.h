#pragma once
// =============================================================================
// Sound MoHex-Style H-Search (VC + Semi-VC AND/OR Carrier Algebra) for Hex 11x11.
//
// 100% mathematically sound (zero heuristic approximations, zero false proofs):
//   - Bit128 exact carrier algebra (all 121 Hex cells fit in 2 x uint64_t).
//   - Optional sound inferior-cell fill-in (FillInferiorTB: dead cells + disjoint
//     captured pairs, proven winner-preserving).
//   - Exact Group + Empty vertex graph with T (0) and B (1) virtual edge nodes.
//   - Worklist-driven AND-rule (serial composition through Groups -> Full VC,
//     through Empty cells -> Semi-VC with exact winning key) and OR-rule
//     (2-semi disjoint AND 3-semi empty-intersection -> Full VC, catching
//     2-bridges, 3-3/Ziggurat, 4th-row edge templates, and multi-stage ladders!).
//   - Exact multi-Semi Must-Play intersection (M = S_1 ∩ S_2 ∩ ... ∩ S_m).
//   - Strictly budgeted (max_carrier, max_ops) for clean integration into both
//     CPU mcts.h, DFPN hex_dfpn.h, and GPU cuda_fused/gpu_mcts.h.
// =============================================================================
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

#include "hex_core.h"
#include "hex_vc.h"

namespace hexm {

struct Bit128 {
  uint64_t lo = 0;
  uint64_t hi = 0;

  constexpr Bit128() = default;
  constexpr Bit128(uint64_t l, uint64_t h) : lo(l), hi(h) {}

  static inline Bit128 Single(int i) {
    return (i < 64) ? Bit128(1ULL << i, 0ULL) : Bit128(0ULL, 1ULL << (i - 64));
  }
  inline void Set(int i) {
    if (i < 64) lo |= (1ULL << i);
    else hi |= (1ULL << (i - 64));
  }
  inline void Clear(int i) {
    if (i < 64) lo &= ~(1ULL << i);
    else hi &= ~(1ULL << (i - 64));
  }
  inline bool Test(int i) const {
    return (i < 64) ? ((lo >> i) & 1ULL) != 0 : ((hi >> (i - 64)) & 1ULL) != 0;
  }
  inline bool Empty() const { return (lo | hi) == 0; }
  inline bool Disjoint(const Bit128& o) const { return ((lo & o.lo) | (hi & o.hi)) == 0; }
  inline bool SubsetOf(const Bit128& o) const { return (lo & o.lo) == lo && (hi & o.hi) == hi; }
  inline int Count() const { return __builtin_popcountll(lo) + __builtin_popcountll(hi); }
  inline int FirstBit() const {
    if (lo) return __builtin_ctzll(lo);
    if (hi) return 64 + __builtin_ctzll(hi);
    return -1;
  }
  inline Bit128 operator|(const Bit128& o) const { return {lo | o.lo, hi | o.hi}; }
  inline Bit128 operator&(const Bit128& o) const { return {lo & o.lo, hi & o.hi}; }
  inline Bit128& operator|=(const Bit128& o) { lo |= o.lo; hi |= o.hi; return *this; }
  inline Bit128& operator&=(const Bit128& o) { lo &= o.lo; hi &= o.hi; return *this; }
  inline bool operator==(const Bit128& o) const { return lo == o.lo && hi == o.hi; }
};

struct HSearchConfig {
  int max_carrier = 10;        // max empty cells in any VC/Semi carrier
  int max_ops = 12000;         // worklist/pair op cap to bound worst-case latency
  bool use_3or = true;         // enable 3-semi OR rule (proves Ziggurat / 3-3 / edge templates)
  bool use_inferior_fill = true;  // sound dead + disjoint captured-pair fill-in
  int min_stones_player = 4;   // skip player if fewer than 4 stones (cannot span 11x11 in 1 ply)
};

enum HSearchStatus : int { kHsNone = 0, kHsMeWin = 1, kHsOppWin = 2, kHsMustPlay = 3 };

struct HSearchResult {
  HSearchStatus status = kHsNone;
  int win_move = -1;            // raw square if status == kHsMeWin
  uint8_t must_play[kHN] = {};  // raw square mask if status == kHsMustPlay
  int n_must = 0;
  int ops_used = 0;
};

namespace hs_detail {

constexpr int kMaxV = kHN + 2;  // max vertices: T(0), B(1), groups + empty <= 123
constexpr int kMaxVc = 6;
constexpr int kMaxSemi = 12;

struct VcList {
  Bit128 car[kMaxVc];
  uint8_t pop[kMaxVc];
  uint8_t n = 0;
};

struct SemiList {
  Bit128 car[kMaxSemi];
  uint8_t key[kMaxSemi];
  uint8_t pop[kMaxSemi];
  uint8_t n = 0;
};

struct QueueItem {
  uint8_t u;
  uint8_t v;
  Bit128 car;
};

struct PlayerHsOut {
  bool has_full_vc = false;
  bool has_semi_vc = false;
  int win_move_tb = -1;       // TB-frame empty square winning on first move
  Bit128 full_vc_car{};       // TB-frame carrier for full VC
  Bit128 semi_inter{};        // TB-frame intersection of all Semi(T,B) carriers
  int ops_used = 0;
};

// Reusable thread-local workspace so H-Search does ZERO heap allocations per call!
// SoA split: hot `vc_pairs` (~780 KiB) stays cleanly in L2 cache, separate from `semi_pairs`
// (which is ONLY ever touched for group/edge-anchored pairs `a < n_groups`!).
struct HSearchWorkspace {
  static constexpr int kMaxPairs = kMaxV * (kMaxV - 1) / 2;
  static constexpr int kQueueCap = 8192;

  VcList vc_pairs[kMaxPairs];
  uint16_t vc_epoch[kMaxPairs]{};
  SemiList semi_pairs[kMaxPairs];
  uint16_t semi_epoch[kMaxPairs]{};
  uint16_t epoch = 1;
  Bit128 vc_nbr[kMaxV];
  Bit128 adj_nbr[kMaxV];          // direct (pop == 0) adjacencies for O(1) subsumption skip!
  QueueItem hi_queue[kQueueCap];  // priority bucket: group/edge & small-carrier VCs
  QueueItem queue[kQueueCap];

  inline int PairIdx(int u, int v, int V) const {
    if (u > v) std::swap(u, v);
    return u * V - (u * (u + 1)) / 2 + (v - u - 1);
  }
  inline VcList& GetVc(int idx) {
    if (vc_epoch[idx] != epoch) {
      vc_epoch[idx] = epoch;
      vc_pairs[idx].n = 0;
    }
    return vc_pairs[idx];
  }
  inline SemiList& GetSemi(int idx) {
    if (semi_epoch[idx] != epoch) {
      semi_epoch[idx] = epoch;
      semi_pairs[idx].n = 0;
    }
    return semi_pairs[idx];
  }
  inline void NextEpoch(int V) {
    if (++epoch == 0) {
      std::memset(vc_epoch, 0, sizeof(vc_epoch));
      std::memset(semi_epoch, 0, sizeof(semi_epoch));
      epoch = 1;
    }
    for (int i = 0; i < V; ++i) {
      vc_nbr[i] = Bit128{};
      adj_nbr[i] = Bit128{};
    }
  }
};

inline HSearchWorkspace& ThreadWorkspace() {
  thread_local HSearchWorkspace ws;
  return ws;
}

// Run exact H-Search for TB-player (`1`) on `raw_tb[121]` (0=empty, 1=P(TB), 2=opp(LR)).
// If `stop_on_semi == true`, exits immediately upon finding ANY Semi(T, B) (winning 1st move).
inline void RunPlayerHSearchTB(const uint8_t raw_tb[kHN], const HSearchConfig& cfg,
                               bool stop_on_semi, PlayerHsOut& out) {
  out = PlayerHsOut{};
  uint8_t tb[kHN];
  std::memcpy(tb, raw_tb, kHN);

  // 1) Sound inferior-cell reduction (dead -> 2 [opp], disjoint captured pairs -> owner)
  Bit128 filled_as_1{};
  if (cfg.use_inferior_fill) {
    FillInferiorTB(tb, /*dead_fill_color=*/2, /*fill_captured_pairs=*/true);
    for (int sq = 0; sq < kHN; ++sq) {
      if (raw_tb[sq] == 0 && tb[sq] == 1) filled_as_1.Set(sq);
    }
  } else {
    // At minimum mark dead cells as 2 (opp) so we never waste vertices on dead cells
    FillInferiorTB(tb, /*dead_fill_color=*/2, /*fill_captured_pairs=*/false);
  }

  // 2) Exact 0-1 BFS shortest empty-cell distance from T & B on reduced `tb` (<0.6 us):
  //    Gives BOTH reachability (rT/rB) AND exact Pigeonhole lower bound `d_min`!
  //    THEOREM (Pigeonhole): Any Full VC needs |C| >= 2*d_min; any Semi-VC needs |C| >= 2*d_min - 1.
  //    So if 2*d_min - 1 > cfg.max_carrier, NO (T,B) VC or Semi-VC can exist -> 0.5 us early exit!
  constexpr uint8_t kInfD = 200;
  uint8_t dT[kHN], dB[kHN];
  auto do_bfs01 = [&](bool from_top, uint8_t dist[kHN]) {
    std::memset(dist, kInfD, kHN);
    uint8_t dq[256];
    uint8_t qh = 0, qt = 0;
    const int row = from_top ? 0 : (kHS - 1);
    for (int c = 0; c < kHS; ++c) {
      const int sq = row * kHS + c;
      if (tb[sq] == 1) { dist[sq] = 0; dq[--qh] = uint8_t(sq); }
      else if (tb[sq] == 0) { dist[sq] = 1; dq[qt++] = uint8_t(sq); }
    }
    while (qh != qt) {
      const int u = dq[qh++];
      const uint8_t du = dist[u];
      const int r = u / kHS, c = u % kHS;
      for (int d = 0; d < 6; ++d) {
        const int nr = r + vc_detail::kNR[d], nc = c + vc_detail::kNC[d];
        if (!vc_detail::InB(nr, nc)) continue;
        const int v = nr * kHS + nc;
        const uint8_t tv = tb[v];
        if (tv == 2) continue;
        const uint8_t nd = uint8_t(du + (tv == 0 ? 1 : 0));
        if (nd < dist[v]) {
          dist[v] = nd;
          if (tv == 1) dq[--qh] = uint8_t(v);
          else dq[qt++] = uint8_t(v);
        }
      }
    }
  };
  do_bfs01(true, dT);
  int d_min = kInfD;
  for (int c = 0; c < kHS; ++c) {
    const int dv = int(dT[(kHS - 1) * kHS + c]);
    if (dv < d_min) d_min = dv;
  }
  if (d_min == 0) {
    // Already connected via P-stones + disjoint P-captured pairs -> 100% proven full VC!
    out.has_full_vc = true;
    out.full_vc_car = filled_as_1;
    out.win_move_tb = filled_as_1.FirstBit();
    if (out.win_move_tb < 0) {
      for (int sq = 0; sq < kHN; ++sq) if (raw_tb[sq] == 0) { out.win_move_tb = sq; break; }
    }
    return;
  }
  if (d_min >= kInfD || (2 * d_min - 1) > cfg.max_carrier) return;  // Cut off OR exact Pigeonhole bound!
  do_bfs01(false, dB);

  uint8_t rT[kHN], rB[kHN];
  for (int sq = 0; sq < kHN; ++sq) {
    rT[sq] = (dT[sq] < kInfD) ? 1 : 0;
    rB[sq] = (dB[sq] < kInfD) ? 1 : 0;
  }

  // 3) Union-Find P-stone groups (0=T, 1=B, 2..n_groups-1 = interior P-groups)
  int uf[kHN + 2];
  for (int i = 0; i < kHN + 2; ++i) uf[i] = i;
  auto ufind = [&](int a) {
    while (uf[a] != a) { uf[a] = uf[uf[a]]; a = uf[a]; }
    return a;
  };
  auto uunite = [&](int a, int b) {
    a = ufind(a); b = ufind(b);
    if (a != b) {
      if (a < b) uf[b] = a;
      else uf[a] = b;
    }
  };
  const int kUF_T = kHN, kUF_B = kHN + 1;
  for (int sq = 0; sq < kHN; ++sq) {
    if (tb[sq] != 1) continue;
    const int r = sq / kHS, c = sq % kHS;
    if (r == 0) uunite(sq, kUF_T);
    if (r == kHS - 1) uunite(sq, kUF_B);
    for (int d = 0; d < 6; ++d) {
      const int nr = r + vc_detail::kNR[d], nc = c + vc_detail::kNC[d];
      if (!vc_detail::InB(nr, nc)) continue;
      const int v = nr * kHS + nc;
      if (tb[v] == 1) uunite(sq, v);
    }
  }
  if (ufind(kUF_T) == ufind(kUF_B)) {
    // Already connected via P-stones + disjoint P-captured pairs -> 100% proven full VC!
    out.has_full_vc = true;
    out.full_vc_car = filled_as_1;
    out.win_move_tb = filled_as_1.FirstBit();
    if (out.win_move_tb < 0) {
      for (int sq = 0; sq < kHN; ++sq) if (raw_tb[sq] == 0) { out.win_move_tb = sq; break; }
    }
    return;
  }

  // Assign compact vertex IDs: 0=T, 1=B, 2..n_groups-1 = interior groups, n_groups..V-1 = live empty cells
  int comp_to_v[kHN + 2];
  std::fill(comp_to_v, comp_to_v + kHN + 2, -1);
  comp_to_v[ufind(kUF_T)] = 0;
  comp_to_v[ufind(kUF_B)] = 1;
  int n_groups = 2;
  int sq_to_v[kHN];
  std::fill(sq_to_v, sq_to_v + kHN, -1);

  for (int sq = 0; sq < kHN; ++sq) {
    if (tb[sq] != 1 || !(rT[sq] && rB[sq])) continue;
    const int root = ufind(sq);
    if (comp_to_v[root] < 0) comp_to_v[root] = n_groups++;
    sq_to_v[sq] = comp_to_v[root];
  }
  int V = n_groups;
  int8_t v_sq[kMaxV];
  std::fill(v_sq, v_sq + kMaxV, int8_t(-1));
  for (int sq = 0; sq < kHN; ++sq) {
    if (tb[sq] == 0 && rT[sq] && rB[sq] && (int(dT[sq]) + int(dB[sq]) - 1) <= cfg.max_carrier) {
      sq_to_v[sq] = V;
      v_sq[V] = int8_t(sq);
      ++V;
    }
  }
  if (V > kMaxV) V = kMaxV;  // defensive

  Bit128 group_mask{};
  for (int g = 0; g < n_groups; ++g) group_mask.Set(g);

  HSearchWorkspace& ws = ThreadWorkspace();
  ws.NextEpoch(V);

  int hi_qh = 0, hi_qt = 0;
  int qh = 0, qt = 0;
  int ops = 0;
  bool done = false;

  auto record_tb_semi = [&](const Bit128& S, int key_tb) {
    if (!out.has_semi_vc) {
      out.has_semi_vc = true;
      out.win_move_tb = key_tb;
      out.semi_inter = S;
    } else {
      out.semi_inter &= S;
      if (out.semi_inter.Empty()) {
        // Intersection of all Semi(T,B) carriers is EMPTY -> proven unstoppable Full VC!
        out.has_full_vc = true;
        out.full_vc_car = S;  // witness
        done = true;
      }
    }
    if (stop_on_semi) done = true;
  };

  auto add_vc = [&](int a, int b, const Bit128& car) {
    if (done || a == b) return;
    if (a > b) std::swap(a, b);
    if (ws.adj_nbr[a].Test(b)) return;  // already directly adjacent (pop==0)!
    const int pop = car.Count();
    if (pop > cfg.max_carrier) return;
    const bool both_empty = (a >= n_groups);
    if (both_empty && pop > 4) return;  // cap empty-empty VC bloat
    if (v_sq[a] >= 0 && car.Test(v_sq[a])) return;
    if (v_sq[b] >= 0 && car.Test(v_sq[b])) return;

    if (a == 0 && b == 1) {
      out.has_full_vc = true;
      out.full_vc_car = car;
      out.win_move_tb = car.FirstBit();
      if (out.win_move_tb < 0) out.win_move_tb = filled_as_1.FirstBit();
      if (out.win_move_tb < 0) {
        for (int sq = 0; sq < kHN; ++sq) if (raw_tb[sq] == 0) { out.win_move_tb = sq; break; }
      }
      done = true;
      return;
    }

    const int pidx = ws.PairIdx(a, b, V);
    VcList& vl = ws.GetVc(pidx);
    for (int i = 0; i < vl.n; ++i) {
      if (vl.car[i].SubsetOf(car)) return;  // subsumed by existing VC
    }
    // Remove existing VCs subsumed by `car`
    int w = 0;
    for (int i = 0; i < vl.n; ++i) {
      if (!car.SubsetOf(vl.car[i])) {
        vl.car[w] = vl.car[i];
        vl.pop[w] = vl.pop[i];
        ++w;
      }
    }
    vl.n = uint8_t(w);
    if (vl.n < kMaxVc) {
      vl.car[vl.n] = car;
      vl.pop[vl.n] = uint8_t(pop);
      ++vl.n;
    } else {
      int worst = -1, worst_pop = pop;
      for (int i = 0; i < vl.n; ++i) {
        if (int(vl.pop[i]) > worst_pop) { worst_pop = vl.pop[i]; worst = i; }
      }
      if (worst < 0) return;
      vl.car[worst] = car;
      vl.pop[worst] = uint8_t(pop);
    }
    // Remove existing Semis subsumed by this stronger Full VC (only if semi list active for this epoch!)
    if (!both_empty && ws.semi_epoch[pidx] == ws.epoch) {
      SemiList& sl = ws.semi_pairs[pidx];
      int ws_cnt = 0;
      for (int i = 0; i < sl.n; ++i) {
        if (!car.SubsetOf(sl.car[i])) {
          sl.car[ws_cnt] = sl.car[i];
          sl.key[ws_cnt] = sl.key[i];
          sl.pop[ws_cnt] = sl.pop[i];
          ++ws_cnt;
        }
      }
      sl.n = uint8_t(ws_cnt);
    }

    ws.vc_nbr[a].Set(b);
    ws.vc_nbr[b].Set(a);
    if (pop == 0) {
      ws.adj_nbr[a].Set(b);
      ws.adj_nbr[b].Set(a);
    }
    if (a < n_groups && (b < n_groups || pop <= 2)) {
      if (hi_qt < HSearchWorkspace::kQueueCap) {
        ws.hi_queue[hi_qt++] = QueueItem{uint8_t(a), uint8_t(b), car};
      }
    } else if (qt < HSearchWorkspace::kQueueCap) {
      ws.queue[qt++] = QueueItem{uint8_t(a), uint8_t(b), car};
    }
  };

  auto add_semi = [&](int a, int b, const Bit128& car, uint8_t key_tb) {
    if (done || a == b) return;
    if (a > b) std::swap(a, b);
    if (a >= n_groups) return;  // empty-empty 2-bridges are pre-seeded in Step 4b!
    if (ws.adj_nbr[a].Test(b)) return;  // already directly adjacent (pop==0)!
    const int pop = car.Count();
    if (pop > cfg.max_carrier) return;
    if (v_sq[a] >= 0 && car.Test(v_sq[a])) return;
    if (v_sq[b] >= 0 && car.Test(v_sq[b])) return;

    if (a == 0 && b == 1) {
      record_tb_semi(car, int(key_tb));
      if (done) return;
    }

    const int pidx = ws.PairIdx(a, b, V);
    if (ws.vc_epoch[pidx] == ws.epoch) {
      const VcList& vl = ws.vc_pairs[pidx];
      for (int i = 0; i < vl.n; ++i) {
        if (vl.car[i].SubsetOf(car)) return;
      }
    }
    SemiList& sl = ws.GetSemi(pidx);
    for (int i = 0; i < sl.n; ++i) {
      if (sl.car[i].SubsetOf(car)) return;
    }

    // OR-Rule (2-semi disjoint -> Full VC)
    for (int i = 0; i < sl.n; ++i) {
      if (car.Disjoint(sl.car[i])) {
        add_vc(a, b, car | sl.car[i]);
        if (done) return;
      }
    }
    // OR-Rule (3-semi empty intersection -> Full VC; anchored on groups/edges!)
    if (cfg.use_3or && sl.n >= 2) {
      for (int i = 0; i < sl.n && !done; ++i) {
        const Bit128 inter = car & sl.car[i];
        if (inter.Empty()) continue;  // already handled by 2-semi OR above
        for (int j = i + 1; j < sl.n; ++j) {
          if (inter.Disjoint(sl.car[j])) {
            add_vc(a, b, car | sl.car[i] | sl.car[j]);
            if (done) break;
          }
        }
      }
      if (done) return;
    }

    // Subsumption cleanup + store
    int w = 0;
    for (int i = 0; i < sl.n; ++i) {
      if (!car.SubsetOf(sl.car[i])) {
        sl.car[w] = sl.car[i];
        sl.key[w] = sl.key[i];
        sl.pop[w] = sl.pop[i];
        ++w;
      }
    }
    sl.n = uint8_t(w);
    if (sl.n < kMaxSemi) {
      sl.car[sl.n] = car;
      sl.key[sl.n] = key_tb;
      sl.pop[sl.n] = uint8_t(pop);
      ++sl.n;
    } else {
      int worst = -1, worst_pop = pop;
      for (int i = 0; i < sl.n; ++i) {
        if (int(sl.pop[i]) > worst_pop) { worst_pop = sl.pop[i]; worst = i; }
      }
      if (worst >= 0) {
        sl.car[worst] = car;
        sl.key[worst] = key_tb;
        sl.pop[worst] = uint8_t(pop);
      }
    }
  };

  // 4) Seed Base VCs (empty carrier) for every direct adjacency in the reduced graph
  const Bit128 kEmptyCar{};
  for (int sq = 0; sq < kHN && !done; ++sq) {
    const int u = sq_to_v[sq];
    if (u < 0) continue;
    const int r = sq / kHS, c = sq % kHS;
    if (r == 0 && u != 0) add_vc(0, u, kEmptyCar);
    if (r == kHS - 1 && u != 1) add_vc(1, u, kEmptyCar);
    for (int d = 0; d < 6; ++d) {
      const int nr = r + vc_detail::kNR[d], nc = c + vc_detail::kNC[d];
      if (!vc_detail::InB(nr, nc)) continue;
      const int v = sq_to_v[nr * kHS + nc];
      if (v >= 0 && v != u) add_vc(u, v, kEmptyCar);
    }
  }

  // 4b) Pre-seed ALL Exact Interior 2-Bridges (|C| <= 2, covers Group-Group, Group-Empty,
  //     AND Empty-Empty 2-bridges in <1.5 us without empty-empty Semi bloat!)
  if (!done && cfg.max_carrier >= 2) {
    for (int sq = 0; sq < kHN && !done; ++sq) {
      const int u = sq_to_v[sq];
      if (u < 0) continue;
      const int r = sq / kHS, c = sq % kHS;
      for (int d = 0; d < 3 && !done; ++d) {
        const int br = r + vc_detail::kBR[d], bc = c + vc_detail::kBC[d];
        if (!vc_detail::InB(br, bc)) continue;
        const int v = sq_to_v[br * kHS + bc];
        if (v < 0 || v == u || ws.adj_nbr[u].Test(v)) continue;
        const int d1 = (d + 1) % 6;
        const int e1 = (r + vc_detail::kNR[d]) * kHS + (c + vc_detail::kNC[d]);
        const int e2 = (r + vc_detail::kNR[d1]) * kHS + (c + vc_detail::kNC[d1]);
        if (tb[e1] == 2 || tb[e2] == 2) continue;
        Bit128 car{};
        if (tb[e1] == 0) {
          if (v_sq[u] == e1 || v_sq[v] == e1) continue;
          car.Set(e1);
        }
        if (tb[e2] == 0) {
          if (v_sq[u] == e2 || v_sq[v] == e2) continue;
          car.Set(e2);
        }
        add_vc(u, v, car);
      }
    }
  }

  // 4c) Pre-seed Exact Oracle-Certified Edge Templates (R1 2-bridge |C|=2, R2 2-adj Ziggurat |C|=6,
  //     R2 1-stone IIIa |C|=8, Top & 180-deg-symmetric Bottom). 100% sound (monotonic friendly-stone skip)!
  if (!done) {
    auto seed_edge_tpl = [&](int edge_v, int u, const int* cells, int nc) {
      if (done || u < 2 || ws.adj_nbr[edge_v].Test(u)) return;
      Bit128 car{};
      for (int k = 0; k < nc; ++k) {
        const int csq = cells[k];
        if (tb[csq] == 2) return;  // blocked by opponent
        if (tb[csq] == 0) {
          if (v_sq[u] == csq) return;
          car.Set(csq);
        }
      }
      add_vc(edge_v, u, car);
    };

    // Row 1 (Top) & Row 9 (Bottom) exact 2-bridges for BOTH stone groups & live empty cells
    if (cfg.max_carrier >= 2) {
      for (int c = 0; c < kHS - 1 && !done; ++c) {
        const int u = sq_to_v[kHS + c];
        if (u >= 2) {
          const int t[2] = {c, c + 1};
          seed_edge_tpl(0, u, t, 2);
        }
      }
      for (int c = 1; c < kHS && !done; ++c) {
        const int u = sq_to_v[(kHS - 2) * kHS + c];
        if (u >= 2) {
          const int t[2] = {(kHS - 1) * kHS + c, (kHS - 1) * kHS + (c - 1)};
          seed_edge_tpl(1, u, t, 2);
        }
      }
    }

    // Row 2 (Top) & Row 8 (Bottom) 2-adjacent-stone group Ziggurats (|C| <= 6)
    if (cfg.max_carrier >= 6) {
      for (int c = 0; c < kHS - 1 && !done; ++c) {
        if (tb[2 * kHS + c] == 1 && tb[2 * kHS + c + 1] == 1) {
          const int u = sq_to_v[2 * kHS + c];
          if (u >= 2 && u < n_groups) {
            if (c <= kHS - 3) {
              const int tL[6] = {kHS + c, kHS + c + 1, kHS + c + 2, c, c + 1, c + 2};
              seed_edge_tpl(0, u, tL, 6);
            }
            if (c <= kHS - 4) {
              const int tR[6] = {kHS + c, kHS + c + 1, kHS + c + 2, c + 1, c + 2, c + 3};
              seed_edge_tpl(0, u, tR, 6);
            }
          }
        }
      }
      for (int c = 1; c < kHS && !done; ++c) {
        if (tb[8 * kHS + c] == 1 && tb[8 * kHS + c - 1] == 1) {
          const int u = sq_to_v[8 * kHS + c];
          if (u >= 2 && u < n_groups) {
            if (c >= 2) {
              const int bL[6] = {9 * kHS + c, 9 * kHS + c - 1, 9 * kHS + c - 2,
                                 10 * kHS + c, 10 * kHS + c - 1, 10 * kHS + c - 2};
              seed_edge_tpl(1, u, bL, 6);
            }
            if (c >= 3) {
              const int bR[6] = {9 * kHS + c, 9 * kHS + c - 1, 9 * kHS + c - 2,
                                 10 * kHS + c - 1, 10 * kHS + c - 2, 10 * kHS + c - 3};
              seed_edge_tpl(1, u, bR, 6);
            }
          }
        }
      }
    }

    // Row 2 (Top) & Row 8 (Bottom) 2-gap1 group Ziggurats (|C| <= 6, exact 98/98 oracle-certified!)
    if (cfg.max_carrier >= 6) {
      for (int c = 0; c <= kHS - 3 && !done; ++c) {
        if (tb[2 * kHS + c] == 1 && tb[2 * kHS + c + 2] == 1) {
          const int u = sq_to_v[2 * kHS + c];
          if (u >= 2 && u < n_groups && sq_to_v[2 * kHS + c + 2] == u) {
            const int gL[6] = {kHS + c, kHS + c + 1, kHS + c + 2, c, c + 1, c + 2};
            seed_edge_tpl(0, u, gL, 6);
            if (c <= kHS - 4) {
              const int gR[6] = {kHS + c + 1, kHS + c + 2, kHS + c + 3, c + 1, c + 2, c + 3};
              seed_edge_tpl(0, u, gR, 6);
            }
          }
        }
      }
      for (int c = 2; c < kHS && !done; ++c) {
        if (tb[8 * kHS + c] == 1 && tb[8 * kHS + c - 2] == 1) {
          const int u = sq_to_v[8 * kHS + c];
          if (u >= 2 && u < n_groups && sq_to_v[8 * kHS + c - 2] == u) {
            const int gL[6] = {9 * kHS + c, 9 * kHS + c - 1, 9 * kHS + c - 2,
                               10 * kHS + c, 10 * kHS + c - 1, 10 * kHS + c - 2};
            seed_edge_tpl(1, u, gL, 6);
            if (c >= 3) {
              const int gR[6] = {9 * kHS + c - 1, 9 * kHS + c - 2, 9 * kHS + c - 3,
                                 10 * kHS + c - 1, 10 * kHS + c - 2, 10 * kHS + c - 3};
              seed_edge_tpl(1, u, gR, 6);
            }
          }
        }
      }
    }

    // Row 2 (Top) & Row 8 (Bottom) 1-stone minimal IIIa + Row-3/Row-2 diag-pair edge templates (|C| <= 8)
    if (cfg.max_carrier >= 8) {
      for (int c = 0; c < kHS && !done; ++c) {
        if (tb[2 * kHS + c] == 1) {
          const int u = sq_to_v[2 * kHS + c];
          if (u >= 2 && u < n_groups) {
            if (c >= 1 && c <= kHS - 3) {
              const int tL[8] = {c - 1, c, c + 1, c + 2,
                                 kHS + c - 1, kHS + c, kHS + c + 1, 2 * kHS + c - 1};
              seed_edge_tpl(0, u, tL, 8);
            }
            if (c <= kHS - 4) {
              const int tR[8] = {c, c + 1, c + 2, c + 3,
                                 kHS + c, kHS + c + 1, kHS + c + 2, 2 * kHS + c + 1};
              seed_edge_tpl(0, u, tR, 8);
            }
          }
        }
      }
      for (int c = 0; c < kHS && !done; ++c) {
        if (tb[8 * kHS + c] == 1) {
          const int u = sq_to_v[8 * kHS + c];
          if (u >= 2 && u < n_groups) {
            if (c >= 2 && c <= kHS - 2) {
              const int bL[8] = {10 * kHS + c + 1, 10 * kHS + c, 10 * kHS + c - 1, 10 * kHS + c - 2,
                                 9 * kHS + c + 1, 9 * kHS + c, 9 * kHS + c - 1, 8 * kHS + c + 1};
              seed_edge_tpl(1, u, bL, 8);
            }
            if (c >= 3) {
              const int bR[8] = {10 * kHS + c, 10 * kHS + c - 1, 10 * kHS + c - 2, 10 * kHS + c - 3,
                                 9 * kHS + c, 9 * kHS + c - 1, 9 * kHS + c - 2, 8 * kHS + c - 1};
              seed_edge_tpl(1, u, bR, 8);
            }
          }
        }
      }
      // Row-3/Row-2 same-group diagonal pairs (|C| <= 8, 100% oracle-certified!)
      for (int c = 0; c <= kHS - 4 && !done; ++c) {
        if (tb[3 * kHS + c] == 1 && tb[2 * kHS + c + 2] == 1) {
          const int u = sq_to_v[3 * kHS + c];
          if (u >= 2 && u < n_groups && sq_to_v[2 * kHS + c + 2] == u) {
            const int dR[8] = {2 * kHS + c, 2 * kHS + c + 1,
                               kHS + c + 1, kHS + c + 2, kHS + c + 3, c + 1, c + 2, c + 3};
            seed_edge_tpl(0, u, dR, 8);
          }
        }
      }
      for (int c = 1; c <= kHS - 2 && !done; ++c) {
        if (tb[3 * kHS + c] == 1 && tb[2 * kHS + c - 1] == 1) {
          const int u = sq_to_v[3 * kHS + c];
          if (u >= 2 && u < n_groups && sq_to_v[2 * kHS + c - 1] == u) {
            const int dL[8] = {2 * kHS + c, 2 * kHS + c + 1,
                               kHS + c - 1, kHS + c, kHS + c + 1, c - 1, c, c + 1};
            seed_edge_tpl(0, u, dL, 8);
          }
        }
      }
      for (int c = 3; c < kHS && !done; ++c) {
        if (tb[7 * kHS + c] == 1 && tb[8 * kHS + c - 2] == 1) {
          const int u = sq_to_v[7 * kHS + c];
          if (u >= 2 && u < n_groups && sq_to_v[8 * kHS + c - 2] == u) {
            const int dR[8] = {8 * kHS + c, 8 * kHS + c - 1,
                               9 * kHS + c - 1, 9 * kHS + c - 2, 9 * kHS + c - 3,
                               10 * kHS + c - 1, 10 * kHS + c - 2, 10 * kHS + c - 3};
            seed_edge_tpl(1, u, dR, 8);
          }
        }
      }
      for (int c = 1; c <= kHS - 2 && !done; ++c) {
        if (tb[7 * kHS + c] == 1 && tb[8 * kHS + c + 1] == 1) {
          const int u = sq_to_v[7 * kHS + c];
          if (u >= 2 && u < n_groups && sq_to_v[8 * kHS + c + 1] == u) {
            const int dL[8] = {8 * kHS + c, 8 * kHS + c - 1,
                               9 * kHS + c + 1, 9 * kHS + c, 9 * kHS + c - 1,
                               10 * kHS + c + 1, 10 * kHS + c, 10 * kHS + c - 1};
            seed_edge_tpl(1, u, dL, 8);
          }
        }
      }
    }

    // Row 3 (Top) & Row 7 (Bottom) 2-adjacent-stone group edge templates (|C| <= 10, 100% oracle-certified!)
    if (cfg.max_carrier >= 10) {
      for (int c = 0; c <= kHS - 4 && !done; ++c) {
        if (tb[3 * kHS + c] == 1 && tb[3 * kHS + c + 1] == 1) {
          const int u = sq_to_v[3 * kHS + c];
          if (u >= 2 && u < n_groups) {
            const int rL[10] = {2 * kHS + c, 2 * kHS + c + 1, 2 * kHS + c + 2,
                                kHS + c, kHS + c + 1, kHS + c + 2,
                                c, c + 1, c + 2, c + 3};
            seed_edge_tpl(0, u, rL, 10);
            if (c <= kHS - 5) {
              const int rR[10] = {2 * kHS + c, 2 * kHS + c + 1, 2 * kHS + c + 2,
                                  kHS + c + 1, kHS + c + 2, kHS + c + 3,
                                  c + 1, c + 2, c + 3, c + 4};
              seed_edge_tpl(0, u, rR, 10);
            }
          }
        }
      }
      for (int c = 3; c < kHS && !done; ++c) {
        if (tb[7 * kHS + c] == 1 && tb[7 * kHS + c - 1] == 1) {
          const int u = sq_to_v[7 * kHS + c];
          if (u >= 2 && u < n_groups) {
            const int bL[10] = {8 * kHS + c, 8 * kHS + c - 1, 8 * kHS + c - 2,
                                9 * kHS + c, 9 * kHS + c - 1, 9 * kHS + c - 2,
                                10 * kHS + c, 10 * kHS + c - 1, 10 * kHS + c - 2, 10 * kHS + c - 3};
            seed_edge_tpl(1, u, bL, 10);
            if (c >= 4) {
              const int bR[10] = {8 * kHS + c, 8 * kHS + c - 1, 8 * kHS + c - 2,
                                  9 * kHS + c - 1, 9 * kHS + c - 2, 9 * kHS + c - 3,
                                  10 * kHS + c - 1, 10 * kHS + c - 2, 10 * kHS + c - 3, 10 * kHS + c - 4};
              seed_edge_tpl(1, u, bR, 10);
            }
          }
        }
      }
    }
  }

  // 5) Worklist AND/OR propagation loop (group-priority bucket first, strictly bounded by cfg.max_ops)
  auto expand_pivot = [&](int pivot, int other, const Bit128& c1) {
    const bool pivot_is_group = (pivot < n_groups);
    const int8_t pivot_sq = v_sq[pivot];
    const int8_t other_sq = v_sq[other];
    const int c1_pop = c1.Count();
    const int rem_cap = cfg.max_carrier - c1_pop - (pivot_is_group ? 0 : 1);
    if (rem_cap < 0) return;

    Bit128 mask = ws.vc_nbr[pivot];
    mask.lo &= ~ws.adj_nbr[other].lo;
    mask.hi &= ~ws.adj_nbr[other].hi;
    mask.Clear(other);
    if (!pivot_is_group && other >= n_groups) {
      // All empty-empty 2-bridges are pre-seeded in Step 4b -> ONLY expand to group/edge targets!
      mask &= group_mask;
    }
    while (!mask.Empty() && !done && ops < cfg.max_ops) {
      const int w = mask.FirstBit();
      mask.Clear(w);
      const int8_t w_sq = v_sq[w];
      if (w_sq >= 0 && c1.Test(w_sq)) continue;
      int eff_cap = rem_cap;
      if (pivot_is_group && other >= n_groups && w >= n_groups) {
        eff_cap = std::min(rem_cap, 4 - c1_pop);
        if (eff_cap < 0) continue;
      }
      const VcList& vl = ws.GetVc(ws.PairIdx(pivot, w, V));
      for (int i = 0; i < vl.n && !done; ++i) {
        if (++ops >= cfg.max_ops) return;
        if (int(vl.pop[i]) > eff_cap) continue;
        const Bit128& vcar = vl.car[i];
        if (other_sq >= 0 && vcar.Test(other_sq)) continue;
        if (!c1.Disjoint(vcar)) continue;
        if (pivot_is_group) {
          add_vc(other, w, c1 | vcar);
        } else {
          Bit128 s = c1 | vcar;
          s.Set(pivot_sq);
          add_semi(other, w, s, uint8_t(pivot_sq));
        }
      }
    }
  };

  while ((hi_qh < hi_qt || qh < qt) && !done && ops < cfg.max_ops) {
    const QueueItem qi = (hi_qh < hi_qt) ? ws.hi_queue[hi_qh++] : ws.queue[qh++];
    // Skip if qi.car was superseded by a strictly smaller VC since it was queued
    {
      const VcList& vl = ws.GetVc(ws.PairIdx(qi.u, qi.v, V));
      bool still_valid = false;
      for (int i = 0; i < vl.n; ++i) {
        if (vl.car[i] == qi.car) { still_valid = true; break; }
      }
      if (!still_valid) continue;
    }
    // Expand through `qi.u` and `qi.v` (do NOT pivot through virtual edges T=0 / B=1!)
    if (qi.u >= 2) expand_pivot(qi.u, qi.v, qi.car);
    if (!done && ops < cfg.max_ops && qi.v >= 2) expand_pivot(qi.v, qi.u, qi.car);
  }
  out.ops_used = ops;
}

}  // namespace hs_detail

// Complete Sound H-Search Analysis for side-to-move `b.to_move`.
// Returns:
//   - kHsOppWin   : opponent has a 100% proven full VC (or empty multi-semi intersection)
//   - kHsMeWin    : side-to-move has a 100% proven full VC or 1-move Semi-VC win (`win_move`)
//   - kHsMustPlay : opponent threatens >= 1 Semi-VC; every surviving move MUST lie in `must_play`
//   - kHsNone     : no immediate H-Search proof or threat
inline void AnalyzeHSearch(const HexBoard& b, HSearchResult& out,
                           const HSearchConfig& cfg = HSearchConfig{}) {
  out.status = kHsNone;
  out.win_move = -1;
  out.n_must = 0;
  out.ops_used = 0;
  if (b.winner != 0 || b.n_stones < 2 * cfg.min_stones_player - 1) return;

  const uint8_t me = b.to_move;
  const uint8_t opp = uint8_t(3 - me);

  // 1) Check `opp` first (already has Full VC -> proven loss; or Semi-VCs -> must-play!)
  uint8_t opp_tb[kHN];
  const int opp_stones = vc_detail::ToPlayerTB(b, opp, opp_tb);
  hs_detail::PlayerHsOut opp_out{};
  if (opp_stones >= cfg.min_stones_player) {
    hs_detail::RunPlayerHSearchTB(opp_tb, cfg, /*stop_on_semi=*/false, opp_out);
    out.ops_used += opp_out.ops_used;
    if (opp_out.has_full_vc) {
      out.status = kHsOppWin;
      return;
    }
  }

  // 2) Check `me` (Full VC or Semi-VC -> immediate 100% proven win!)
  uint8_t me_tb[kHN];
  const int me_stones = vc_detail::ToPlayerTB(b, me, me_tb);
  if (me_stones >= cfg.min_stones_player) {
    hs_detail::PlayerHsOut me_out{};
    hs_detail::RunPlayerHSearchTB(me_tb, cfg, /*stop_on_semi=*/true, me_out);
    out.ops_used += me_out.ops_used;
    if (me_out.has_full_vc || me_out.has_semi_vc) {
      const int mv_raw = (me_out.win_move_tb >= 0) ? vc_detail::FromPlayerTB(me_out.win_move_tb, me) : -1;
      if (mv_raw >= 0 && b.cell[mv_raw] == kEmpty) {
        out.status = kHsMeWin;
        out.win_move = mv_raw;
        return;
      }
    }
  }

  // 3) If `opp` had Semi-VCs, extract exact must-play intersection in raw coordinates!
  if (opp_out.has_semi_vc) {
    std::memset(out.must_play, 0, kHN);
    Bit128 m = opp_out.semi_inter;
    int cnt = 0;
    while (!m.Empty()) {
      const int sq_tb = m.FirstBit();
      m.Clear(sq_tb);
      const int sq_raw = vc_detail::FromPlayerTB(sq_tb, opp);
      if (b.cell[sq_raw] == kEmpty) {
        out.must_play[sq_raw] = 1;
        ++cnt;
      }
    }
    if (cnt == 0) {
      out.status = kHsOppWin;
    } else {
      out.n_must = cnt;
      out.status = kHsMustPlay;
    }
  }
}

}  // namespace hexm
