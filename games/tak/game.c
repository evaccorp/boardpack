// =============================================================================
// BoardPack SDK Plugin :: Official 5x5 Tak ("A Beautiful Game")
// Exact tournament rules:
//   - 5x5 board, 21 stones + 1 capstone per player, carry limit = 5
//   - Opening Swap (plies 0 & 1): each player places an opponent's Flat Stone
//   - Placements: Flat (0), Standing Wall (1), Capstone (2)
//   - Stack Movement: pick 1..min(h,5) from top, slide N/E/S/W dropping >=1/sq
//   - Capstone Flattening: a lone final Capstone crushes a Wall into a Flat
//   - Victory: Road N<->S or W<->E (Double-Road awards active player!), else
//     Flat Count when reserves empty or all 25 squares occupied.
//   - Built-in 1-ply Road Win ("Tinue/Tak!") & Tak-threat tactical solver!
// =============================================================================
#define BP_GAME_UI_INTS 704
#include "bp_sdk.h"

#define TAK_N          5
#define TAK_CELLS      25
#define TAK_INIT_ST    21
#define TAK_INIT_CAP   1
#define TAK_MAX_STACK  43
#define GAME_MAX_LEGAL 640
#define BP_CUSTOM_PRIORS
#define BP_HAS_SOLVER

#define PT_FLAT 0u
#define PT_WALL 1u
#define PT_CAP  2u

// Move packing (uint32_t):
//   Place: bit24=0, bits[0..4]=sq(0..24), bits[16..17]=ptype(0=Flat,1=Wall,2=Cap)
//   Slide: bit24=1, bits[0..4]=fr(0..24), bits[5..6]=dir(0=N,1=E,2=S,3=W),
//          bits[7..9]=cnt(1..5), bits[10..21]=d0(3b)|d1(3b)|d2(3b)|d3(3b)
#define MV_IS_SLIDE(m) (((m) >> 24) & 1u)
#define MV_PLACE(sq, pt) ((uint32_t)(((sq) & 31u) | (((pt) & 3u) << 16)))
#define MV_PLACE_SQ(m)   ((int)((m) & 31u))
#define MV_PLACE_PT(m)   ((uint8_t)(((m) >> 16) & 3u))

#define MV_SLIDE(fr, dir, cnt, dmask) ((uint32_t)((1u << 24) | ((fr) & 31u) | (((dir) & 3u) << 5) | (((cnt) & 7u) << 7) | (((dmask) & 0xFFFu) << 10)))
#define MV_SL_FR(m)    ((int)((m) & 31u))
#define MV_SL_DIR(m)   ((int)(((m) >> 5) & 3u))
#define MV_SL_CNT(m)   ((int)(((m) >> 7) & 7u))
#define MV_SL_DMASK(m) ((uint32_t)(((m) >> 10) & 0xFFFu))

static const int TAK_DR[4] = {-1, 0, 1,  0}; // N, E, S, W
static const int TAK_DC[4] = { 0, 1, 0, -1};

// Precomputed compositions for carry counts 1..5 with <= 4 steps (5x5 board max 4 steps!)
typedef struct { uint8_t steps; uint16_t dmask; } TakComp;
static TakComp g_comps[6][16];
static int     g_ncomps[6];
static int     g_tak_inited = 0;

static void tak_init_tables(void) {
    if (g_tak_inited) return;
    g_tak_inited = 1;
    for (int cnt = 1; cnt <= 5; ++cnt) {
        int n = 0;
        // 1 step: [cnt]
        g_comps[cnt][n++] = (TakComp){1, (uint16_t)cnt};
        // 2 steps: [a, b]
        for (int a = 1; a < cnt; ++a) {
            int b = cnt - a;
            g_comps[cnt][n++] = (TakComp){2, (uint16_t)(a | (b << 3))};
        }
        // 3 steps: [a, b, c]
        for (int a = 1; a < cnt; ++a) {
            for (int b = 1; a + b < cnt; ++b) {
                int c = cnt - a - b;
                g_comps[cnt][n++] = (TakComp){3, (uint16_t)(a | (b << 3) | (c << 6))};
            }
        }
        // 4 steps: [a, b, c, d]
        for (int a = 1; a < cnt; ++a) {
            for (int b = 1; a + b < cnt; ++b) {
                for (int c = 1; a + b + c < cnt; ++c) {
                    int d = cnt - a - b - c;
                    g_comps[cnt][n++] = (TakComp){4, (uint16_t)(a | (b << 3) | (c << 6) | (d << 9))};
                }
            }
        }
        g_ncomps[cnt] = n;
    }
}

