#include "engine/net/bridge_rules/rules_shims.h"
#include "engine/net/bridge_rules/rules_c_common.h"

#define TAK_N 5
#define TAK_CELLS 25
#define TAK_INIT_ST 21
#define TAK_INIT_CAP 1
#define TAK_MAX_STACK 43
#define TAK_MAX_LEGAL 640

#define PT_FLAT 0u
#define PT_WALL 1u
#define PT_CAP 2u

#define MV_IS_SLIDE(m) (((m) >> 24) & 1u)
#define MV_PLACE(sq, pt) ((uint32_t)(((sq) & 31u) | (((pt) & 3u) << 16)))
#define MV_PLACE_SQ(m) ((int)((m) & 31u))
#define MV_PLACE_PT(m) ((uint8_t)(((m) >> 16) & 3u))

#define MV_SLIDE(fr, dir, cnt, dmask)                                  \
  ((uint32_t)((1u << 24) | ((fr) & 31u) | (((dir) & 3u) << 5) |        \
              (((cnt) & 7u) << 7) | (((dmask) & 0xFFFu) << 10)))
#define MV_SL_FR(m) ((int)((m) & 31u))
#define MV_SL_DIR(m) ((int)(((m) >> 5) & 3u))
#define MV_SL_CNT(m) ((int)(((m) >> 7) & 7u))
#define MV_SL_DMASK(m) ((uint32_t)(((m) >> 10) & 0xFFFu))

static const int TAK_DR[4] = {-1, 0, 1, 0};  // N, E, S, W
static const int TAK_DC[4] = {0, 1, 0, -1};

typedef struct {
  uint8_t steps;
  uint16_t dmask;
} TakComp;

static TakComp g_comps[6][16];
static int g_ncomps[6];
static int g_tak_inited = 0;

void bp_rule_tak_init_tables(void) {
  if (g_tak_inited) return;
  for (int cnt = 1; cnt <= 5; ++cnt) {
    int n = 0;
    g_comps[cnt][n].steps = 1;
    g_comps[cnt][n].dmask = (uint16_t)cnt;
    ++n;
    for (int a = 1; a < cnt; ++a) {
      int b = cnt - a;
      g_comps[cnt][n].steps = 2;
      g_comps[cnt][n].dmask = (uint16_t)(a | (b << 3));
      ++n;
    }
    for (int a = 1; a < cnt; ++a) {
      for (int b = 1; a + b < cnt; ++b) {
        int c = cnt - a - b;
        g_comps[cnt][n].steps = 3;
        g_comps[cnt][n].dmask = (uint16_t)(a | (b << 3) | (c << 6));
        ++n;
      }
    }
    for (int a = 1; a < cnt; ++a) {
      for (int b = 1; a + b < cnt; ++b) {
        for (int c = 1; a + b + c < cnt; ++c) {
          int d = cnt - a - b - c;
          g_comps[cnt][n].steps = 4;
          g_comps[cnt][n].dmask =
              (uint16_t)(a | (b << 3) | (c << 6) | (d << 9));
          ++n;
        }
      }
    }
    g_ncomps[cnt] = n;
  }
  g_tak_inited = 1;
}

static inline uint8_t tak_top_col(const BpTakState* s, int sq) {
  return (uint8_t)((s->stack[sq] >> (s->height[sq] - 1)) & 1ULL);
}

static inline uint32_t tak_road_mask_for(const BpTakState* s, uint8_t col) {
  uint32_t m = 0u;
  for (int sq = 0; sq < TAK_CELLS; ++sq) {
    if (s->height[sq] > 0 && tak_top_col(s, sq) == col &&
        s->top_pt[sq] != PT_WALL) {
      m |= (1u << sq);
    }
  }
  return m;
}

