#pragma once
// =============================================================================
// Freestanding Zero-Heap MoveCache Negamax df-pn Endgame Solver for Hex 11x11
// Ported directly from HexODE's hex_dfpn.h (100% sound, zero OS/libc/heap deps!)
// =============================================================================
#include <cstdint>

#include "hex_core.h"
#include "hex_hsearch.h"
#include "hex_vc.h"
#include "hex_zobrist.h"

namespace hexm {

struct DfpnConfig {
  int max_nodes;
  bool use_hsearch;
  int hsearch_max_depth;
  int hsearch_empty;
  int hsearch_max_ops;
  int hsearch_max_car;
  bool use_capture_prune;
  int hsearch_root_car;
  int hsearch_root_ops;
};

static inline DfpnConfig DefaultDfpnConfig() {
  DfpnConfig c;
  c.max_nodes = 16000;
  c.use_hsearch = true;
  c.hsearch_max_depth = 3;
  c.hsearch_empty = 46;
  c.hsearch_max_ops = 16000;
  c.hsearch_max_car = 18;
  c.use_capture_prune = true;
  c.hsearch_root_car = 22;
  c.hsearch_root_ops = 32000;
  return c;
}

enum DfpnOutcome : int { kDfpnUnknown = 0, kDfpnWin = 1, kDfpnLoss = -1 };

struct DfpnResult {
  DfpnOutcome outcome = kDfpnUnknown;
  int win_move = -1;
  int nodes = 0;
  int vc_proofs = 0;
  int hs_proofs = 0;
  int tt_hits = 0;
};

class DfpnSolverWasm {
 public:
  static constexpr uint32_t kInf = 1u << 28;
  static constexpr size_t kTtBits = 15;  // 32,768 buckets x 2 ways = 65,536 entries (~2.1 MB)
  static constexpr size_t kTtBuckets = size_t(1) << kTtBits;
  static constexpr size_t kTtMask = kTtBuckets - 1;
  static constexpr size_t kMoveCacheSize = 1024;
  static constexpr size_t kMoveCacheMask = kMoveCacheSize - 1;

  void EnsureInit() {
    if (!inited_) {
      cfg_ = DefaultDfpnConfig();
      ClearTT();
      inited_ = true;
    }
  }

  void ClearTT() {
    for (size_t i = 0; i < kTtBuckets * 2; ++i) {
      tt_[i].h0 = 0; tt_[i].h1 = 0; tt_[i].phi = 0; tt_[i].delta = 0;
      tt_[i].work = 0; tt_[i].best_move = -1; tt_[i].valid = 0; tt_[i].flags = 0;
    }
    for (size_t i = 0; i < kMoveCacheSize; ++i) mc_[i].valid = 0;
  }

  DfpnResult Solve(const HexBoard& root, int max_nodes = 12000) {
    EnsureInit();
    DfpnResult res{};
    if (root.winner != 0) {
      res.outcome = (root.winner == root.to_move) ? kDfpnWin : kDfpnLoss;
      return res;
    }
    node_limit_ = (max_nodes > 0) ? max_nodes : cfg_.max_nodes;
    nodes_ = 0;
    vc_proofs_ = 0;
    hs_proofs_ = 0;
    tt_hits_ = 0;
    aborted_ = false;

    const Hash128 rh = ComputeBoardHash(root);
    uint32_t phi = 1, delta = 1;
    int best_mv = -1;
    Mid(root, rh, kInf, kInf, 0, phi, delta, best_mv);

    res.nodes = nodes_;
    res.vc_proofs = vc_proofs_;
    res.hs_proofs = hs_proofs_;
    res.tt_hits = tt_hits_;
    if (phi == 0 && best_mv >= 0 && root.Legal(best_mv)) {
      res.outcome = kDfpnWin;
      res.win_move = best_mv;
    } else if (delta == 0) {
      res.outcome = kDfpnLoss;
    } else {
      res.outcome = kDfpnUnknown;
    }
    return res;
  }

 private:
  struct TTEntry {
    uint64_t h0;
    uint64_t h1;
    uint32_t phi;
    uint32_t delta;
    uint32_t work;
    int16_t best_move;
    uint8_t valid;
    uint8_t flags;
  };
  static constexpr uint8_t kFlagNoHsMust = 1u;

  struct MoveCacheEntry {
    uint64_t h0;
    uint64_t h1;
    uint8_t n_moves;
    uint8_t hs_car;
    uint8_t valid;
    uint8_t pad;
    uint8_t moves[kHN];
    uint8_t init_delta[kHN];
  };