typedef struct {
    uint64_t stack[TAK_CELLS];  // bit i (0..h-1): color (0=White/P1, 1=Black/P2), bottom=0, top=h-1
    uint8_t  height[TAK_CELLS]; // 0..TAK_MAX_STACK
    uint8_t  top_pt[TAK_CELLS]; // PT_FLAT / PT_WALL / PT_CAP (meaningful when height>0)
    uint8_t  stones[2];         // remaining flat/wall stones [0]=P1, [1]=P2
    uint8_t  caps[2];           // remaining capstones [0]=P1, [1]=P2
    uint8_t  turn;              // 0=P1 (Ivory), 1=P2 (Ebony)
    uint8_t  winner;            // 0=none, 1=P1, 2=P2, 3=draw
    uint8_t  win_type;          // 0=none, 1=road, 2=flat, 3=draw
    uint16_t ply;
    int8_t   last_fr;
    int8_t   last_to;
} GameState;

static inline uint8_t tak_top_col(const GameState* s, int sq) {
    return (uint8_t)((s->stack[sq] >> (s->height[sq] - 1)) & 1ULL);
}

static inline uint32_t tak_road_mask_for(const GameState* s, uint8_t col) {
    uint32_t m = 0u;
    for (int sq = 0; sq < TAK_CELLS; ++sq) {
        if (s->height[sq] > 0 && tak_top_col(s, sq) == col && s->top_pt[sq] != PT_WALL) {
            m |= (1u << sq);
        }
    }
    return m;
}

// Flood-fill orthogonally on 5x5 bitmask; returns 1 if road connects N<->S or W<->E.
// If out_chain != 0, writes bitmask of the connected winning road component!
static int tak_check_road(uint32_t m, uint32_t* out_chain) {
    // 1) North (row 0: bits 0..4) <-> South (row 4: bits 20..24)
    const uint32_t ROW0 = 0x000001Fu, ROW4 = 0x1F00000u;
    const uint32_t NOT_C0 = 0x1EF7BDEu; // ~(col 0: bits 0,5,10,15,20)
    const uint32_t NOT_C4 = 0x0F7BDEFu; // ~(col 4: bits 4,9,14,19,24)
    uint32_t vis = m & ROW0;
    if (vis) {
        for (;;) {
            uint32_t nxt = vis
                | ((vis << 5) & m) | ((vis >> 5) & m)
                | (((vis & NOT_C4) << 1) & m) | (((vis & NOT_C0) >> 1) & m);
            if (nxt == vis) break;
            vis = nxt;
        }
        if (vis & ROW4) {
            if (out_chain) {
                uint32_t rev = vis & ROW4;
                for (;;) {
                    uint32_t nxt = rev
                        | ((rev << 5) & vis) | ((rev >> 5) & vis)
                        | (((rev & NOT_C4) << 1) & vis) | (((rev & NOT_C0) >> 1) & vis);
                    if (nxt == rev) break;
                    rev = nxt;
                }
                *out_chain = rev;
            }
            return 1;
        }
    }
    // 2) West (col 0: 0,5,10,15,20) <-> East (col 4: 4,9,14,19,24)
    const uint32_t COL0 = 0x0108421u, COL4 = 0x1084210u;
    vis = m & COL0;
    if (vis) {
        for (;;) {
            uint32_t nxt = vis
                | ((vis << 5) & m) | ((vis >> 5) & m)
                | (((vis & NOT_C4) << 1) & m) | (((vis & NOT_C0) >> 1) & m);
            if (nxt == vis) break;
            vis = nxt;
        }
        if (vis & COL4) {
            if (out_chain) {
                uint32_t rev = vis & COL4;
                for (;;) {
                    uint32_t nxt = rev
                        | ((rev << 5) & vis) | ((rev >> 5) & vis)
                        | (((rev & NOT_C4) << 1) & vis) | (((rev & NOT_C0) >> 1) & vis);
                    if (nxt == rev) break;
                    rev = nxt;
                }
                *out_chain = rev;
            }
            return 1;
        }
    }
    if (out_chain) *out_chain = 0u;
    return 0;
}

