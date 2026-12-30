#pragma once
// =============================================================================
// BoardPack :: Unified Go Engine (9x9, 13x13, 19x19) — Freestanding WASM SIMD128
// Features:
//   - Exact capture, suicide, snapback, & simple Ko rules via arbitrary-width bitboards
//   - Live-switchable Chinese (Area, 7.5 Komi) & Japanese (Territory + Prisoners, 6.5 Komi)
//   - Interactive & auto-detected dead-stone chains
//   - Fast deterministic WASM Monte-Carlo territory & ownership estimator
//   - Per-group liberty count & Atari warning map
// =============================================================================

#include "ctrl1_common.h"

#ifndef GO_N
#define GO_N 9
#endif

#define GO_PTS         (GO_N * GO_N)
#define GO_PASS        GO_PTS
#define GO_ACTIONS     (GO_PTS + 1)
#define GAME_MAX_LEGAL (GO_ACTIONS + 2)
#define GO_WORDS       ((GO_PTS + 63) / 64)

#ifndef GO_MAX_PLY
#if GO_N <= 9
#define GO_MAX_PLY 200
#elif GO_N <= 13
#define GO_MAX_PLY 340
#else
#define GO_MAX_PLY 520
#endif
#endif

// -----------------------------------------------------------------------------
// Compact Fixed-Width Go Bitboard (2 words for 9x9, 3 for 13x13, 6 for 19x19)
// -----------------------------------------------------------------------------
typedef struct { uint64_t w[GO_WORDS]; } gobb;

static inline gobb gobb_zero(void) {
    gobb z;
    for (int i = 0; i < GO_WORDS; ++i) z.w[i] = 0ULL;
    return z;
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
    for (int i = 0; i < GO_WORDS; ++i) c += bp_popcnt64(a.w[i]);
    return c;
}
static inline int gobb_ctz(gobb a) {
    for (int i = 0; i < GO_WORDS; ++i) {
        if (a.w[i]) return (i << 6) + bp_ctz64(a.w[i]);
    }
    return GO_PTS;
}
static inline gobb gobb_shl(gobb a, int s) {
    gobb r;
    int rs = 64 - s;
    r.w[0] = a.w[0] << s;
    for (int i = 1; i < GO_WORDS; ++i) r.w[i] = (a.w[i] << s) | (a.w[i - 1] >> rs);
    return r;
}
static inline gobb gobb_shr(gobb a, int s) {
    gobb r;
    int ls = 64 - s;
    for (int i = 0; i < GO_WORDS - 1; ++i) r.w[i] = (a.w[i] >> s) | (a.w[i + 1] << ls);
    r.w[GO_WORDS - 1] = a.w[GO_WORDS - 1] >> s;
    return r;
}

static gobb g_board_mask, g_not_c0, g_not_cn;
static int  g_go_inited = 0;