static int tak_check_road(uint32_t m) {
  const uint32_t ROW0 = 0x000001Fu, ROW4 = 0x1F00000u;
  const uint32_t NOT_C0 = 0x1EF7BDEu;
  const uint32_t NOT_C4 = 0x0F7BDEFu;
  uint32_t vis = m & ROW0;
  if (vis) {
    for (;;) {
      uint32_t nxt = vis | ((vis << 5) & m) | ((vis >> 5) & m) |
                     (((vis & NOT_C4) << 1) & m) | (((vis & NOT_C0) >> 1) & m);
      if (nxt == vis) break;
      vis = nxt;
    }
    if (vis & ROW4) return 1;
  }
  const uint32_t COL0 = 0x0108421u, COL4 = 0x1084210u;
  vis = m & COL0;
  if (vis) {
    for (;;) {
      uint32_t nxt = vis | ((vis << 5) & m) | ((vis >> 5) & m) |
                     (((vis & NOT_C4) << 1) & m) | (((vis & NOT_C0) >> 1) & m);
      if (nxt == vis) break;
      vis = nxt;
    }
    if (vis & COL4) return 1;
  }
  return 0;
}

void bp_rule_tak_count_flats(const BpTakState* s, int* out_f0, int* out_f1) {
  int c0 = 0, c1 = 0;
  for (int sq = 0; sq < TAK_CELLS; ++sq) {
    if (s->height[sq] > 0 && s->top_pt[sq] == PT_FLAT) {
      if (tak_top_col(s, sq) == 0)
        ++c0;
      else
        ++c1;
    }
  }
  if (out_f0) *out_f0 = c0;
  if (out_f1) *out_f1 = c1;
}

static void tak_update_terminal(BpTakState* s, uint8_t mover) {
  uint8_t opp = (uint8_t)(1 - mover);
  int r_mover = tak_check_road(tak_road_mask_for(s, mover));
  int r_opp = tak_check_road(tak_road_mask_for(s, opp));
  if (r_mover) {
    s->winner = (uint8_t)(mover + 1);
    s->win_type = 1;
    return;
  }
  if (r_opp) {
    s->winner = (uint8_t)(opp + 1);
    s->win_type = 1;
    return;
  }
  int full = 1;
  for (int sq = 0; sq < TAK_CELLS; ++sq) {
    if (s->height[sq] == 0) {
      full = 0;
      break;
    }
  }
  int out0 = (s->stones[0] == 0 && s->caps[0] == 0);
  int out1 = (s->stones[1] == 0 && s->caps[1] == 0);
  if (full || out0 || out1 || s->ply >= 240) {
    int f0 = 0, f1 = 0;
    bp_rule_tak_count_flats(s, &f0, &f1);
    if (f0 > f1) {
      s->winner = 1;
      s->win_type = 2;
    } else if (f1 > f0) {
      s->winner = 2;
      s->win_type = 2;
    } else {
      s->winner = 3;
      s->win_type = 3;
    }
  }
}

void bp_rule_tak_reset(BpTakState* s) {
  bp_rule_tak_init_tables();
  bp_c_zero(s, sizeof(*s));
  s->stones[0] = TAK_INIT_ST;
  s->stones[1] = TAK_INIT_ST;
  s->caps[0] = TAK_INIT_CAP;
  s->caps[1] = TAK_INIT_CAP;
  s->turn = 0;
  s->last_fr = -1;
  s->last_to = -1;
}

static int tak_slide_legal(const BpTakState* s, int fr, int dir, int cnt,
                           uint32_t dmask) {
  if (fr < 0 || fr >= TAK_CELLS || dir < 0 || dir >= 4) return 0;
  int h = s->height[fr];
  if (h <= 0 || tak_top_col(s, fr) != s->turn) return 0;
  if (cnt < 1 || cnt > 5 || cnt > h) return 0;
  int r = fr / TAK_N, c = fr % TAK_N;
  int dr = TAK_DR[dir], dc = TAK_DC[dir];
  int rem = cnt;
  uint8_t top_is_cap = (s->top_pt[fr] == PT_CAP);

  int step = 0;
  for (; step < 4 && rem > 0; ++step) {
    int drop = (int)((dmask >> (step * 3)) & 7u);
    if (drop <= 0 || drop > rem) return 0;
    r += dr;
    c += dc;
    if (r < 0 || r >= TAK_N || c < 0 || c >= TAK_N) return 0;
    int sq = r * TAK_N + c;
    rem -= drop;
    if (s->height[sq] > 0) {
      if (s->height[sq] + drop > TAK_MAX_STACK) return 0;
      uint8_t tpt = s->top_pt[sq];
      if (tpt == PT_CAP) return 0;
      if (tpt == PT_WALL) {
        if (!(top_is_cap && rem == 0 && drop == 1)) return 0;
      }
    }
  }
  if (rem != 0) return 0;
  if (step < 4 && (dmask >> (step * 3)) != 0u) return 0;
  return 1;
}

