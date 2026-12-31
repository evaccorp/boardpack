// Shared Go rules implementation parameterized by:
//   GO_N        : 9, 13, or 19
//   GO_MAX_PLY  : 200, 340, or 520
//   BP_GO_STATE : BpGo9State, BpGo13State, or BpGo19State
//   BP_GO_FN(x) : bp_rule_go9_##x, bp_rule_go13_##x, or bp_rule_go19_##x

#define GO_PTS (GO_N * GO_N)
#define GO_PASS GO_PTS
#define GO_WORDS ((GO_PTS + 63) / 64)

typedef struct {
  uint64_t w[GO_WORDS];
} gobb;

static inline gobb gobb_zero(void) {
  gobb z;
  for (int i = 0; i < GO_WORDS; ++i) z.w[i] = 0ULL;
  return z;
}
static inline gobb gobb_from_arr(const uint64_t* a) {
  gobb r;
  for (int i = 0; i < GO_WORDS; ++i) r.w[i] = a[i];
  return r;
}
static inline void gobb_to_arr(gobb g, uint64_t* dst) {
  for (int i = 0; i < GO_WORDS; ++i) dst[i] = g.w[i];
}
static inline int gobb_nz(gobb a) {
  uint64_t x = 0ULL;
  for (int i = 0; i < GO_WORDS; ++i) x |= a.w[i];
  return x != 0ULL;
}
static inline int gobb_eq(gobb a, gobb b) {
  uint64_t d = 0ULL;
  for (int i = 0; i < GO_WORDS; ++i) d |= (a.w[i] ^ b.w[i]);
  return d == 0ULL;
}
static inline gobb gobb_or(gobb a, gobb b) {
  gobb r;
  for (int i = 0; i < GO_WORDS; ++i) r.w[i] = a.w[i] | b.w[i];
  return r;
}
static inline gobb gobb_and(gobb a, gobb b) {
  gobb r;
  for (int i = 0; i < GO_WORDS; ++i) r.w[i] = a.w[i] & b.w[i];
  return r;
}
static inline gobb gobb_xor(gobb a, gobb b) {
  gobb r;
  for (int i = 0; i < GO_WORDS; ++i) r.w[i] = a.w[i] ^ b.w[i];
  return r;
}
static inline gobb gobb_andnot(gobb a, gobb b) {
  gobb r;
  for (int i = 0; i < GO_WORDS; ++i) r.w[i] = a.w[i] & ~b.w[i];
  return r;
}
static inline gobb gobb_bit(int sq) {
  gobb r = gobb_zero();
  r.w[sq >> 6] = 1ULL << (sq & 63);
  return r;
}
static inline int gobb_test(gobb a, int sq) {
  return (int)((a.w[sq >> 6] >> (sq & 63)) & 1ULL);
}
static inline void gobb_set(gobb* a, int sq) {
  a->w[sq >> 6] |= 1ULL << (sq & 63);
}
static inline int gobb_pop(gobb a) {
  int c = 0;
  for (int i = 0; i < GO_WORDS; ++i) c += bp_c_popcnt64(a.w[i]);
  return c;
}
static inline int gobb_ctz(gobb a) {
  for (int i = 0; i < GO_WORDS; ++i) {
    if (a.w[i]) return (i << 6) + bp_c_ctz64(a.w[i]);
  }
  return GO_PTS;
}
static inline gobb gobb_shl(gobb a, int s) {
  gobb r;
  int rs = 64 - s;
  r.w[0] = a.w[0] << s;
  for (int i = 1; i < GO_WORDS; ++i)
    r.w[i] = (a.w[i] << s) | (a.w[i - 1] >> rs);
  return r;
}
static inline gobb gobb_shr(gobb a, int s) {
  gobb r;
  int ls = 64 - s;
  for (int i = 0; i < GO_WORDS - 1; ++i)
    r.w[i] = (a.w[i] >> s) | (a.w[i + 1] << ls);
  r.w[GO_WORDS - 1] = a.w[GO_WORDS - 1] >> s;
  return r;
}

static gobb g_board_mask, g_not_c0, g_not_cn;
static int g_go_inited = 0;

void BP_GO_FN(init_tables)(void) {
  if (g_go_inited) return;
  g_board_mask = gobb_zero();
  g_not_c0 = gobb_zero();
  g_not_cn = gobb_zero();
  for (int r = 0; r < GO_N; ++r) {
    for (int c = 0; c < GO_N; ++c) {
      int sq = r * GO_N + c;
      gobb_set(&g_board_mask, sq);
      if (c != 0) gobb_set(&g_not_c0, sq);
      if (c != GO_N - 1) gobb_set(&g_not_cn, sq);
    }
  }
  g_go_inited = 1;
}

