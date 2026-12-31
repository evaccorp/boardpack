#include "engine/net/bridge_rules/rules_shims.h"
#include "engine/net/bridge_rules/rules_c_common.h"

#define K_NOT_A 0xFEFEFEFEFEFEFEFEULL
#define K_NOT_H 0x7F7F7F7F7F7F7F7FULL

static inline uint64_t legal_moves_bb(uint64_t my, uint64_t opp) {
  const uint64_t empty = ~(my | opp);
  uint64_t leg = 0ULL, mo, f;
  // +1 (east)
  mo = opp & K_NOT_A;
  f = mo & ((my & K_NOT_H) << 1);
  f |= mo & ((f & K_NOT_H) << 1);
  f |= mo & ((f & K_NOT_H) << 1);
  f |= mo & ((f & K_NOT_H) << 1);
  f |= mo & ((f & K_NOT_H) << 1);
  f |= mo & ((f & K_NOT_H) << 1);
  leg |= empty & ((f & K_NOT_H) << 1);
  // -1 (west)
  mo = opp & K_NOT_H;
  f = mo & ((my & K_NOT_A) >> 1);
  f |= mo & ((f & K_NOT_A) >> 1);
  f |= mo & ((f & K_NOT_A) >> 1);
  f |= mo & ((f & K_NOT_A) >> 1);
  f |= mo & ((f & K_NOT_A) >> 1);
  f |= mo & ((f & K_NOT_A) >> 1);
  leg |= empty & ((f & K_NOT_A) >> 1);
  // +8 (south)
  mo = opp;
  f = mo & (my << 8);
  f |= mo & (f << 8);
  f |= mo & (f << 8);
  f |= mo & (f << 8);
  f |= mo & (f << 8);
  f |= mo & (f << 8);
  leg |= empty & (f << 8);
  // -8 (north)
  mo = opp;
  f = mo & (my >> 8);
  f |= mo & (f >> 8);
  f |= mo & (f >> 8);
  f |= mo & (f >> 8);
  f |= mo & (f >> 8);
  f |= mo & (f >> 8);
  leg |= empty & (f >> 8);
  // +9 (SE)
  mo = opp & K_NOT_A;
  f = mo & ((my & K_NOT_H) << 9);
  f |= mo & ((f & K_NOT_H) << 9);
  f |= mo & ((f & K_NOT_H) << 9);
  f |= mo & ((f & K_NOT_H) << 9);
  f |= mo & ((f & K_NOT_H) << 9);
  f |= mo & ((f & K_NOT_H) << 9);
  leg |= empty & ((f & K_NOT_H) << 9);
  // +7 (SW)
  mo = opp & K_NOT_H;
  f = mo & ((my & K_NOT_A) << 7);
  f |= mo & ((f & K_NOT_A) << 7);
  f |= mo & ((f & K_NOT_A) << 7);
  f |= mo & ((f & K_NOT_A) << 7);
  f |= mo & ((f & K_NOT_A) << 7);
  f |= mo & ((f & K_NOT_A) << 7);
  leg |= empty & ((f & K_NOT_A) << 7);
  // -7 (NE)
  mo = opp & K_NOT_A;
  f = mo & ((my & K_NOT_H) >> 7);
  f |= mo & ((f & K_NOT_H) >> 7);
  f |= mo & ((f & K_NOT_H) >> 7);
  f |= mo & ((f & K_NOT_H) >> 7);
  f |= mo & ((f & K_NOT_H) >> 7);
  f |= mo & ((f & K_NOT_H) >> 7);
  leg |= empty & ((f & K_NOT_H) >> 7);
  // -9 (NW)
  mo = opp & K_NOT_H;
  f = mo & ((my & K_NOT_A) >> 9);
  f |= mo & ((f & K_NOT_A) >> 9);
  f |= mo & ((f & K_NOT_A) >> 9);
  f |= mo & ((f & K_NOT_A) >> 9);
  f |= mo & ((f & K_NOT_A) >> 9);
  f |= mo & ((f & K_NOT_A) >> 9);
  leg |= empty & ((f & K_NOT_A) >> 9);
  return leg;
}