  static inline uint32_t AddSat(uint32_t a, uint32_t b) {
    const uint64_t s = uint64_t(a) + uint64_t(b);
    return (s >= kInf) ? kInf : uint32_t(s);
  }

  inline bool ShouldStop() {
    if (aborted_) return true;
    if (nodes_ >= node_limit_) { aborted_ = true; return true; }
    return false;
  }

  inline const TTEntry* LookupTT(const Hash128& h) const {
    const size_t base = (size_t(h.h0) & kTtMask) * 2;
    for (size_t w = 0; w < 2; ++w) {
      const TTEntry& e = tt_[base + w];
      if (e.valid && e.h0 == h.h0 && e.h1 == h.h1) return &e;
    }
    return nullptr;
  }

  inline void StoreTT(const Hash128& h, uint32_t phi, uint32_t delta, int best_mv,
                      uint32_t work, uint8_t flags = 0) {
    const size_t base = (size_t(h.h0) & kTtMask) * 2;
    const bool new_proven = (phi == 0 || delta == 0);
    for (size_t w = 0; w < 2; ++w) {
      TTEntry& e = tt_[base + w];
      if (e.valid && e.h0 == h.h0 && e.h1 == h.h1) {
        const bool old_proven = (e.phi == 0 || e.delta == 0);
        if (old_proven && !new_proven) return;
        e.phi = phi;
        e.delta = delta;
        if (work > e.work) e.work = work;
        if (best_mv >= 0) e.best_move = int16_t(best_mv);
        e.flags |= flags;
        return;
      }
    }
    for (size_t w = 0; w < 2; ++w) {
      TTEntry& e = tt_[base + w];
      if (!e.valid) {
        e = TTEntry{h.h0, h.h1, phi, delta, work, int16_t(best_mv), 1, flags};
        return;
      }
    }
    TTEntry& e0 = tt_[base];
    TTEntry& e1 = tt_[base + 1];
    const bool p0 = (e0.phi == 0 || e0.delta == 0);
    const bool p1 = (e1.phi == 0 || e1.delta == 0);
    size_t victim = 0;
    if (p0 && !p1) victim = 1;
    else if (!p0 && p1) victim = 0;
    else if (p0 && p1 && !new_proven) return;
    else victim = (e0.work <= e1.work) ? 0 : 1;
    tt_[base + victim] = TTEntry{h.h0, h.h1, phi, delta, work, int16_t(best_mv), 1, flags};
  }