static void tak_count_flats(const GameState* s, int* f0, int* f1) {
    int c0 = 0, c1 = 0;
    for (int sq = 0; sq < TAK_CELLS; ++sq) {
        if (s->height[sq] > 0 && s->top_pt[sq] == PT_FLAT) {
            if (tak_top_col(s, sq) == 0) ++c0; else ++c1;
        }
    }
    *f0 = c0; *f1 = c1;
}

static void tak_update_terminal(GameState* s, uint8_t mover) {
    uint8_t opp = (uint8_t)(1 - mover);
    int r_mover = tak_check_road(tak_road_mask_for(s, mover), 0);
    int r_opp   = tak_check_road(tak_road_mask_for(s, opp), 0);
    // Official Tak rule: if both players complete a road on the same move, the active mover wins!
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
    for (int sq = 0; sq < TAK_CELLS; ++sq) if (s->height[sq] == 0) { full = 0; break; }
    int out0 = (s->stones[0] == 0 && s->caps[0] == 0);
    int out1 = (s->stones[1] == 0 && s->caps[1] == 0);
    if (full || out0 || out1 || s->ply >= 240) {
        int f0, f1;
        tak_count_flats(s, &f0, &f1);
        if (f0 > f1) { s->winner = 1; s->win_type = 2; }
        else if (f1 > f0) { s->winner = 2; s->win_type = 2; }
        else { s->winner = 3; s->win_type = 3; }
    }
}

static void game_reset(GameState* s) {
    tak_init_tables();
    bp_zero(s, sizeof(*s));
    s->stones[0] = TAK_INIT_ST;
    s->stones[1] = TAK_INIT_ST;
    s->caps[0]   = TAK_INIT_CAP;
    s->caps[1]   = TAK_INIT_CAP;
    s->turn      = 0;
    s->last_fr   = -1;
    s->last_to   = -1;
}

static int game_is_terminal(const GameState* s, float* out_val) {
    if (s->winner == 0) return 0;
    if (s->winner == 3) { *out_val = 0.0f; return 1; }
    *out_val = ((int)s->winner == (int)s->turn + 1) ? 1.0f : -1.0f;
    return 1;
}

static int tak_slide_legal(const GameState* s, int fr, int dir, int cnt, uint32_t dmask) {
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
        r += dr; c += dc;
        if (r < 0 || r >= TAK_N || c < 0 || c >= TAK_N) return 0;
        int sq = r * TAK_N + c;
        rem -= drop;
        if (s->height[sq] > 0) {
            if (s->height[sq] + drop > TAK_MAX_STACK) return 0;
            uint8_t tpt = s->top_pt[sq];
            if (tpt == PT_CAP) return 0; // Cannot move onto a Capstone
            if (tpt == PT_WALL) {
                // Only legal if the VERY LAST single piece being dropped is our Capstone!
                if (!(top_is_cap && rem == 0 && drop == 1)) return 0;
            }
        }
    }
    if (rem != 0) return 0;
    if (step < 4 && (dmask >> (step * 3)) != 0u) return 0;
    return 1;
}