static int tak_gen_moves_u32(const BpTakState* s, uint32_t* out_moves) {
  bp_rule_tak_init_tables();
  if (s->winner != 0) return 0;
  int n = 0;

  if (s->ply < 2) {
    for (int sq = 0; sq < TAK_CELLS; ++sq) {
      if (s->height[sq] == 0) out_moves[n++] = MV_PLACE(sq, PT_FLAT);
    }
    return n;
  }

  uint8_t me = s->turn;
  int has_st = s->stones[me] > 0;
  int has_cp = s->caps[me] > 0;
  for (int sq = 0; sq < TAK_CELLS; ++sq) {
    if (s->height[sq] != 0) continue;
    if (has_st && n < TAK_MAX_LEGAL) out_moves[n++] = MV_PLACE(sq, PT_FLAT);
    if (has_cp && n < TAK_MAX_LEGAL) out_moves[n++] = MV_PLACE(sq, PT_CAP);
    if (has_st && n < TAK_MAX_LEGAL) out_moves[n++] = MV_PLACE(sq, PT_WALL);
  }

  for (int fr = 0; fr < TAK_CELLS; ++fr) {
    int h = s->height[fr];
    if (h <= 0 || tak_top_col(s, fr) != me) continue;
    int max_c = h < 5 ? h : 5;
    int fr_r = fr / TAK_N, fr_c = fr % TAK_N;
    for (int dir = 0; dir < 4; ++dir) {
      int max_dist = (dir == 0)   ? fr_r
                     : (dir == 1) ? (TAK_N - 1 - fr_c)
                     : (dir == 2) ? (TAK_N - 1 - fr_r)
                                  : fr_c;
      if (max_dist <= 0) continue;
      for (int cnt = 1; cnt <= max_c; ++cnt) {
        int nc = g_ncomps[cnt];
        for (int ci = 0; ci < nc; ++ci) {
          if (g_comps[cnt][ci].steps > max_dist) continue;
          uint16_t dm = g_comps[cnt][ci].dmask;
          if (tak_slide_legal(s, fr, dir, cnt, dm)) {
            if (n < TAK_MAX_LEGAL) out_moves[n++] = MV_SLIDE(fr, dir, cnt, dm);
          }
        }
      }
    }
  }
  return n;
}

