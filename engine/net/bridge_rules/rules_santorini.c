#include "engine/net/bridge_rules/rules_shims.h"
#include "engine/net/bridge_rules/rules_c_common.h"

#define SAN_N 5
#define SAN_CELLS 25
#define SAN_NO_BUILD 31u
#define SAN_MAX_LEGAL 160

#define MV_IS_STEP(m) (((m) >> 15) & 1u)
#define MV_SETUP(sq) ((uint32_t)(sq) & 31u)
#define MV_STEP(f, t, b)                                     \
  (0x8000u | ((uint32_t)(f) & 31u) | (((uint32_t)(t) & 31u) << 5) | \
   (((uint32_t)(b) & 31u) << 10))
#define MV_FR(m) ((int)((m) & 31u))
#define MV_TO(m) ((int)(((m) >> 5) & 31u))
#define MV_BLD(m) ((int)(((m) >> 10) & 31u))

static inline uint32_t san_occ_mask(const BpSantoriniState* s) {
  uint32_t m = 0u;
  for (int p = 0; p < 2; ++p)
    for (int w = 0; w < 2; ++w)
      if (s->workers[p][w] >= 0) m |= (1u << (uint32_t)s->workers[p][w]);
  return m;
}

static inline uint32_t san_adj_mask(int sq) {
  int r = sq / SAN_N, c = sq % SAN_N;
  uint32_t m = 0u;
  for (int dr = -1; dr <= 1; ++dr) {
    int nr = r + dr;
    if (nr < 0 || nr >= SAN_N) continue;
    for (int dc = -1; dc <= 1; ++dc) {
      if (dr == 0 && dc == 0) continue;
      int nc = c + dc;
      if (nc < 0 || nc >= SAN_N) continue;
      m |= (1u << (uint32_t)(nr * SAN_N + nc));
    }
  }
  return m;
}

static uint32_t san_l3_threat_mask(const BpSantoriniState* s, int p_idx) {
  if (s->ply < 4 || s->winner != 0) return 0u;
  uint32_t occ = san_occ_mask(s);
  uint32_t thr = 0u;
  for (int w = 0; w < 2; ++w) {
    int fr = s->workers[p_idx][w];
    if (fr < 0 || s->level[fr] < 2) continue;
    uint32_t nb = san_adj_mask(fr) & ~occ;
    while (nb) {
      int to = bp_c_ctz64((uint64_t)nb);
      nb &= nb - 1u;
      if (s->level[to] == 3) thr |= (1u << (uint32_t)to);
    }
  }
  return thr;
}

static int san_has_any_move(const BpSantoriniState* s) {
  if (s->winner != 0) return 0;
  if (s->ply < 4) return 1;
  uint32_t occ = san_occ_mask(s);
  int me = (int)s->turn - 1;
  for (int w = 0; w < 2; ++w) {
    int fr = s->workers[me][w];
    if (fr < 0) continue;
    int max_h = (int)s->level[fr] + 1;
    uint32_t nb = san_adj_mask(fr) & ~occ;
    while (nb) {
      int to = bp_c_ctz64((uint64_t)nb);
      nb &= nb - 1u;
      int ht = (int)s->level[to];
      if (ht >= 4 || ht > max_h) continue;
      if (ht == 3) return 1;
      uint32_t occ2 = (occ & ~(1u << (uint32_t)fr)) | (1u << (uint32_t)to);
      uint32_t bnb = san_adj_mask(to) & ~occ2;
      while (bnb) {
        int bld = bp_c_ctz64((uint64_t)bnb);
        bnb &= bnb - 1u;
        if (s->level[bld] < 4) return 1;
      }
    }
  }
  return 0;
}

void bp_rule_santorini_reset(BpSantoriniState* s) {
  bp_c_zero(s, sizeof(*s));
  s->workers[0][0] = -1;
  s->workers[0][1] = -1;
  s->workers[1][0] = -1;
  s->workers[1][1] = -1;
  s->turn = 1;
  s->last_from = -1;
  s->last_to = -1;
  s->last_bld = -1;
}