  static void ZeroOneBfsEdgeTB(const uint8_t tb[kHN], bool from_top, uint8_t dist[kHN]) {
    constexpr uint8_t kInfD = 200;
    for (int i = 0; i < kHN; ++i) dist[i] = kInfD;
    uint8_t dq[256];
    uint8_t head = 0, tail = 0;
    const int row = from_top ? 0 : (kHS - 1);
    for (int c = 0; c < kHS; ++c) {
      const int sq = row * kHS + c;
      if (tb[sq] == 1) {
        dist[sq] = 0;
        dq[--head] = uint8_t(sq);
      } else if (tb[sq] == 0) {
        dist[sq] = 1;
        dq[tail++] = uint8_t(sq);
      }
    }
    while (head != tail) {
      const int u = dq[head++];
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
          if (tv == 1) dq[--head] = uint8_t(v);
          else dq[tail++] = uint8_t(v);
        }
      }
    }
  }

  int GenerateMoves(const HexBoard& b, int depth, int tt_best_move, bool skip_hs_reentry,
                    uint8_t moves[kHN], uint8_t init_delta[kHN], int& n_moves, int& win_move,
                    uint8_t& out_flags, uint8_t& out_hs_car) {
    win_move = -1;
    n_moves = 0;
    out_flags = skip_hs_reentry ? kFlagNoHsMust : 0;
    out_hs_car = 0;
    if (b.winner != 0) return (b.winner == b.to_move) ? 1 : -1;

    const int w1 = b.FindWinningMove();
    if (w1 >= 0) { win_move = w1; return 1; }

    {
      int inf_wm = -1;
      const int inf_res = CheckInferiorWinLoss(b, inf_wm);
      if (inf_res > 0 && inf_wm >= 0) { ++vc_proofs_; win_move = inf_wm; return 1; }
      if (inf_res < 0) { ++vc_proofs_; return -1; }
    }

    uint8_t cand[kHN];
    bool has_must = false;
    VcResult vr;
    AnalyzeVc(b, vr, /*filter_mustplay=*/true);
    if (vr.status == kVcMeWin && vr.win_move >= 0) {
      ++vc_proofs_;
      win_move = vr.win_move;
      return 1;
    }
    if (vr.status == kVcOppWin) {
      ++vc_proofs_;
      return -1;
    }
    if (vr.status == kVcMustPlay && vr.n_must > 0) {
      for (int i = 0; i < kHN; ++i) cand[i] = vr.must_play[i];
      has_must = true;
    }

    const uint8_t me = b.to_move;
    const uint8_t opp = uint8_t(3 - me);
    uint8_t me_tb[kHN], opp_tb[kHN];
    vc_detail::ToPlayerTB(b, me, me_tb);
    vc_detail::ToPlayerTB(b, opp, opp_tb);
    uint8_t dT[kHN], dB[kHN], dL[kHN], dR[kHN];
    ZeroOneBfsEdgeTB(me_tb, true, dT);
    ZeroOneBfsEdgeTB(me_tb, false, dB);
    ZeroOneBfsEdgeTB(opp_tb, true, dL);
    ZeroOneBfsEdgeTB(opp_tb, false, dR);

    int raw_min_me = 200, raw_min_opp = 200;
    for (int c = 0; c < kHS; ++c) {
      const int dm = int(dT[(kHS - 1) * kHS + c]);
      const int do_ = int(dL[(kHS - 1) * kHS + c]);
      if (dm < raw_min_me) raw_min_me = dm;
      if (do_ < raw_min_opp) raw_min_opp = do_;
    }

    const int n_empty = kHN - int(b.n_stones);
    const int hcar = (depth == 0)
                         ? ((cfg_.hsearch_root_car > cfg_.hsearch_max_car) ? cfg_.hsearch_root_car : cfg_.hsearch_max_car)
                         : cfg_.hsearch_max_car;
    const int max_d_race = (hcar + 3) / 2;
    const bool near_race = (raw_min_me <= max_d_race || raw_min_opp <= max_d_race);
    const bool want_hs =
        cfg_.use_hsearch && (depth == 0 || !skip_hs_reentry) && b.n_stones >= 8 &&
        (depth == 0 || n_empty <= cfg_.hsearch_empty || has_must ||
         (depth <= cfg_.hsearch_max_depth && near_race));
    if (want_hs) {
      HSearchConfig hcfg;
      hcfg.max_carrier = hcar;
      const int ops_root = (cfg_.hsearch_root_ops > cfg_.hsearch_max_ops) ? cfg_.hsearch_root_ops : cfg_.hsearch_max_ops;
      const int ops_small = (cfg_.hsearch_max_ops < 4000) ? cfg_.hsearch_max_ops : 4000;
      hcfg.max_ops = (depth == 0) ? ops_root : ((n_empty <= 44 || has_must) ? cfg_.hsearch_max_ops : ops_small);
      hcfg.use_3or = true;
      hcfg.use_inferior_fill = true;
      out_hs_car = uint8_t(hcar < 255 ? hcar : 255);
      HSearchResult hr;
      AnalyzeHSearch(b, hr, hcfg);
      if (hr.status == kHsMeWin && hr.win_move >= 0) {
        ++hs_proofs_;
        win_move = hr.win_move;
        return 1;
      }
      if (hr.status == kHsOppWin) {
        ++hs_proofs_;
        return -1;
      }
      if (hr.status == kHsMustPlay && hr.n_must > 0) {
        if (!has_must) {
          for (int i = 0; i < kHN; ++i) cand[i] = hr.must_play[i];
          has_must = true;
        } else {
          int inter_cnt = 0;
          for (int sq = 0; sq < kHN; ++sq) {
            cand[sq] = uint8_t(cand[sq] & hr.must_play[sq]);
            inter_cnt += cand[sq];
          }
          if (inter_cnt == 0) {
            ++hs_proofs_;
            return -1;
          }
        }
      } else {
        out_flags |= kFlagNoHsMust;
      }
    }

    if (!has_must) {
      for (int sq = 0; sq < kHN; ++sq) cand[sq] = (b.cell[sq] == kEmpty) ? 1 : 0;
    }

    uint8_t pruned[kHN] = {};
    if (cfg_.use_capture_prune) {
      FindInferiorPrunableCells(b, has_must ? cand : nullptr, pruned);
    }

    for (int sq = 0; sq < kHN; ++sq) {
      if (cand[sq] && !pruned[sq]) moves[n_moves++] = uint8_t(sq);
    }
    if (n_moves == 0) {
      for (int sq = 0; sq < kHN; ++sq) {
        if (cand[sq]) moves[n_moves++] = uint8_t(sq);
      }
      if (n_moves == 0) return -1;
    }

    if (n_moves == 1) {
      init_delta[0] = 1;
      return 0;
    }

    int min_me = 200, min_opp = 200;
    for (int i = 0; i < n_moves; ++i) {
      const int sq = moves[i];
      const int sq_m = (me == kBlack) ? sq : Transpose(sq);
      const int sq_o = (opp == kBlack) ? sq : Transpose(sq);
      const int cm = int(dT[sq_m]) + int(dB[sq_m]) - 1;
      const int co = int(dL[sq_o]) + int(dR[sq_o]) - 1;
      if (cm < min_me) min_me = cm;
      if (co < min_opp) min_opp = co;
    }

    int prio[kHN];
    uint8_t tier_sq[kHN];
    for (int i = 0; i < n_moves; ++i) {
      const int sq = moves[i];
      if (sq == tt_best_move) {
        prio[sq] = -1000000;
        tier_sq[sq] = 1;
        continue;
      }
      const int sq_m = (me == kBlack) ? sq : Transpose(sq);
      const int sq_o = (opp == kBlack) ? sq : Transpose(sq);
      int dm = (int(dT[sq_m]) + int(dB[sq_m]) - 1) - min_me;
      int do_ = (int(dL[sq_o]) + int(dR[sq_o]) - 1) - min_opp;
      if (dm < 0) dm = 0;
      if (do_ < 0) do_ = 0;
      int dr = (sq / kHS) - 5; if (dr < 0) dr = -dr;
      int dc = (sq % kHS) - 5; if (dc < 0) dc = -dc;
      int sc = (dm + do_) * 16 + dr + dc;
      if (dm == 0 && do_ == 0) { sc -= 14; tier_sq[sq] = 1; }
      else if (dm == 0 || do_ == 0) { sc -= 5; tier_sq[sq] = 1; }
      else if (dm + do_ <= 2) { tier_sq[sq] = 2; }
      else { tier_sq[sq] = 3; }
      prio[sq] = sc;
    }

    // Insertion sort (fast for n_moves <= 121, zero stdlib)
    for (int i = 1; i < n_moves; ++i) {
      uint8_t key = moves[i];
      int pk = prio[key];
      int j = i - 1;
      while (j >= 0 && prio[moves[j]] > pk) {
        moves[j + 1] = moves[j];
        --j;
      }
      moves[j + 1] = key;
    }
    for (int i = 0; i < n_moves; ++i) init_delta[i] = tier_sq[moves[i]];
    return 0;
  }

  void Mid(const HexBoard& b, Hash128 h, uint32_t th_phi, uint32_t th_delta, int depth,
           uint32_t& out_phi, uint32_t& out_delta, int& out_best) {
    int tt_best_move = -1;
    bool skip_hs = false;
    if (const TTEntry* te = LookupTT(h)) {
      tt_best_move = te->best_move;
      skip_hs = (te->flags & kFlagNoHsMust) != 0;
      if (te->phi == 0 || te->delta == 0 || te->phi >= th_phi || te->delta >= th_delta) {
        ++tt_hits_;
        out_phi = te->phi;
        out_delta = te->delta;
        out_best = te->best_move;
        return;
      }
    }

    const int start_nodes = nodes_;
    ++nodes_;

    uint8_t moves[kHN], init_delta[kHN];
    int n_moves = 0, win_mv = -1;
    uint8_t node_flags = skip_hs ? kFlagNoHsMust : 0;
    const size_t mc_idx = size_t(h.h0 ^ (h.h1 >> 17)) & kMoveCacheMask;
    MoveCacheEntry& mce = mc_[mc_idx];
    const int req_root_car = (depth == 0 && cfg_.use_hsearch)
                                 ? ((cfg_.hsearch_root_car > cfg_.hsearch_max_car) ? cfg_.hsearch_root_car : cfg_.hsearch_max_car)
                                 : 0;
    bool mc_hit = (mce.valid && mce.h0 == h.h0 && mce.h1 == h.h1 && mce.n_moves > 0 &&
                   (depth > 0 || int(mce.hs_car) >= req_root_car));
    if (mc_hit) {
      n_moves = int(mce.n_moves);
      for (int i = 0; i < n_moves; ++i) {
        moves[i] = mce.moves[i];
        init_delta[i] = mce.init_delta[i];
      }
    } else {
      uint8_t used_hs_car = 0;
      const int term = GenerateMoves(b, depth, tt_best_move, skip_hs, moves, init_delta,
                                     n_moves, win_mv, node_flags, used_hs_car);
      if (term > 0) {
        out_phi = 0; out_delta = kInf; out_best = win_mv;
        StoreTT(h, 0, kInf, win_mv, uint32_t(nodes_ - start_nodes), node_flags);
        return;
      }
      if (term < 0) {
        out_phi = kInf; out_delta = 0; out_best = -1;
        StoreTT(h, kInf, 0, -1, uint32_t(nodes_ - start_nodes), node_flags);
        return;
      }
      mce.h0 = h.h0; mce.h1 = h.h1;
      mce.n_moves = uint8_t(n_moves);
      mce.hs_car = used_hs_car;
      mce.valid = 1;
      for (int i = 0; i < n_moves; ++i) {
        mce.moves[i] = moves[i];
        mce.init_delta[i] = init_delta[i];
      }
    }

    Hash128 ch_hash[kHN];
    uint32_t ch_phi[kHN];
    uint32_t ch_delta[kHN];
    for (int i = 0; i < n_moves; ++i) {
      ch_hash[i] = HashAfterPlay(h, b.to_move, moves[i]);
      if (const TTEntry* te = LookupTT(ch_hash[i])) {
        ch_phi[i] = te->phi;
        ch_delta[i] = te->delta;
      } else {
        ch_phi[i] = 1;
        ch_delta[i] = uint32_t(init_delta[i]);
      }
    }

    while (true) {
      uint32_t min_d = kInf, sec_d = kInf;
      uint32_t sum_p = 0;
      int best_i = 0;
      for (int i = 0; i < n_moves; ++i) {
        const uint32_t cd = ch_delta[i];
        const uint32_t cp = ch_phi[i];
        sum_p = AddSat(sum_p, cp);
        if (cd < min_d || (cd == min_d && cp > ch_phi[best_i])) {
          sec_d = min_d; min_d = cd; best_i = i;
        } else if (cd < sec_d) {
          sec_d = cd;
        }
      }

      out_phi = min_d;
      out_delta = sum_p;
      out_best = int(moves[best_i]);

      if (min_d == 0) {
        out_delta = kInf;
        StoreTT(h, 0, kInf, moves[best_i], uint32_t(nodes_ - start_nodes), node_flags);
        return;
      }
      if (sum_p == 0) {
        out_phi = kInf; out_best = -1;
        StoreTT(h, kInf, 0, -1, uint32_t(nodes_ - start_nodes), node_flags);
        return;
      }
      if (out_phi >= th_phi || out_delta >= th_delta || ShouldStop() || depth >= 110) {
        StoreTT(h, out_phi, out_delta, out_best, uint32_t(nodes_ - start_nodes), node_flags);
        return;
      }

      const uint32_t c_th_phi = (th_delta >= kInf)
                                    ? kInf
                                    : AddSat(th_delta - out_delta, ch_phi[best_i]);
      uint32_t sec_eps = kInf;
      if (sec_d < kInf) {
        uint32_t cand_e = sec_d + (sec_d >> 2) + 1u;
        if (cand_e < sec_d + 1u) cand_e = sec_d + 1u;
        sec_eps = (cand_e < kInf) ? cand_e : kInf;
      }
      const uint32_t c_th_delta = (th_phi < sec_eps) ? th_phi : sec_eps;

      HexBoard child = b;
      child.Play(moves[best_i]);
      int dummy_best = -1;
      Mid(child, ch_hash[best_i], c_th_phi, c_th_delta, depth + 1,
          ch_phi[best_i], ch_delta[best_i], dummy_best);
    }
  }

  DfpnConfig cfg_;
  TTEntry tt_[kTtBuckets * 2];
  MoveCacheEntry mc_[kMoveCacheSize];
  int node_limit_;
  int nodes_;
  int vc_proofs_;
  int hs_proofs_;
  int tt_hits_;
  bool aborted_;
  bool inited_;
};

}  // namespace hexm