static int tak_apply_u32(BpTakState* s, uint32_t mv) {
  bp_rule_tak_init_tables();
  if (s->winner != 0) return 0;
  uint8_t mover = s->turn;

  if (!MV_IS_SLIDE(mv)) {
    if ((mv & ~0x0003001Fu) != 0u) return 0;
    int sq = MV_PLACE_SQ(mv);
    uint8_t pt = MV_PLACE_PT(mv);
    if (sq < 0 || sq >= TAK_CELLS || s->height[sq] != 0) return 0;
    if (s->ply < 2) {
      if (pt != PT_FLAT) return 0;
      uint8_t placed_col = (uint8_t)(1 - mover);
      if (s->stones[placed_col] == 0) return 0;
      s->stones[placed_col] -= 1;
      s->stack[sq] = (uint64_t)placed_col;
      s->height[sq] = 1;
      s->top_pt[sq] = PT_FLAT;
    } else {
      if (pt == PT_CAP) {
        if (s->caps[mover] == 0) return 0;
        s->caps[mover] -= 1;
      } else if (pt == PT_FLAT || pt == PT_WALL) {
        if (s->stones[mover] == 0) return 0;
        s->stones[mover] -= 1;
      } else {
        return 0;
      }
      s->stack[sq] = (uint64_t)mover;
      s->height[sq] = 1;
      s->top_pt[sq] = pt;
    }
    s->last_fr = (int8_t)sq;
    s->last_to = (int8_t)sq;
  } else {
    if (s->ply < 2 || (mv & ~0x013FFFFFu) != 0u) return 0;
    int fr = MV_SL_FR(mv), dir = MV_SL_DIR(mv), cnt = MV_SL_CNT(mv);
    uint32_t dmask = MV_SL_DMASK(mv);
    if (!tak_slide_legal(s, fr, dir, cnt, dmask)) return 0;

    int h = s->height[fr];
    uint64_t carried = s->stack[fr] >> (h - cnt);
    uint8_t carried_top_pt = s->top_pt[fr];
    s->height[fr] = (uint8_t)(h - cnt);
    if (s->height[fr] == 0) {
      s->stack[fr] = 0ULL;
      s->top_pt[fr] = PT_FLAT;
    } else {
      s->stack[fr] &= (1ULL << s->height[fr]) - 1ULL;
      s->top_pt[fr] = PT_FLAT;
    }

    int r = fr / TAK_N, c = fr % TAK_N;
    int dr = TAK_DR[dir], dc = TAK_DC[dir];
    int rem = cnt, shift = 0, last_sq = fr;
    for (int step = 0; step < 4 && rem > 0; ++step) {
      int drop = (int)((dmask >> (step * 3)) & 7u);
      r += dr;
      c += dc;
      int sq = r * TAK_N + c;
      uint64_t chunk = (carried >> shift) & ((1ULL << drop) - 1ULL);
      s->stack[sq] |= (chunk << s->height[sq]);
      s->height[sq] = (uint8_t)(s->height[sq] + drop);
      rem -= drop;
      shift += drop;
      s->top_pt[sq] = (rem == 0) ? carried_top_pt : PT_FLAT;
      last_sq = sq;
    }
    s->last_fr = (int8_t)fr;
    s->last_to = (int8_t)last_sq;
  }

  s->ply += 1;
  tak_update_terminal(s, mover);
  s->turn = (uint8_t)(1 - mover);
  return 1;
}

int bp_rule_tak_under_threat(const BpTakState* s) {
  if (s->winner != 0 || s->ply < 6) return 0;
  BpTakState opp_st = *s;
  opp_st.turn = (uint8_t)(1 - s->turn);
  uint32_t mvs[TAK_MAX_LEGAL];
  int nm = tak_gen_moves_u32(&opp_st, mvs);
  uint8_t want = (uint8_t)(opp_st.turn + 1);
  for (int i = 0; i < nm; ++i) {
    BpTakState nxt = opp_st;
    tak_apply_u32(&nxt, mvs[i]);
    if (nxt.winner == want && nxt.win_type == 1) return 1;
  }
  return 0;
}

int bp_rule_tak_legal_moves(const BpTakState* s, int32_t* out_moves) {
  uint32_t mvs[TAK_MAX_LEGAL];
  int nm = tak_gen_moves_u32(s, mvs);
  for (int i = 0; i < nm; ++i) out_moves[i] = (int32_t)mvs[i];
  return nm;
}

int bp_rule_tak_is_legal(const BpTakState* s, int32_t mv) {
  if (mv < 0 || s->winner != 0) return 0;
  BpTakState cp = *s;
  return tak_apply_u32(&cp, (uint32_t)mv);
}

int bp_rule_tak_apply(BpTakState* s, int32_t mv) {
  if (mv < 0) return 0;
  return tak_apply_u32(s, (uint32_t)mv);
}

uint64_t bp_rule_tak_hash(const BpTakState* s) {
  uint64_t gh = bp_c_mix64((uint64_t)s->turn |
                           ((uint64_t)(s->ply < 2 ? 1 : 0) << 2) |
                           ((uint64_t)s->stones[0] << 8) |
                           ((uint64_t)s->stones[1] << 16));
  for (int sq = 0; sq < TAK_CELLS; ++sq) {
    if (s->height[sq] > 0) {
      uint64_t sh =
          bp_c_mix64(s->stack[sq] ^ ((uint64_t)(sq + 1) * 0x9E3779B97F4A7C15ULL));
      uint64_t meta = ((uint64_t)s->height[sq] << 8) |
                      ((uint64_t)s->top_pt[sq] << 16) | (uint64_t)(sq + 1);
      gh ^= bp_c_mix64(sh ^ meta);
    }
  }
  return bp_c_mix64(gh ^ ((uint64_t)s->ply * 0x9E3779B97F4A7C15ULL));
}