static inline uint64_t flips_bb(uint64_t my, uint64_t opp, int sq) {
  if ((unsigned)sq >= 64u) return 0ULL;
  const uint64_t p = 1ULL << sq;
  if ((my | opp) & p) return 0ULL;
  uint64_t flips = 0ULL, mo, f;

  mo = opp & K_NOT_A;
  f = mo & ((p & K_NOT_H) << 1);
  f |= mo & ((f & K_NOT_H) << 1);
  f |= mo & ((f & K_NOT_H) << 1);
  f |= mo & ((f & K_NOT_H) << 1);
  f |= mo & ((f & K_NOT_H) << 1);
  f |= mo & ((f & K_NOT_H) << 1);
  if (((f & K_NOT_H) << 1) & my) flips |= f;

  mo = opp & K_NOT_H;
  f = mo & ((p & K_NOT_A) >> 1);
  f |= mo & ((f & K_NOT_A) >> 1);
  f |= mo & ((f & K_NOT_A) >> 1);
  f |= mo & ((f & K_NOT_A) >> 1);
  f |= mo & ((f & K_NOT_A) >> 1);
  f |= mo & ((f & K_NOT_A) >> 1);
  if (((f & K_NOT_A) >> 1) & my) flips |= f;

  mo = opp;
  f = mo & (p << 8);
  f |= mo & (f << 8);
  f |= mo & (f << 8);
  f |= mo & (f << 8);
  f |= mo & (f << 8);
  f |= mo & (f << 8);
  if ((f << 8) & my) flips |= f;

  mo = opp;
  f = mo & (p >> 8);
  f |= mo & (f >> 8);
  f |= mo & (f >> 8);
  f |= mo & (f >> 8);
  f |= mo & (f >> 8);
  f |= mo & (f >> 8);
  if ((f >> 8) & my) flips |= f;

  mo = opp & K_NOT_A;
  f = mo & ((p & K_NOT_H) << 9);
  f |= mo & ((f & K_NOT_H) << 9);
  f |= mo & ((f & K_NOT_H) << 9);
  f |= mo & ((f & K_NOT_H) << 9);
  f |= mo & ((f & K_NOT_H) << 9);
  f |= mo & ((f & K_NOT_H) << 9);
  if (((f & K_NOT_H) << 9) & my) flips |= f;

  mo = opp & K_NOT_H;
  f = mo & ((p & K_NOT_A) << 7);
  f |= mo & ((f & K_NOT_A) << 7);
  f |= mo & ((f & K_NOT_A) << 7);
  f |= mo & ((f & K_NOT_A) << 7);
  f |= mo & ((f & K_NOT_A) << 7);
  f |= mo & ((f & K_NOT_A) << 7);
  if (((f & K_NOT_A) << 7) & my) flips |= f;

  mo = opp & K_NOT_A;
  f = mo & ((p & K_NOT_H) >> 7);
  f |= mo & ((f & K_NOT_H) >> 7);
  f |= mo & ((f & K_NOT_H) >> 7);
  f |= mo & ((f & K_NOT_H) >> 7);
  f |= mo & ((f & K_NOT_H) >> 7);
  f |= mo & ((f & K_NOT_H) >> 7);
  if (((f & K_NOT_H) >> 7) & my) flips |= f;

  mo = opp & K_NOT_H;
  f = mo & ((p & K_NOT_A) >> 9);
  f |= mo & ((f & K_NOT_A) >> 9);
  f |= mo & ((f & K_NOT_A) >> 9);
  f |= mo & ((f & K_NOT_A) >> 9);
  f |= mo & ((f & K_NOT_A) >> 9);
  f |= mo & ((f & K_NOT_A) >> 9);
  if (((f & K_NOT_A) >> 9) & my) flips |= f;

  return flips;
}

void bp_rule_othello_reset(BpOthelloState* st) {
  st->black = (1ULL << 28) | (1ULL << 35);
  st->white = (1ULL << 27) | (1ULL << 36);
  st->turn = 1;
  st->hist_ply = 0;
}