static int game_gen_moves(const GameState* s, uint32_t* out_moves) {
    tak_init_tables();
    if (s->winner != 0) return 0;
    int n = 0;

    // Opening Swap phase (plies 0 & 1): MUST place an opponent's Flat Stone on any empty square
    if (s->ply < 2) {
        for (int sq = 0; sq < TAK_CELLS; ++sq) {
            if (s->height[sq] == 0) out_moves[n++] = MV_PLACE(sq, PT_FLAT);
        }
        return n;
    }

    uint8_t me = s->turn;
    // 1. Placements on empty squares
    int has_st = s->stones[me] > 0;
    int has_cp = s->caps[me] > 0;
    for (int sq = 0; sq < TAK_CELLS; ++sq) {
        if (s->height[sq] != 0) continue;
        if (has_st && n < GAME_MAX_LEGAL) out_moves[n++] = MV_PLACE(sq, PT_FLAT);
        if (has_cp && n < GAME_MAX_LEGAL) out_moves[n++] = MV_PLACE(sq, PT_CAP);
        if (has_st && n < GAME_MAX_LEGAL) out_moves[n++] = MV_PLACE(sq, PT_WALL);
    }

    // 2. Stack slides from squares controlled by `me`
    for (int fr = 0; fr < TAK_CELLS; ++fr) {
        int h = s->height[fr];
        if (h <= 0 || tak_top_col(s, fr) != me) continue;
        int max_c = h < 5 ? h : 5;
        int fr_r = fr / TAK_N, fr_c = fr % TAK_N;
        for (int dir = 0; dir < 4; ++dir) {
            int max_dist = (dir == 0) ? fr_r : (dir == 1) ? (TAK_N - 1 - fr_c) : (dir == 2) ? (TAK_N - 1 - fr_r) : fr_c;
            if (max_dist <= 0) continue;
            for (int cnt = 1; cnt <= max_c; ++cnt) {
                int nc = g_ncomps[cnt];
                for (int ci = 0; ci < nc; ++ci) {
                    if (g_comps[cnt][ci].steps > max_dist) continue;
                    uint16_t dm = g_comps[cnt][ci].dmask;
                    if (tak_slide_legal(s, fr, dir, cnt, dm)) {
                        if (n < GAME_MAX_LEGAL) out_moves[n++] = MV_SLIDE(fr, dir, cnt, dm);
                    }
                }
            }
        }
    }
    return n;
}