static inline gobb go_neighbors(gobb m) {
  gobb n = gobb_shr(m, GO_N);
  gobb s = gobb_and(gobb_shl(m, GO_N), g_board_mask);
  gobb w = gobb_shr(gobb_and(m, g_not_c0), 1);
  gobb e = gobb_shl(gobb_and(m, g_not_cn), 1);
  return gobb_or(gobb_or(n, s), gobb_or(w, e));
}

static inline gobb go_flood(gobb seed, gobb allowed) {
  gobb g = gobb_and(seed, allowed);
  for (;;) {
    gobb nxt = gobb_or(g, gobb_and(go_neighbors(g), allowed));
    if (gobb_eq(nxt, g)) break;
    g = nxt;
  }
  return g;
}

void BP_GO_FN(reset)(BP_GO_STATE* s, int rule_mode) {
  BP_GO_FN(init_tables)();
  bp_c_zero(s, sizeof(*s));
  s->ko_point = -1;
  s->to_move = 1;
  s->passes = 0;
  s->ply = 0;
  s->cap_b = 0;
  s->cap_w = 0;
  s->last_move = -1;
  s->rule_mode = (rule_mode == 1) ? 1 : 0;
  s->komi10 = (s->rule_mode == 1) ? 65 : 75;
}

int BP_GO_FN(is_terminal)(const BP_GO_STATE* s) {
  return (s->passes >= 2 || s->ply >= GO_MAX_PLY) ? 1 : 0;
}

void BP_GO_FN(score)(const BP_GO_STATE* s, BpGoScore* out) {
  gobb lb = gobb_from_arr(s->black);
  gobb lw = gobb_from_arr(s->white);
  int live_bc = gobb_pop(lb);
  int live_wc = gobb_pop(lw);
  int terr_b = 0, terr_w = 0;

  gobb rem = gobb_xor(g_board_mask, gobb_or(lb, lw));
  while (gobb_nz(rem)) {
    int p = gobb_ctz(rem);
    gobb comp = go_flood(gobb_bit(p), rem);
    rem = gobb_xor(rem, comp);
    gobb bdr = go_neighbors(comp);
    int tb = gobb_nz(gobb_and(bdr, lb));
    int tw = gobb_nz(gobb_and(bdr, lw));
    if (tb && !tw)
      terr_b += gobb_pop(comp);
    else if (tw && !tb)
      terr_w += gobb_pop(comp);
  }

  int komi_cn10 = (s->rule_mode == 0) ? s->komi10 : 75;
  int komi_jp10 = (s->rule_mode == 1) ? s->komi10 : 65;

  out->live_b = live_bc;
  out->live_w = live_wc;
  out->terr_b = terr_b;
  out->terr_w = terr_w;
  out->cn_b10 = (live_bc + terr_b) * 10;
  out->cn_w10 = (live_wc + terr_w) * 10 + komi_cn10;
  out->jp_b10 = (terr_b + (int)s->cap_b) * 10;
  out->jp_w10 = (terr_w + (int)s->cap_w) * 10 + komi_jp10;
  out->active_diff10 = (s->rule_mode == 0) ? (out->cn_b10 - out->cn_w10)
                                           : (out->jp_b10 - out->jp_w10);
}

int BP_GO_FN(is_legal)(const BP_GO_STATE* s, int32_t act) {
  if (BP_GO_FN(is_terminal)(s)) return 0;
  if (act == GO_PASS) return 1;
  if (act < 0 || act >= GO_PTS || act == (int32_t)s->ko_point) return 0;
  gobb black = gobb_from_arr(s->black);
  gobb white = gobb_from_arr(s->white);
  gobb bit = gobb_bit((int)act);
  gobb occ = gobb_or(black, white);
  if (gobb_nz(gobb_and(occ, bit))) return 0;
  gobb emp = gobb_xor(g_board_mask, occ);
  gobb adj = go_neighbors(bit);
  if (gobb_nz(gobb_and(adj, emp))) return 1;
  gobb my = (s->to_move == 1) ? black : white;
  gobb opp = (s->to_move == 1) ? white : black;
  if (gobb_nz(gobb_and(adj, my))) {
    gobb ch = go_flood(bit, gobb_or(my, bit));
    if (gobb_nz(gobb_and(go_neighbors(ch), gobb_xor(emp, bit)))) return 1;
  }
  gobb ro = gobb_and(adj, opp);
  while (gobb_nz(ro)) {
    int q = gobb_ctz(ro);
    gobb och = go_flood(gobb_bit(q), opp);
    ro = gobb_andnot(ro, och);
    if (gobb_eq(gobb_and(go_neighbors(och), emp), bit)) return 1;
  }
  return 0;
}