int bp_rule_othello_status(const BpOthelloState* st, int* out_terminal,
                           int* out_winner, int* out_auto_pass,
                           int* out_black_cnt, int* out_white_cnt) {
  const uint64_t my = (st->turn == 1) ? st->black : st->white;
  const uint64_t opp = (st->turn == 1) ? st->white : st->black;
  const uint64_t leg = legal_moves_bb(my, opp);
  const uint64_t opp_leg = legal_moves_bb(opp, my);
  const int bc = bp_c_popcnt64(st->black);
  const int wc = bp_c_popcnt64(st->white);
  const int term = (leg == 0ULL && opp_leg == 0ULL) ? 1 : 0;
  int win = 0;
  if (term) {
    if (bc > wc) win = 1;
    else if (wc > bc) win = 2;
  }
  if (out_terminal) *out_terminal = term;
  if (out_winner) *out_winner = win;
  if (out_auto_pass) *out_auto_pass = (!term && leg == 0ULL) ? 1 : 0;
  if (out_black_cnt) *out_black_cnt = bc;
  if (out_white_cnt) *out_white_cnt = wc;
  return term;
}

int bp_rule_othello_legal_moves(const BpOthelloState* st, int32_t* out_moves) {
  const uint64_t my = (st->turn == 1) ? st->black : st->white;
  const uint64_t opp = (st->turn == 1) ? st->white : st->black;
  const uint64_t leg = legal_moves_bb(my, opp);
  if (leg == 0ULL) {
    const uint64_t opp_leg = legal_moves_bb(opp, my);
    if (opp_leg == 0ULL) return 0;
    out_moves[0] = -1;
    return 1;
  }
  int n = 0;
  for (int sq = 0; sq < 64; ++sq) {
    if ((leg >> sq) & 1ULL) out_moves[n++] = sq;
  }
  return n;
}

int bp_rule_othello_is_legal(const BpOthelloState* st, int32_t mv) {
  const uint64_t my = (st->turn == 1) ? st->black : st->white;
  const uint64_t opp = (st->turn == 1) ? st->white : st->black;
  if (mv == -1) {
    return (legal_moves_bb(my, opp) == 0ULL &&
            legal_moves_bb(opp, my) != 0ULL)
               ? 1
               : 0;
  }
  if (mv < 0 || mv >= 64) return 0;
  return flips_bb(my, opp, (int)mv) != 0ULL ? 1 : 0;
}

int bp_rule_othello_apply(BpOthelloState* st, int32_t mv) {
  const uint64_t my = (st->turn == 1) ? st->black : st->white;
  const uint64_t opp = (st->turn == 1) ? st->white : st->black;
  if (mv == -1) {
    if (legal_moves_bb(my, opp) != 0ULL || legal_moves_bb(opp, my) == 0ULL) {
      return 0;
    }
    st->turn = 3 - st->turn;
    st->hist_ply += 1;
    return 1;
  }
  if (mv < 0 || mv >= 64) return 0;
  const uint64_t fl = flips_bb(my, opp, (int)mv);
  if (fl == 0ULL) return 0;
  const uint64_t n_my = my | (1ULL << mv) | fl;
  const uint64_t n_opp = opp & ~fl;
  if (st->turn == 1) {
    st->black = n_my;
    st->white = n_opp;
  } else {
    st->white = n_my;
    st->black = n_opp;
  }
  st->turn = 3 - st->turn;
  st->hist_ply += 1;
  return 1;
}

uint64_t bp_rule_othello_hash(const BpOthelloState* st) {
  uint64_t h = bp_c_mix64(st->black ^ 0xA17C9B5E3F12D409ULL);
  h ^= bp_c_mix64(st->white + 0x517CC1B727220A95ULL);
  h = bp_c_mix64(h ^ ((uint64_t)(uint32_t)st->turn & 0xFFULL) ^
                 (((uint64_t)(uint32_t)st->hist_ply & 0xFFFFULL) << 16));
  return h;
}