static int game_apply_move(GameState* s, uint32_t mv) {
    tak_init_tables();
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
            s->top_pt[fr] = PT_FLAT; // Uncovered buried stone is ALWAYS a Flat Stone!
        }

        int r = fr / TAK_N, c = fr % TAK_N;
        int dr = TAK_DR[dir], dc = TAK_DC[dir];
        int rem = cnt, shift = 0, last_sq = fr;
        for (int step = 0; step < 4 && rem > 0; ++step) {
            int drop = (int)((dmask >> (step * 3)) & 7u);
            r += dr; c += dc;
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

static uint64_t game_hash(const GameState* s) {
    uint64_t h = bp_mix64((uint64_t)s->turn | ((uint64_t)(s->ply < 2 ? 1 : 0) << 2)
                        | ((uint64_t)s->stones[0] << 8) | ((uint64_t)s->stones[1] << 16));
    for (int sq = 0; sq < TAK_CELLS; ++sq) {
        if (s->height[sq] > 0) {
            uint64_t sh = bp_mix64(s->stack[sq] ^ ((uint64_t)(sq + 1) * 0x9E3779B97F4A7C15ULL));
            uint64_t meta = ((uint64_t)s->height[sq] << 8) | ((uint64_t)s->top_pt[sq] << 16) | (uint64_t)(sq + 1);
            h ^= bp_mix64(sh ^ meta);
        }
    }
    return h;
}

// 14 canonical planes [14, 5, 5] from side-to-move perspective
static void game_encode_planes(const GameState* s, uint8_t* out_u8) {
    bp_zero(out_u8, (size_t)(14 * TAK_CELLS));
    uint8_t me = s->turn;
    uint8_t swap_flag = (s->ply < 2) ? 1u : 0u;
    for (int sq = 0; sq < TAK_CELLS; ++sq) {
        int h = s->height[sq];
        if (h == 0) {
            out_u8[6 * TAK_CELLS + sq] = 1;
        } else {
            uint8_t tc = tak_top_col(s, sq);
            uint8_t tp = s->top_pt[sq];
            int mine = (tc == me);
            out_u8[((mine ? 0 : 3) + tp) * TAK_CELLS + sq] = 1;
            if (h >= 2) {
                out_u8[(mine ? 7 : 8) * TAK_CELLS + sq] = 1;
                uint64_t mask_all = (1ULL << (h - 1)) - 1ULL;
                uint64_t below = s->stack[sq] & mask_all;
                uint64_t p1_below = below;
                uint64_t p0_below = (~below) & mask_all;
                if ((me == 0 ? p0_below : p1_below) != 0ULL) out_u8[9 * TAK_CELLS + sq] = 1;
                if ((me == 0 ? p1_below : p0_below) != 0ULL) out_u8[10 * TAK_CELLS + sq] = 1;
            }
            if (tp != PT_WALL) out_u8[(mine ? 11 : 12) * TAK_CELLS + sq] = 1;
        }
        out_u8[13 * TAK_CELLS + sq] = swap_flag;
    }
}

// Destination square of a slide move
static inline int tak_slide_dest(uint32_t mv) {
    int fr = MV_SL_FR(mv), dir = MV_SL_DIR(mv), cnt = MV_SL_CNT(mv);
    uint32_t dm = MV_SL_DMASK(mv);
    int steps = 0, rem = cnt;
    for (int i = 0; i < 4 && rem > 0; ++i) { rem -= (int)((dm >> (i * 3)) & 7u); ++steps; }
    int r = fr / TAK_N + TAK_DR[dir] * steps;
    int c = fr % TAK_N + TAK_DC[dir] * steps;
    return r * TAK_N + c;
}

// Map 25 spatial PerSite logits + piece-role priors -> all legal Tak moves!
static inline void game_compute_priors(const GameState* s, int b, const uint32_t* moves, int nm,
                                       float* out_priors, float inv_t) {
    const float* lg = &g_batch_logits[b * (BP_MAX_N + 1)];
    float mx = -1e30f;
    for (int i = 0; i < nm; ++i) {
        uint32_t mv = moves[i];
        float sc;
        if (!MV_IS_SLIDE(mv)) {
            int sq = MV_PLACE_SQ(mv);
            uint8_t pt = MV_PLACE_PT(mv);
            float bias = (pt == PT_FLAT) ? 0.55f : ((pt == PT_CAP) ? (s->ply >= 6 ? 0.35f : -0.35f) : -0.30f);
            sc = (lg[sq] + bias) * inv_t;
        } else {
            int fr = MV_SL_FR(mv);
            int to = tak_slide_dest(mv);
            int cap_crush = (s->height[to] > 0 && s->top_pt[to] == PT_WALL) ? 1 : 0;
            int enemy_cap = (s->height[to] > 0 && tak_top_col(s, to) != s->turn) ? 1 : 0;
            float bonus = (cap_crush ? 0.45f : 0.0f) + (enemy_cap ? 0.25f : -0.15f);
            sc = (0.65f * lg[to] + 0.35f * lg[fr] + bonus) * inv_t;
        }
        out_priors[i] = sc;
        if (sc > mx) mx = sc;
    }
    bp_softmax_inplace(out_priors, nm, mx);
}

// Check if `side` has any immediate 1-ply Road Win!
static int tak_find_road_win(const GameState* s, uint32_t* out_mv) {
    uint32_t mvs[GAME_MAX_LEGAL];
    int nm = game_gen_moves(s, mvs);
    uint8_t want = (uint8_t)(s->turn + 1);
    for (int i = 0; i < nm; ++i) {
        GameState nxt = *s;
        game_apply_move(&nxt, mvs[i]);
        if (nxt.winner == want && nxt.win_type == 1) {
            if (out_mv) *out_mv = mvs[i];
            return 1;
        }
    }
    return 0;
}

// Check if side-to-move is currently facing a "Tak!" (opponent has a 1-ply road win if they moved now)
static int tak_is_under_threat(const GameState* s) {
    if (s->winner != 0 || s->ply < 6) return 0;
    GameState opp_st = *s;
    opp_st.turn = (uint8_t)(1 - s->turn);
    return tak_find_road_win(&opp_st, 0);
}

// Built-in Tactical Solver:
//   1) Immediate 1-ply Road Win -> play instantly!
//   2) If only 1 legal move survives an opponent's Tak threat, play it!
static inline int32_t game_try_solver(const GameState* s, int mode) {
    if (mode <= 0 || s->winner != 0 || s->ply < 4) return -1;
    uint32_t win_mv = 0;
    if (tak_find_road_win(s, &win_mv)) return (int32_t)win_mv;
    if (tak_is_under_threat(s)) {
        uint32_t mvs[GAME_MAX_LEGAL];
        int nm = game_gen_moves(s, mvs);
        uint32_t safe_mv = 0;
        int safe_cnt = 0;
        for (int i = 0; i < nm; ++i) {
            GameState nxt = *s;
            game_apply_move(&nxt, mvs[i]);
            if (nxt.winner == (uint8_t)(s->turn + 1)) return (int32_t)mvs[i];
            if (nxt.winner != 0) continue;
            if (!tak_find_road_win(&nxt, 0)) {
                safe_mv = mvs[i];
                ++safe_cnt;
                if (safe_cnt > 1) break; // Let MCTS pick the best among multiple defenses!
            }
        }
        if (safe_cnt == 1) return (int32_t)(safe_mv | 0x20000000u); // bit 29 marks Forced Tak Block (non-winning)
    }
    return -1;
}

// UI State Buffer Layout:
//   [0..15]: turn(1=Ivory,2=Ebony), ply, winner(0/1/2/3), win_type(0/1=road/2=flat/3=draw),
//            terminal, stones0, caps0, stones1, caps1, flats0, flats1, last_fr, last_to,
//            under_tak, num_legal, pad
//   [16..40]: 25 packed square words:
//            bits[0..19]=top min(h,20) stack colors(bottom=0), bits[20..21]=top_pt, bits[22..27]=true height(0..43), bit28=win_road
//   [41..41+num_legal-1]: all exact legal uint32_t move IDs!
static void game_write_ui_state(const GameState* s, int32_t* out) {
    tak_init_tables();
    int f0 = 0, f1 = 0;
    tak_count_flats(s, &f0, &f1);
    uint32_t mvs[GAME_MAX_LEGAL];
    int nm = game_gen_moves(s, mvs);
    uint32_t win_chain = 0u;
    if (s->winner == 1 || s->winner == 2) {
        if (s->win_type == 1) tak_check_road(tak_road_mask_for(s, (uint8_t)(s->winner - 1)), &win_chain);
    }

    out[0]  = (int32_t)(s->turn + 1);
    out[1]  = (int32_t)s->ply;
    out[2]  = (int32_t)s->winner;
    out[3]  = (int32_t)s->win_type;
    out[4]  = (s->winner != 0) ? 1 : 0;
    out[5]  = (int32_t)s->stones[0];
    out[6]  = (int32_t)s->caps[0];
    out[7]  = (int32_t)s->stones[1];
    out[8]  = (int32_t)s->caps[1];
    out[9]  = (int32_t)f0;
    out[10] = (int32_t)f1;
    out[11] = (int32_t)s->last_fr;
    out[12] = (int32_t)s->last_to;
    out[13] = (s->winner == 0 && tak_is_under_threat(s)) ? 1 : 0;
    out[14] = (int32_t)nm;
    out[15] = 0;

    for (int sq = 0; sq < TAK_CELLS; ++sq) {
        int h = s->height[sq];
        uint64_t bits = s->stack[sq];
        if (h > 20) {
            bits >>= (h - 20);
        }
        uint32_t word = ((uint32_t)bits & 0xFFFFFu)
                      | (((uint32_t)s->top_pt[sq] & 3u) << 20)
                      | (((uint32_t)h & 63u) << 22)
                      | (((win_chain >> sq) & 1u) << 28);
        out[16 + sq] = (int32_t)word;
    }
    for (int i = 0; i < nm; ++i) out[41 + i] = (int32_t)mvs[i];
}

#include "bp_sdk_main.h"