static void go_init_masks(void) {
    if (g_go_inited) return;
    g_board_mask = gobb_zero();
    g_not_c0 = gobb_zero();
    g_not_cn = gobb_zero();
    for (int r = 0; r < GO_N; ++r) {
        for (int c = 0; c < GO_N; ++c) {
            int sq = r * GO_N + c;
            gobb_set(&g_board_mask, sq);
            if (c != 0)        gobb_set(&g_not_c0, sq);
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

static inline uint64_t go_sm64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

// -----------------------------------------------------------------------------
// Ruleset Configuration (0 = Chinese Area 7.5 Komi, 1 = Japanese Territory 6.5 Komi)
// -----------------------------------------------------------------------------
static int32_t g_rule_mode = 0;
static int32_t g_komi10    = 75;

typedef struct {
    gobb     black;
    gobb     white;
    int16_t  ko_point;
    uint8_t  to_move;   // 1 = Black, 2 = White
    uint8_t  passes;
    uint16_t ply;
    uint16_t cap_b;     // stones captured BY Black
    uint16_t cap_w;     // stones captured BY White
    int16_t  last_move; // most recent on-board move (-1 if start/pass)
} GameState;

typedef struct {
    int32_t live_b;
    int32_t live_w;
    int32_t terr_b;
    int32_t terr_w;
    int32_t dead_b;
    int32_t dead_w;
    int32_t cn_b10;
    int32_t cn_w10;
    int32_t jp_b10;
    int32_t jp_w10;
    int32_t active_diff10;
    uint8_t terr_map[GO_PTS]; // bits 0..1: 0=dame, 1=B terr, 2=W terr; bit 2 (4): dead stone
} GoScoreDetail;

static void go_reset(GameState* s) {
    go_init_masks();
    s->black = gobb_zero();
    s->white = gobb_zero();
    s->ko_point = -1;
    s->to_move = 1;
    s->passes = 0;
    s->ply = 0;
    s->cap_b = 0;
    s->cap_w = 0;
    s->last_move = -1;
}

static void go_compute_score(const GameState* s, gobb dead_b, gobb dead_w, GoScoreDetail* out) {
    gobb db = gobb_and(s->black, dead_b);
    gobb dw = gobb_and(s->white, dead_w);
    gobb lb = gobb_andnot(s->black, db);
    gobb lw = gobb_andnot(s->white, dw);
    int dead_bc = gobb_pop(db), dead_wc = gobb_pop(dw);
    int live_bc = gobb_pop(lb), live_wc = gobb_pop(lw);
    int terr_b = 0, terr_w = 0;

    for (int i = 0; i < GO_PTS; ++i) out->terr_map[i] = 0;

    gobb rem = gobb_xor(g_board_mask, gobb_or(lb, lw));
    while (gobb_nz(rem)) {
        int p = gobb_ctz(rem);
        gobb comp = go_flood(gobb_bit(p), rem);
        rem = gobb_xor(rem, comp);
        gobb bdr = go_neighbors(comp);
        int tb = gobb_nz(gobb_and(bdr, lb));
        int tw = gobb_nz(gobb_and(bdr, lw));
        uint8_t owner = (tb && !tw) ? 1u : ((tw && !tb) ? 2u : 0u);
        if (owner == 1u) terr_b += gobb_pop(comp);
        else if (owner == 2u) terr_w += gobb_pop(comp);
        if (owner != 0u) {
            for (int w = 0; w < GO_WORDS; ++w) {
                uint64_t bits = comp.w[w];
                while (bits) {
                    int b = bp_ctz64(bits);
                    bits &= bits - 1ULL;
                    out->terr_map[(w << 6) + b] = owner;
                }
            }
        }
    }
    for (int i = 0; i < GO_PTS; ++i) {
        if (gobb_test(db, i) || gobb_test(dw, i)) out->terr_map[i] |= 4u;
    }

    int komi_cn10 = (g_rule_mode == 0) ? g_komi10 : 75;
    int komi_jp10 = (g_rule_mode == 1) ? g_komi10 : 65;

    out->live_b = live_bc;
    out->live_w = live_wc;
    out->terr_b = terr_b;
    out->terr_w = terr_w;
    out->dead_b = dead_bc;
    out->dead_w = dead_wc;
    out->cn_b10 = (live_bc + terr_b) * 10;
    out->cn_w10 = (live_wc + terr_w) * 10 + komi_cn10;
    out->jp_b10 = (terr_b + (int)s->cap_b + dead_wc) * 10;
    out->jp_w10 = (terr_w + (int)s->cap_w + dead_bc) * 10 + komi_jp10;
    out->active_diff10 = (g_rule_mode == 0) ? (out->cn_b10 - out->cn_w10) : (out->jp_b10 - out->jp_w10);
}

static float go_score_black_rules(const GameState* s, int rule_mode, int komi10) {
    int b_cnt = gobb_pop(s->black);
    int w_cnt = gobb_pop(s->white);
    int terr_b = 0, terr_w = 0;
    gobb rem = gobb_xor(g_board_mask, gobb_or(s->black, s->white));
    while (gobb_nz(rem)) {
        int p = gobb_ctz(rem);
        gobb comp = go_flood(gobb_bit(p), rem);
        rem = gobb_xor(rem, comp);
        gobb bdr = go_neighbors(comp);
        int tb = gobb_nz(gobb_and(bdr, s->black));
        int tw = gobb_nz(gobb_and(bdr, s->white));
        if (tb && !tw) terr_b += gobb_pop(comp);
        else if (tw && !tb) terr_w += gobb_pop(comp);
    }
    int diff10;
    if (rule_mode == 1) {
        diff10 = ((terr_b + (int)s->cap_b) - (terr_w + (int)s->cap_w)) * 10 - komi10;
    } else {
        diff10 = ((b_cnt + terr_b) - (w_cnt + terr_w)) * 10 - komi10;
    }
    return (float)diff10 * 0.1f;
}

static inline float go_score_black(const GameState* s) {
    return go_score_black_rules(s, g_rule_mode, g_komi10);
}

static inline int go_is_over(const GameState* s) {
    return (s->passes >= 2 || s->ply >= GO_MAX_PLY) ? 1 : 0;
}

static int go_is_legal(const GameState* s, int act) {
    if (go_is_over(s)) return 0;
    if (act == GO_PASS) return 1;
    if (act < 0 || act >= GO_PTS || act == (int)s->ko_point) return 0;
    gobb bit = gobb_bit(act);
    gobb occ = gobb_or(s->black, s->white);
    if (gobb_nz(gobb_and(occ, bit))) return 0;
    gobb emp = gobb_xor(g_board_mask, occ);
    gobb adj = go_neighbors(bit);
    if (gobb_nz(gobb_and(adj, emp))) return 1;
    gobb my  = (s->to_move == 1) ? s->black : s->white;
    gobb opp = (s->to_move == 1) ? s->white : s->black;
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

static int go_play(GameState* s, int act) {
    if (go_is_over(s)) return 0;
    if (act == GO_PASS) {
        s->ko_point = -1;
        s->last_move = -1;
        if (s->passes < 255) s->passes++;
        s->to_move = (s->to_move == 1) ? 2 : 1;
        s->ply++;
        return 1;
    }
    if (act < 0 || act >= GO_PTS || act == (int)s->ko_point) return 0;
    gobb bit = gobb_bit(act);
    if (gobb_nz(gobb_and(gobb_or(s->black, s->white), bit))) return 0;

    gobb my  = (s->to_move == 1) ? s->black : s->white;
    gobb opp = (s->to_move == 1) ? s->white : s->black;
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
    if (s->to_move == 1) { s->black = my_new; s->white = opp_new; s->cap_b += (uint16_t)ncap; }
    else                 { s->white = my_new; s->black = opp_new; s->cap_w += (uint16_t)ncap; }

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

static int go_is_true_eye(const GameState* s, int a, uint8_t color) {
    if (a < 0 || a >= GO_PTS) return 0;
    gobb bit = gobb_bit(a);
    if (gobb_nz(gobb_and(gobb_or(s->black, s->white), bit))) return 0;
    gobb my  = (color == 1) ? s->black : s->white;
    gobb opp = (color == 1) ? s->white : s->black;
    gobb adj = go_neighbors(bit);
    if (!gobb_eq(gobb_and(adj, my), adj)) return 0;
    int r = a / GO_N, c = a % GO_N, opp_d = 0, off = 0;
    static const int dr[4] = {-1, -1, 1, 1}, dc[4] = {-1, 1, -1, 1};
    for (int k = 0; k < 4; ++k) {
        int rr = r + dr[k], cc = c + dc[k];
        if (rr < 0 || rr >= GO_N || cc < 0 || cc >= GO_N) ++off;
        else if (gobb_test(opp, rr * GO_N + cc)) ++opp_d;
    }
    return off > 0 ? (opp_d == 0) : (opp_d <= 1);
}

// -----------------------------------------------------------------------------
// MCTS GameState Hooks
// -----------------------------------------------------------------------------
static inline int game_is_terminal(const GameState* s, float* out_val) {
    if (go_is_over(s)) {
        float sb = go_score_black(s);
        float sm = (s->to_move == 1) ? sb : -sb;
        *out_val = (sm > 0.0f) ? 1.0f : ((sm < 0.0f) ? -1.0f : 0.0f);
        return 1;
    }
    return 0;
}

static inline int game_gen_moves(const GameState* s, uint32_t* out_moves) {
    if (go_is_over(s)) return 0;
    gobb occ = gobb_or(s->black, s->white);
    gobb emp = gobb_xor(g_board_mask, occ);
    gobb fast_ok = gobb_and(emp, go_neighbors(emp));
    int n = 0;
    for (int w = 0; w < GO_WORDS; ++w) {
        uint64_t bits = emp.w[w];
        while (bits) {
            int b = bp_ctz64(bits);
            bits &= bits - 1ULL;
            int i = (w << 6) + b;
            if (i == (int)s->ko_point) continue;
            if (((fast_ok.w[w] >> b) & 1ULL) || go_is_legal(s, i)) out_moves[n++] = (uint32_t)i;
        }
    }
    out_moves[n++] = GO_PASS;
    return n;
}

static inline void game_apply_move(GameState* s, uint32_t mv) { go_play(s, (int)mv); }

static inline uint64_t game_hash(const GameState* s) {
    uint64_t h = 0x55aa55aa55aa55aaULL ^ (uint64_t)GO_N ^ ((uint64_t)g_rule_mode << 40);
    for (int i = 0; i < GO_WORDS; ++i) h = go_sm64(h ^ s->black.w[i]);
    for (int i = 0; i < GO_WORDS; ++i) h = go_sm64(h ^ (s->white.w[i] + 0x9e3779b97f4a7c15ULL));
    h = go_sm64(h ^ ((uint64_t)s->to_move << 20) ^ ((uint64_t)(s->ko_point + 2) << 8) ^ (uint64_t)s->passes);
    return h;
}

static inline void game_encode_planes(const GameState* s, uint8_t* out_planes) {
    const int cin = (g_sp.C_in > 0) ? g_sp.C_in : 4;
    bp_zero(out_planes, (size_t)cin * GO_PTS);
    gobb my  = (s->to_move == 1) ? s->black : s->white;
    gobb opp = (s->to_move == 1) ? s->white : s->black;
    gobb emp = gobb_xor(g_board_mask, gobb_or(s->black, s->white));
    for (int i = 0; i < GO_PTS; ++i) {
        if (gobb_test(my, i))       out_planes[i] = 1;
        else if (gobb_test(opp, i)) out_planes[GO_PTS + i] = 1;
        else if (gobb_test(emp, i)) out_planes[2 * GO_PTS + i] = 1;
    }
    if (s->ko_point >= 0 && s->ko_point < GO_PTS) out_planes[3 * GO_PTS + s->ko_point] = 1;

    if (cin == 16) {
        if (s->last_move >= 0 && s->last_move < GO_PTS) out_planes[12 * GO_PTS + s->last_move] = 1;

        // Planes 4..7: friendly chain liberty buckets (1, 2, 3, >=4)
        gobb rem = my;
        while (gobb_nz(rem)) {
            int q = gobb_ctz(rem);
            gobb ch = go_flood(gobb_bit(q), my);
            rem = gobb_andnot(rem, ch);
            gobb libs = gobb_and(go_neighbors(ch), emp);
            int nl = gobb_pop(libs);
            int pl = (nl <= 1) ? 4 : ((nl == 2) ? 5 : ((nl == 3) ? 6 : 7));
            for (int w = 0; w < GO_WORDS; ++w) {
                uint64_t bits = ch.w[w];
                while (bits) {
                    int b = bp_ctz64(bits);
                    bits &= bits - 1ULL;
                    out_planes[pl * GO_PTS + (w << 6) + b] = 1;
                }
            }
        }

        // Planes 8..11: opponent chain liberty buckets (1, 2, 3, >=4) + plane 13 (capture_spot)
        rem = opp;
        while (gobb_nz(rem)) {
            int q = gobb_ctz(rem);
            gobb ch = go_flood(gobb_bit(q), opp);
            rem = gobb_andnot(rem, ch);
            gobb libs = gobb_and(go_neighbors(ch), emp);
            int nl = gobb_pop(libs);
            int pl = (nl <= 1) ? 8 : ((nl == 2) ? 9 : ((nl == 3) ? 10 : 11));
            for (int w = 0; w < GO_WORDS; ++w) {
                uint64_t bits = ch.w[w];
                while (bits) {
                    int b = bp_ctz64(bits);
                    bits &= bits - 1ULL;
                    out_planes[pl * GO_PTS + (w << 6) + b] = 1;
                }
            }
            if (nl == 1) {
                int cap_sq = gobb_ctz(libs);
                if (cap_sq >= 0 && cap_sq < GO_PTS && cap_sq != (int)s->ko_point) {
                    out_planes[13 * GO_PTS + cap_sq] = 1;
                }
            }
        }

        if (s->to_move == 2) {
            for (int i = 0; i < GO_PTS; ++i) out_planes[14 * GO_PTS + i] = 1;
        }
        if (g_rule_mode == 1) {
            for (int i = 0; i < GO_PTS; ++i) out_planes[15 * GO_PTS + i] = 1;
        }
    }
}

static inline void game_compute_priors(const GameState* s, int b, const uint32_t* moves, int nm,
                                       float* out_priors, float inv_t) {
    (void)s;
    const float* lg = &g_batch_logits[b * (BP_MAX_N + 1)];
    float mx = -1e30f;
    for (int i = 0; i < nm; ++i) {
        float sc = lg[moves[i]] * inv_t;
        out_priors[i] = sc;
        if (sc > mx) mx = sc;
    }
    bp_softmax_inplace(out_priors, nm, mx);
}

#include "ctrl1_mcts.h"

// -----------------------------------------------------------------------------
// Live Game State, Dead-Stone Masks, Liberty Map, & Monte-Carlo Territory Estimator
// -----------------------------------------------------------------------------
static GameState g_live;
static int       g_live_inited = 0;
static gobb      g_dead_b;
static gobb      g_dead_w;
static int32_t   g_state_out[32 + 4 * GO_PTS];
static int32_t   g_est_out[16 + GO_PTS];
static uint32_t  g_hash_out[2];

static inline void go_ensure_live(void) {
    go_init_masks();
    if (!g_live_inited) {
        go_reset(&g_live);
        g_dead_b = gobb_zero();
        g_dead_w = gobb_zero();
        g_live_inited = 1;
    }
}

BP_EXPORT void wasm_game_reset(void) {
    go_reset(&g_live);
    g_dead_b = gobb_zero();
    g_dead_w = gobb_zero();
    g_live_inited = 1;
}

BP_EXPORT void wasm_game_set_rules(int rule_mode, int komi10) {
    go_ensure_live();
    g_rule_mode = (rule_mode == 1) ? 1 : 0;
    if (komi10 >= 0) g_komi10 = komi10;
    else g_komi10 = (g_rule_mode == 1) ? 65 : 75;
    bp_mcts_reset_to_state(&g_live, 0);
}

BP_EXPORT int wasm_game_play(int act) {
    go_ensure_live();
    int ok = go_play(&g_live, act);
    if (ok) {
        g_dead_b = gobb_zero();
        g_dead_w = gobb_zero();
    }
    return ok;
}

BP_EXPORT int wasm_game_toggle_dead(int sq) {
    go_ensure_live();
    if (sq < 0 || sq >= GO_PTS) return 0;
    gobb bit = gobb_bit(sq);
    if (gobb_nz(gobb_and(g_live.black, bit))) {
        gobb ch = go_flood(bit, g_live.black);
        if (gobb_nz(gobb_and(g_dead_b, ch))) g_dead_b = gobb_andnot(g_dead_b, ch);
        else g_dead_b = gobb_or(g_dead_b, ch);
        return 1;
    }
    if (gobb_nz(gobb_and(g_live.white, bit))) {
        gobb ch = go_flood(bit, g_live.white);
        if (gobb_nz(gobb_and(g_dead_w, ch))) g_dead_w = gobb_andnot(g_dead_w, ch);
        else g_dead_w = gobb_or(g_dead_w, ch);
        return 1;
    }
    return 0;
}

BP_EXPORT void wasm_game_clear_dead(void) {
    go_ensure_live();
    g_dead_b = gobb_zero();
    g_dead_w = gobb_zero();
}

// Fast tactical playout helper: tries Atari save/capture near last move, else skips own true eyes
static int go_playout_pick(const GameState* s, int last_act, uint64_t* rng_state) {
    gobb occ = gobb_or(s->black, s->white);
    gobb emp = gobb_xor(g_board_mask, occ);
    if (!gobb_nz(emp)) return GO_PASS;

    // 1. Tactical Atari response near the last move (huge accuracy lift for life & death!)
    if (last_act >= 0 && last_act < GO_PTS) {
        gobb my  = (s->to_move == 1) ? s->black : s->white;
        gobb opp = (s->to_move == 1) ? s->white : s->black;
        gobb adj = go_neighbors(gobb_bit(last_act));
        // Check if an adjacent friendly chain is in Atari (1 liberty) -> save or counter-capture
        gobb fr = gobb_and(adj, my);
        while (gobb_nz(fr)) {
            int q = gobb_ctz(fr);
            gobb ch = go_flood(gobb_bit(q), my);
            fr = gobb_andnot(fr, ch);
            gobb libs = gobb_and(go_neighbors(ch), emp);
            if (gobb_pop(libs) == 1) {
                int lp = gobb_ctz(libs);
                if (lp != (int)s->ko_point && go_is_legal(s, lp)) return lp;
            }
        }
        // Check if the just-played enemy chain has 1 liberty -> capture immediately!
        if (gobb_test(opp, last_act)) {
            gobb ech = go_flood(gobb_bit(last_act), opp);
            gobb elibs = gobb_and(go_neighbors(ech), emp);
            if (gobb_pop(elibs) == 1) {
                int lp = gobb_ctz(elibs);
                if (lp != (int)s->ko_point && go_is_legal(s, lp)) return lp;
            }
        }
    }

    // 2. Collect empty points and sample a legal non-eye move in O(1) expected probes
    int cands[GO_PTS];
    int nc = 0;
    for (int w = 0; w < GO_WORDS; ++w) {
        uint64_t bits = emp.w[w];
        while (bits) {
            int b = bp_ctz64(bits);
            bits &= bits - 1ULL;
            int sq = (w << 6) + b;
            if (sq != (int)s->ko_point) cands[nc++] = sq;
        }
    }
    if (nc == 0) return GO_PASS;
    uint64_t r = go_sm64(*rng_state);
    *rng_state = r;
    int start = (int)(r % (uint64_t)nc);
    int stride = (nc > 1) ? ((int)((r >> 16) % (uint64_t)(nc - 1)) + 1) : 1;
    // Fast probe up to min(nc, 28) random positions, then linear scan if needed
    int limit = nc < 28 ? nc : 28;
    int idx = start;
    for (int k = 0; k < limit; ++k) {
        int a = cands[idx];
        if (!go_is_true_eye(s, a, s->to_move) && go_is_legal(s, a)) return a;
        idx += stride;
        if (idx >= nc) idx -= nc;
    }
    for (int k = 0; k < nc; ++k) {
        int a = cands[(start + k) % nc];
        if (!go_is_true_eye(s, a, s->to_move) && go_is_legal(s, a)) return a;
    }
    return GO_PASS;
}

static void go_estimate_impl(int playouts, gobb* out_dead_b, gobb* out_dead_w) {
    go_ensure_live();
    if (playouts <= 0) playouts = (GO_N <= 9) ? 128 : ((GO_N <= 13) ? 88 : 56);
    if (playouts > 256) playouts = 256;

    int32_t own_sum[GO_PTS];
    for (int i = 0; i < GO_PTS; ++i) own_sum[i] = 0;

    int emp0 = GO_PTS - gobb_pop(gobb_or(g_live.black, g_live.white));
    int n_stones = GO_PTS - emp0;
    int32_t own[GO_PTS];
    int used_neural = 0;

    if (g_sp.has_own_head && g_off.wown >= 0 && g_off.bown >= 0 && g_sp.total_params > 0) {
        used_neural = 1;
        if (n_stones >= 1) {
            game_encode_planes(&g_live, g_batch_planes_u8);
            ctrl_eval_one_cpu(0);
            float sign_b = (g_live.to_move == 1) ? 1.0f : -1.0f;
            for (int i = 0; i < GO_PTS; ++i) {
                float v = g_batch_own[i] * sign_b;
                if (v > 1.0f) v = 1.0f;
                if (v < -1.0f) v = -1.0f;
                own[i] = (int32_t)(v * 1000.0f);
            }
        } else {
            for (int i = 0; i < GO_PTS; ++i) own[i] = 0;
        }
    } else {
        int max_steps = emp0 * 2 + 24;
        if (max_steps > GO_PTS * 2) max_steps = GO_PTS * 2;
        if (n_stones >= 3) {
            uint64_t rng = game_hash(&g_live) ^ 0xA5A5C3C312345678ULL;
            for (int p = 0; p < playouts; ++p) {
                GameState st = g_live;
                // Allow playouts even after double-pass or high ply to test group life/death!
                st.passes = 0;
                st.ply = 0;
                // Alternate first mover on half of playouts so contested life/death is unbiased
                if (p & 1) {
                    st.to_move = (st.to_move == 1) ? 2 : 1;
                    st.ko_point = -1;
                }
                int last_act = -1;
                for (int step = 0; step < max_steps && st.passes < 2; ++step) {
                    int mv = go_playout_pick(&st, last_act, &rng);
                    if (!go_play(&st, mv)) {
                        go_play(&st, GO_PASS);
                        last_act = -1;
                    } else {
                        last_act = (mv == GO_PASS) ? -1 : mv;
                    }
                }
                // Accumulate Chinese area ownership for every intersection
                for (int i = 0; i < GO_PTS; ++i) {
                    if (gobb_test(st.black, i)) own_sum[i] += 1;
                    else if (gobb_test(st.white, i)) own_sum[i] -= 1;
                }
                gobb rem = gobb_xor(g_board_mask, gobb_or(st.black, st.white));
                while (gobb_nz(rem)) {
                    int q = gobb_ctz(rem);
                    gobb comp = go_flood(gobb_bit(q), rem);
                    rem = gobb_xor(rem, comp);
                    gobb bdr = go_neighbors(comp);
                    int tb = gobb_nz(gobb_and(bdr, st.black));
                    int tw = gobb_nz(gobb_and(bdr, st.white));
                    int delta = (tb && !tw) ? 1 : ((tw && !tb) ? -1 : 0);
                    if (delta != 0) {
                        for (int w = 0; w < GO_WORDS; ++w) {
                            uint64_t bits = comp.w[w];
                            while (bits) {
                                int b = bp_ctz64(bits);
                                bits &= bits - 1ULL;
                                own_sum[(w << 6) + b] += delta;
                            }
                        }
                    }
                }
            }
        }
        for (int i = 0; i < GO_PTS; ++i) {
            own[i] = (n_stones >= 3) ? ((own_sum[i] * 1000) / playouts) : 0;
        }
    }

    // Chain-coherent dead-stone detection (a chain is dead if opponent owns it >= 62% of playouts)
    gobb edb = gobb_zero(), edw = gobb_zero();
    if (n_stones >= 6) {
        gobb rem_b = g_live.black;
        while (gobb_nz(rem_b)) {
            int q = gobb_ctz(rem_b);
            gobb ch = go_flood(gobb_bit(q), g_live.black);
            rem_b = gobb_andnot(rem_b, ch);
            int sum = 0, cnt = 0;
            for (int w = 0; w < GO_WORDS; ++w) {
                uint64_t bits = ch.w[w];
                while (bits) {
                    int b = bp_ctz64(bits);
                    bits &= bits - 1ULL;
                    sum += own[(w << 6) + b];
                    ++cnt;
                }
            }
            if (cnt > 0 && (sum / cnt) < -240) edb = gobb_or(edb, ch);
        }
        gobb rem_w = g_live.white;
        while (gobb_nz(rem_w)) {
            int q = gobb_ctz(rem_w);
            gobb ch = go_flood(gobb_bit(q), g_live.white);
            rem_w = gobb_andnot(rem_w, ch);
            int sum = 0, cnt = 0;
            for (int w = 0; w < GO_WORDS; ++w) {
                uint64_t bits = ch.w[w];
                while (bits) {
                    int b = bp_ctz64(bits);
                    bits &= bits - 1ULL;
                    sum += own[(w << 6) + b];
                    ++cnt;
                }
            }
            if (cnt > 0 && (sum / cnt) > 240) edw = gobb_or(edw, ch);
        }
    }

    if (out_dead_b) *out_dead_b = edb;
    if (out_dead_w) *out_dead_w = edw;

    int est_live_b = gobb_pop(gobb_andnot(g_live.black, edb));
    int est_live_w = gobb_pop(gobb_andnot(g_live.white, edw));
    int est_dead_b = gobb_pop(edb);
    int est_dead_w = gobb_pop(edw);
    int est_terr_b = 0, est_terr_w = 0;
    for (int i = 0; i < GO_PTS; ++i) {
        int is_live_b = gobb_test(g_live.black, i) && !gobb_test(edb, i);
        int is_live_w = gobb_test(g_live.white, i) && !gobb_test(edw, i);
        if (!is_live_b && !is_live_w) {
            if (own[i] >= 250) ++est_terr_b;
            else if (own[i] <= -250) ++est_terr_w;
        }
    }
    int komi_cn10 = (g_rule_mode == 0) ? g_komi10 : 75;
    int komi_jp10 = (g_rule_mode == 1) ? g_komi10 : 65;

    g_est_out[0]  = (est_live_b + est_terr_b) * 10;
    g_est_out[1]  = (est_live_w + est_terr_w) * 10 + komi_cn10;
    g_est_out[2]  = (est_terr_b + (int)g_live.cap_b + est_dead_w) * 10;
    g_est_out[3]  = (est_terr_w + (int)g_live.cap_w + est_dead_b) * 10 + komi_jp10;
    g_est_out[4]  = est_terr_b;
    g_est_out[5]  = est_terr_w;
    g_est_out[6]  = est_dead_b;
    g_est_out[7]  = est_dead_w;
    g_est_out[8]  = playouts;
    g_est_out[9]  = g_rule_mode;
    g_est_out[10] = g_komi10;
    g_est_out[11] = est_live_b;
    g_est_out[12] = est_live_w;
    g_est_out[13] = g_live.cap_b;
    g_est_out[14] = g_live.cap_w;
    g_est_out[15] = used_neural;
    for (int i = 0; i < GO_PTS; ++i) g_est_out[16 + i] = own[i];
}

BP_EXPORT uintptr_t wasm_game_estimate_territory(int playouts) {
    go_estimate_impl(playouts, (gobb*)0, (gobb*)0);
    return (uintptr_t)g_est_out;
}

BP_EXPORT uintptr_t wasm_game_auto_mark_dead(int playouts) {
    gobb edb = gobb_zero(), edw = gobb_zero();
    go_estimate_impl(playouts, &edb, &edw);
    g_dead_b = edb;
    g_dead_w = edw;
    return (uintptr_t)g_est_out;
}

BP_EXPORT uintptr_t wasm_game_get_state(void) {
    go_ensure_live();
    GoScoreDetail sc;
    go_compute_score(&g_live, g_dead_b, g_dead_w, &sc);
    int term = go_is_over(&g_live);

    g_state_out[0] = g_live.to_move;
    g_state_out[1] = g_live.passes;
    g_state_out[2] = g_live.ko_point;
    g_state_out[3] = g_live.ply;
    g_state_out[4] = g_live.cap_b;
    g_state_out[5] = g_live.cap_w;
    g_state_out[6] = sc.active_diff10;
    g_state_out[7] = term;
    for (int i = 0; i < GO_PTS; ++i) {
        g_state_out[8 + i] = gobb_test(g_live.black, i) ? 1 : (gobb_test(g_live.white, i) ? 2 : 0);
    }
    for (int i = 0; i < GO_ACTIONS; ++i) {
        g_state_out[8 + GO_PTS + i] = term ? 0 : go_is_legal(&g_live, i);
    }

    // Extended dual-scoring, territory/dead map, and group-liberty/size map
    int ext = 8 + GO_PTS + GO_ACTIONS;
    g_state_out[ext + 0]  = g_rule_mode;
    g_state_out[ext + 1]  = g_komi10;
    g_state_out[ext + 2]  = sc.live_b;
    g_state_out[ext + 3]  = sc.live_w;
    g_state_out[ext + 4]  = sc.terr_b;
    g_state_out[ext + 5]  = sc.terr_w;
    g_state_out[ext + 6]  = sc.dead_b;
    g_state_out[ext + 7]  = sc.dead_w;
    g_state_out[ext + 8]  = sc.cn_b10;
    g_state_out[ext + 9]  = sc.cn_w10;
    g_state_out[ext + 10] = sc.jp_b10;
    g_state_out[ext + 11] = sc.jp_w10;
    for (int i = 0; i < GO_PTS; ++i) g_state_out[ext + 12 + i] = (int32_t)sc.terr_map[i];

    // Group liberty & chain-size map: (libs & 0xFFFF) | ((size & 0xFFFF) << 16)
    int lib_off = ext + 12 + GO_PTS;
    for (int i = 0; i < GO_PTS; ++i) g_state_out[lib_off + i] = 0;
    gobb emp = gobb_xor(g_board_mask, gobb_or(g_live.black, g_live.white));
    for (int side = 1; side <= 2; ++side) {
        gobb stones = (side == 1) ? g_live.black : g_live.white;
        gobb rem = stones;
        while (gobb_nz(rem)) {
            int q = gobb_ctz(rem);
            gobb ch = go_flood(gobb_bit(q), stones);
            rem = gobb_andnot(rem, ch);
            int sz = gobb_pop(ch);
            int libs = gobb_pop(gobb_and(go_neighbors(ch), emp));
            int32_t packed = (libs & 0xFFFF) | ((sz & 0xFFFF) << 16);
            for (int w = 0; w < GO_WORDS; ++w) {
                uint64_t bits = ch.w[w];
                while (bits) {
                    int b = bp_ctz64(bits);
                    bits &= bits - 1ULL;
                    g_state_out[lib_off + (w << 6) + b] = packed;
                }
            }
        }
    }
    return (uintptr_t)g_state_out;
}

BP_EXPORT int wasm_game_reset_mcts(int reuse) {
    go_ensure_live();
    return bp_mcts_reset_to_state(&g_live, reuse);
}

BP_EXPORT uintptr_t wasm_game_peek_mcts(int use_lcb) {
    go_ensure_live();
    return bp_mcts_peek_state(&g_live, use_lcb);
}

BP_EXPORT uintptr_t wasm_game_eval_root_priors(void) {
    go_ensure_live();
    return bp_mcts_eval_root_priors(&g_live);
}

BP_EXPORT void wasm_game_prepare_root_eval(void) {
    go_ensure_live();
    game_encode_planes(&g_live, g_batch_planes_u8);
    ctrl_pack_batch_planes_gpu(1);
}

BP_EXPORT int wasm_game_try_solver(int solver_mode) {
    go_ensure_live();
    if (solver_mode <= 0 || go_is_over(&g_live)) return -1;
    // 1. If opponent just passed past opening and passing immediately wins by active score, PASS!
    int min_pass_ply = (GO_N <= 9) ? 24 : ((GO_N <= 13) ? 56 : 120);
    if (g_live.passes >= 1 && g_live.ply >= min_pass_ply) {
        float sb = go_score_black(&g_live);
        float sm = (g_live.to_move == 1) ? sb : -sb;
        if (sm > 0.0f) return GO_PASS;
    }
    // 2. If no Ko is active and every legal board point is our own true simple eye, PASS!
    if (g_live.ko_point < 0) {
        int non_eye = 0;
        for (int i = 0; i < GO_PTS; ++i) {
            if (go_is_legal(&g_live, i) && !go_is_true_eye(&g_live, i, g_live.to_move)) {
                ++non_eye;
                break;
            }
        }
        if (non_eye == 0) return GO_PASS;
    }
    return -1;
}

BP_EXPORT uintptr_t wasm_game_hash(void) {
    go_ensure_live();
    uint64_t rules_mix = ((uint64_t)(uint32_t)g_rule_mode << 16) ^ (uint64_t)(uint32_t)g_komi10;
    uint64_t h = go_sm64(
        game_hash(&g_live)
        ^ ((uint64_t)g_live.ply * 0x9E3779B97F4A7C15ULL)
        ^ (rules_mix * 0xBF58476D1CE4E5B9ULL)
    );
    g_hash_out[0] = (uint32_t)(h & 0xFFFFFFFFULL);
    g_hash_out[1] = (uint32_t)(h >> 32);
    return (uintptr_t)g_hash_out;
}