int bp_rule_santorini_status(const BpSantoriniState* s, int* out_terminal,
                             int* out_winner, int* out_win_type,
                             uint32_t* out_threat_mask) {
  int term = 0;
  if (s->winner != 0 || s->ply >= 220 || (s->ply >= 4 && !san_has_any_move(s)))
    term = 1;
  int w_out = (int)s->winner;
  int wt_out = (int)s->win_type;
  if (term && w_out == 0 && s->ply < 220) {
    w_out = (int)(3 - s->turn);
    wt_out = 2;
  }
  int op = 2 - (int)s->turn;
  uint32_t thr = (!term && s->ply >= 4) ? san_l3_threat_mask(s, op) : 0u;
  if (out_terminal) *out_terminal = term;
  if (out_winner) *out_winner = w_out;
  if (out_win_type) *out_win_type = wt_out;
  if (out_threat_mask) *out_threat_mask = thr;
  return term;
}

static int san_gen_moves_u32(const BpSantoriniState* s, uint32_t* out_moves) {
  if (s->winner != 0 || s->ply >= 220) return 0;
  uint32_t occ = san_occ_mask(s);
  int n = 0;

  if (s->ply < 4) {
    static const uint8_t order[25] = {12, 6,  7,  8,  11, 13, 16, 17, 18,
                                      1,  2,  3,  5,  9,  10, 14, 15, 19,
                                      21, 22, 23, 0,  4,  20, 24};
    for (int i = 0; i < 25; ++i) {
      int sq = order[i];
      if (!(occ & (1u << (uint32_t)sq))) out_moves[n++] = MV_SETUP(sq);
    }
    return n;
  }

  int me = (int)s->turn - 1;
  for (int w = 0; w < 2; ++w) {
    int fr = s->workers[me][w];
    if (fr < 0) continue;
    int max_h = (int)s->level[fr] + 1;
    uint32_t nb = san_adj_mask(fr) & ~occ;
    while (nb) {
      int to = bp_c_ctz64((uint64_t)nb);
      nb &= nb - 1u;
      int ht = (int)s->level[to];
      if (ht >= 4 || ht > max_h) continue;
      if (ht == 3) {
        if (n < SAN_MAX_LEGAL) out_moves[n++] = MV_STEP(fr, to, SAN_NO_BUILD);
        continue;
      }
      uint32_t occ2 = (occ & ~(1u << (uint32_t)fr)) | (1u << (uint32_t)to);
      uint32_t bnb = san_adj_mask(to) & ~occ2;
      while (bnb) {
        int bld = bp_c_ctz64((uint64_t)bnb);
        bnb &= bnb - 1u;
        if (s->level[bld] < 4 && n < SAN_MAX_LEGAL) {
          out_moves[n++] = MV_STEP(fr, to, bld);
        }
      }
    }
  }
  return n;
}