int BP_GO_FN(legal_moves)(const BP_GO_STATE* s, int32_t* out_moves) {
  if (BP_GO_FN(is_terminal)(s)) return 0;
  gobb black = gobb_from_arr(s->black);
  gobb white = gobb_from_arr(s->white);
  gobb occ = gobb_or(black, white);
  gobb emp = gobb_xor(g_board_mask, occ);
  gobb fast_ok = gobb_and(emp, go_neighbors(emp));
  int n = 0;
  for (int w = 0; w < GO_WORDS; ++w) {
    uint64_t bits = emp.w[w];
    while (bits) {
      int b = bp_c_ctz64(bits);
      bits &= bits - 1ULL;
      int i = (w << 6) + b;
      if (i == (int)s->ko_point) continue;
      if (((fast_ok.w[w] >> b) & 1ULL) || BP_GO_FN(is_legal)(s, i)) {
        out_moves[n++] = i;
      }
    }
  }
  out_moves[n++] = GO_PASS;
  return n;
}

int BP_GO_FN(apply)(BP_GO_STATE* s, int32_t act) {
  if (BP_GO_FN(is_terminal)(s)) return 0;
  if (act == GO_PASS) {
    s->ko_point = -1;
    s->last_move = -1;
    if (s->passes < 255) s->passes++;
    s->to_move = (s->to_move == 1) ? 2 : 1;
    s->ply++;
    return 1;
  }
  if (act < 0 || act >= GO_PTS || act == (int32_t)s->ko_point) return 0;
  gobb black = gobb_from_arr(s->black);
  gobb white = gobb_from_arr(s->white);
  gobb bit = gobb_bit((int)act);
  if (gobb_nz(gobb_and(gobb_or(black, white), bit))) return 0;

  gobb my = (s->to_move == 1) ? black : white;
  gobb opp = (s->to_move == 1) ? white : black;
  gobb my_new = gobb_or(my, bit);
  gobb emp_ap = gobb_xor(g_board_mask, gobb_or(my_new, opp));

  gobb cap = gobb_zero();
  gobb ro = gobb_and(go_neighbors(bit), opp);
  while (gobb_nz(ro)) {
    int q = gobb_ctz(ro);
    gobb och = go_flood(gobb_bit(q), opp);
    ro = gobb_andnot(ro, och);
    if (!gobb_nz(gobb_and(go_neighbors(och), emp_ap))) cap = gobb_or(cap, och);
  }

  gobb opp_new = gobb_xor(opp, cap);
  gobb emp_fin = gobb_xor(g_board_mask, gobb_or(my_new, opp_new));
  gobb my_ch = go_flood(bit, my_new);
  gobb my_libs = gobb_and(go_neighbors(my_ch), emp_fin);
  if (!gobb_nz(my_libs)) return 0;

  int ncap = gobb_pop(cap);
  if (s->to_move == 1) {
    gobb_to_arr(my_new, s->black);
    gobb_to_arr(opp_new, s->white);
    s->cap_b += (uint16_t)ncap;
  } else {
    gobb_to_arr(my_new, s->white);
    gobb_to_arr(opp_new, s->black);
    s->cap_w += (uint16_t)ncap;
  }

  if (ncap == 1 && gobb_eq(my_ch, bit) && gobb_pop(my_libs) == 1) {
    s->ko_point = (int16_t)gobb_ctz(cap);
  } else {
    s->ko_point = -1;
  }
  s->last_move = (int16_t)act;
  s->passes = 0;
  s->to_move = (s->to_move == 1) ? 2 : 1;
  s->ply++;
  return 1;
}

uint64_t BP_GO_FN(hash)(const BP_GO_STATE* s) {
  uint64_t gh = 0x55aa55aa55aa55aaULL ^ (uint64_t)GO_N ^
                ((uint64_t)(uint32_t)s->rule_mode << 40);
  for (int i = 0; i < GO_WORDS; ++i) gh = bp_c_mix64(gh ^ s->black[i]);
  for (int i = 0; i < GO_WORDS; ++i)
    gh = bp_c_mix64(gh ^ (s->white[i] + 0x9e3779b97f4a7c15ULL));
  gh = bp_c_mix64(gh ^ ((uint64_t)s->to_move << 20) ^
                  ((uint64_t)(s->ko_point + 2) << 8) ^ (uint64_t)s->passes);
  uint64_t rules_mix =
      ((uint64_t)(uint32_t)s->rule_mode << 16) ^ (uint64_t)(uint32_t)s->komi10;
  return bp_c_mix64(gh ^ ((uint64_t)s->ply * 0x9E3779B97F4A7C15ULL) ^
                    (rules_mix * 0xBF58476D1CE4E5B9ULL));
}

void BP_GO_FN(export_board)(const BP_GO_STATE* s, int32_t* out_cells) {
  gobb black = gobb_from_arr(s->black);
  gobb white = gobb_from_arr(s->white);
  for (int i = 0; i < GO_PTS; ++i) {
    out_cells[i] = gobb_test(black, i) ? 1 : (gobb_test(white, i) ? 2 : 0);
  }
}
