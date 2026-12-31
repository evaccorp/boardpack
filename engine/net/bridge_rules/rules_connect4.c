#include "engine/net/bridge_rules/rules_shims.h"
#include "engine/net/bridge_rules/rules_c_common.h"

#define C4_R 6
#define C4_C 7
#define C4_N 42

static inline int c4_has_won(uint64_t m) {
  uint64_t y;
  y = m & (m >> 7);
  if (y & (y >> 14)) return 1;  // horizontal
  y = m & (m >> 6);
  if (y & (y >> 12)) return 1;  // diag down-right
  y = m & (m >> 8);
  if (y & (y >> 16)) return 1;  // diag up-right
  y = m & (m >> 1);
  if (y & (y >> 2)) return 1;   // vertical
  return 0;
}

void bp_rule_connect4_reset(BpConnect4State* s) {
  bp_c_zero(s, sizeof(*s));
  s->turn = 1;
  s->last_sq = -1;
}

int bp_rule_connect4_is_terminal(const BpConnect4State* s) {
  return (s->winner != 0 || s->ply >= C4_N) ? 1 : 0;
}

int bp_rule_connect4_legal_moves(const BpConnect4State* s, int32_t* out_moves) {
  if ((s->turn != 1 && s->turn != 2) || bp_rule_connect4_is_terminal(s))
    return 0;
  int n = 0;
  for (int c = 0; c < C4_C; ++c) {
    if (s->height[c] < C4_R) out_moves[n++] = c;
  }
  return n;
}

int bp_rule_connect4_is_legal(const BpConnect4State* s, int32_t mv) {
  if ((s->turn != 1 && s->turn != 2) || bp_rule_connect4_is_terminal(s))
    return 0;
  if (mv < 0 || mv >= C4_C) return 0;
  return s->height[mv] < C4_R ? 1 : 0;
}

int bp_rule_connect4_apply(BpConnect4State* s, int32_t mv) {
  if (!bp_rule_connect4_is_legal(s, mv)) return 0;
  int col = (int)mv;
  int r_bot = (int)s->height[col];
  uint64_t bit = 1ULL << (col * 7 + r_bot);
  int idx = (int)s->turn - 1;
  s->bb[idx] |= bit;
  s->height[col] = (uint8_t)(r_bot + 1);
  s->ply += 1;
  int r_top = (C4_R - 1) - r_bot;
  s->last_sq = (int8_t)(r_top * C4_C + col);
  if (c4_has_won(s->bb[idx])) s->winner = s->turn;
  s->turn = (uint8_t)(3 - s->turn);
  return 1;
}

uint64_t bp_rule_connect4_hash(const BpConnect4State* s) {
  uint64_t gh = bp_c_mix64(s->bb[0] ^ 0xA17C9B5E3F12D409ULL);
  gh ^= bp_c_mix64(s->bb[1] + 0x517CC1B727220A95ULL);
  gh = bp_c_mix64(gh ^ (uint64_t)s->turn);
  return bp_c_mix64(gh ^ ((uint64_t)s->ply * 0x9E3779B97F4A7C15ULL));
}

void bp_rule_connect4_export_board(const BpConnect4State* s,
                                   int32_t* out_cells42) {
  for (int c = 0; c < C4_C; ++c) {
    for (int r_bot = 0; r_bot < C4_R; ++r_bot) {
      uint64_t bit = 1ULL << (c * 7 + r_bot);
      int sq = ((C4_R - 1) - r_bot) * C4_C + c;
      out_cells42[sq] = (s->bb[0] & bit) ? 1 : ((s->bb[1] & bit) ? 2 : 0);
    }
  }
}