static int san_apply_u32(BpSantoriniState* s, uint32_t mv) {
  if (s->winner != 0 || s->ply >= 220) return 0;
  uint32_t occ = san_occ_mask(s);
  int me = (int)s->turn - 1;

  if (s->ply < 4) {
    if (mv >= (uint32_t)SAN_CELLS) return 0;
    int sq = (int)mv;
    if (occ & (1u << (uint32_t)sq)) return 0;
    int slot = (s->workers[me][0] < 0) ? 0 : 1;
    s->workers[me][slot] = (int8_t)sq;
    s->last_from = -1;
    s->last_to = (int8_t)sq;
    s->last_bld = -1;
    s->ply += 1;
    s->turn = (uint8_t)(3 - s->turn);
    return 1;
  }

  if ((mv & ~0xFFFFu) != 0u || !MV_IS_STEP(mv)) return 0;
  int fr = MV_FR(mv), to = MV_TO(mv), bld = MV_BLD(mv);
  if (fr < 0 || fr >= SAN_CELLS || to < 0 || to >= SAN_CELLS) return 0;
  int w_idx =
      (s->workers[me][0] == fr) ? 0 : ((s->workers[me][1] == fr) ? 1 : -1);
  if (w_idx < 0) return 0;
  if (occ & (1u << (uint32_t)to)) return 0;
  if (!(san_adj_mask(fr) & (1u << (uint32_t)to))) return 0;
  if (s->level[to] >= 4 || (int)s->level[to] > (int)s->level[fr] + 1) return 0;

  if (s->level[to] == 3) {
    if (bld != (int)SAN_NO_BUILD) return 0;
    s->workers[me][w_idx] = (int8_t)to;
    s->last_from = (int8_t)fr;
    s->last_to = (int8_t)to;
    s->last_bld = -1;
    s->winner = s->turn;
    s->win_type = 1;
    s->ply += 1;
    s->turn = (uint8_t)(3 - s->turn);
    return 1;
  }

  if (bld < 0 || bld >= SAN_CELLS || bld == to) return 0;
  uint32_t occ2 = (occ & ~(1u << (uint32_t)fr)) | (1u << (uint32_t)to);
  if (occ2 & (1u << (uint32_t)bld)) return 0;
  if (!(san_adj_mask(to) & (1u << (uint32_t)bld))) return 0;
  if (s->level[bld] >= 4) return 0;

  s->workers[me][w_idx] = (int8_t)to;
  s->level[bld] = (uint8_t)(s->level[bld] + 1);
  s->last_from = (int8_t)fr;
  s->last_to = (int8_t)to;
  s->last_bld = (int8_t)bld;
  s->ply += 1;
  s->turn = (uint8_t)(3 - s->turn);

  if (!san_has_any_move(s)) {
    s->winner = (uint8_t)(3 - s->turn);
    s->win_type = 2;
  }
  return 1;
}

int bp_rule_santorini_legal_moves(const BpSantoriniState* s,
                                  int32_t* out_moves) {
  uint32_t mvs[SAN_MAX_LEGAL];
  int nm = san_gen_moves_u32(s, mvs);
  for (int i = 0; i < nm; ++i) out_moves[i] = (int32_t)mvs[i];
  return nm;
}

int bp_rule_santorini_is_legal(const BpSantoriniState* s, int32_t mv) {
  if (mv < 0 || mv > 0xFFFF) return 0;
  BpSantoriniState cp = *s;
  return san_apply_u32(&cp, (uint32_t)mv);
}

int bp_rule_santorini_apply(BpSantoriniState* s, int32_t mv) {
  if (mv < 0 || mv > 0xFFFF) return 0;
  return san_apply_u32(s, (uint32_t)mv);
}

uint64_t bp_rule_santorini_hash(const BpSantoriniState* s) {
  uint64_t gh = bp_c_mix64((uint64_t)s->turn ^
                           ((uint64_t)(s->ply < 4 ? s->ply : 4) << 8));
  for (int i = 0; i < SAN_CELLS; ++i) {
    if (s->level[i]) {
      gh ^= bp_c_mix64((uint64_t)(i * 7 + s->level[i]) +
                       0x9E3779B97F4A7C15ULL);
    }
  }
  for (int p = 0; p < 2; ++p) {
    int a = s->workers[p][0], b = s->workers[p][1];
    if (a > b) {
      int t = a;
      a = b;
      b = t;
    }
    gh ^= bp_c_mix64(
        (uint64_t)((p + 1) * 1024 + (a + 2) * 32 + (b + 2)) +
        0x517CC1B727220A95ULL);
  }
  return bp_c_mix64(gh ^ ((uint64_t)s->ply * 0x9E3779B97F4A7C15ULL));
}
