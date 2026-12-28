// =============================================================================
// BoardPack SDK Plugin :: Santorini (5x5 Isometric 3D Tower-Building Game)
// Built strictly with `#include "bp_sdk.h"` and `#include "bp_sdk_main.h"`!
//
// Rules (Official Classic 5x5 Santorini):
//   - 5x5 Aegean island; each tile builds from Ground (0) -> L1 -> L2 -> L3 -> Dome (4).
//   - Setup (Plies 0..3): Azure (P1) and Terracotta (P2) alternate placing 2 Builders each.
//   - Normal Turn (Ply >= 4):
//       1. Move 1 of your Builders to any unoccupied adjacent square (8 directions)
//          that is NOT a Dome (< 4) and at most 1 floor higher (level[to] <= level[fr] + 1).
//       2. If you step onto a Level 3 roof, you WIN IMMEDIATELY (no build needed)!
//       3. Otherwise, that SAME Builder MUST build +1 floor (or Dome on L3) on any
//          unoccupied non-Dome adjacent square around its new position.
//   - If a player has no legal Move+Build on their turn, they lose immediately.
// =============================================================================
#include "bp_sdk.h"

#define SAN_N           5
#define SAN_CELLS       25
#define SAN_NO_BUILD    31u
#define GAME_MAX_LEGAL  160
#define BP_CUSTOM_PRIORS
#define BP_HAS_SOLVER
#define BP_GAME_UI_INTS 256

// Move packing (uint32_t):
//   Setup (ply < 4): mv = sq (0..24, bit 15 = 0)
//   Step  (ply >=4): 0x8000 | (fr & 31) | ((to & 31) << 5) | ((bld & 31) << 10)
//                    bld = 31 (SAN_NO_BUILD) when level[to] == 3 (instant win!)
#define MV_IS_STEP(m)  (((m) >> 15) & 1u)
#define MV_SETUP(sq)   ((uint32_t)(sq) & 31u)
#define MV_STEP(f,t,b) (0x8000u | ((uint32_t)(f) & 31u) | (((uint32_t)(t) & 31u) << 5) | (((uint32_t)(b) & 31u) << 10))
#define MV_FR(m)       ((int)((m) & 31u))
#define MV_TO(m)       ((int)(((m) >> 5) & 31u))
#define MV_BLD(m)      ((int)(((m) >> 10) & 31u))

typedef struct {
    uint8_t  level[SAN_CELLS]; // 0=ground, 1=L1, 2=L2, 3=L3, 4=Dome
    int8_t   workers[2][2];    // [0]=Azure (P1), [1]=Terracotta (P2); -1 if unplaced
    uint8_t  turn;             // 1=Azure, 2=Terracotta
    uint8_t  winner;           // 0=none, 1=P1, 2=P2
    uint8_t  win_type;         // 0=none, 1=Ascended L3, 2=Opponent Trapped
    uint8_t  pad;
    uint16_t ply;
    int8_t   last_from;
    int8_t   last_to;
    int8_t   last_bld;
    int8_t   pad2;
} GameState;

static inline uint32_t san_occ_mask(const GameState* s) {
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

// Bitmask of empty Level-3 squares that player `p_idx` (0 or 1) can step onto for a 1-move win!
static uint32_t san_l3_threat_mask(const GameState* s, int p_idx) {
    if (s->ply < 4 || s->winner != 0) return 0u;
    uint32_t occ = san_occ_mask(s);
    uint32_t thr = 0u;
    for (int w = 0; w < 2; ++w) {
        int fr = s->workers[p_idx][w];
        if (fr < 0 || s->level[fr] < 2) continue;
        uint32_t nb = san_adj_mask(fr) & ~occ;
        while (nb) {
            int to = bp_ctz64((uint64_t)nb);
            nb &= nb - 1u;
            if (s->level[to] == 3) thr |= (1u << (uint32_t)to);
        }
    }
    return thr;
}

static int san_has_any_move(const GameState* s) {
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
            int to = bp_ctz64((uint64_t)nb);
            nb &= nb - 1u;
            int ht = (int)s->level[to];
            if (ht >= 4 || ht > max_h) continue;
            if (ht == 3) return 1; // instant win!
            uint32_t occ2 = (occ & ~(1u << (uint32_t)fr)) | (1u << (uint32_t)to);
            uint32_t bnb = san_adj_mask(to) & ~occ2;
            while (bnb) {
                int bld = bp_ctz64((uint64_t)bnb);
                bnb &= bnb - 1u;
                if (s->level[bld] < 4) return 1;
            }
        }
    }
    return 0;
}

static void game_reset(GameState* s) {
    bp_zero(s, sizeof(*s));
    s->workers[0][0] = -1; s->workers[0][1] = -1;
    s->workers[1][0] = -1; s->workers[1][1] = -1;
    s->turn = 1;
    s->last_from = -1;
    s->last_to = -1;
    s->last_bld = -1;
}

static int game_is_terminal(const GameState* s, float* out_val) {
    if (s->winner != 0) {
        *out_val = (s->winner == s->turn) ? 1.0f : -1.0f;
        return 1;
    }
    if (s->ply >= 220) {
        *out_val = 0.0f;
        return 1;
    }
    if (s->ply >= 4 && !san_has_any_move(s)) {
        *out_val = -1.0f; // side to move is trapped!
        return 1;
    }
    return 0;
}

static int game_gen_moves(const GameState* s, uint32_t* out_moves) {
    if (s->winner != 0 || s->ply >= 220) return 0;
    uint32_t occ = san_occ_mask(s);
    int n = 0;

    // Setup phase (Plies 0..3): place builder on any empty square (center-first order)
    if (s->ply < 4) {
        static const uint8_t order[25] = {
            12, 6, 7, 8, 11, 13, 16, 17, 18,
            1, 2, 3, 5, 9, 10, 14, 15, 19, 21, 22, 23,
            0, 4, 20, 24
        };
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
            int to = bp_ctz64((uint64_t)nb);
            nb &= nb - 1u;
            int ht = (int)s->level[to];
            if (ht >= 4 || ht > max_h) continue;
            if (ht == 3) {
                if (n < GAME_MAX_LEGAL) out_moves[n++] = MV_STEP(fr, to, SAN_NO_BUILD);
                continue;
            }
            uint32_t occ2 = (occ & ~(1u << (uint32_t)fr)) | (1u << (uint32_t)to);
            uint32_t bnb = san_adj_mask(to) & ~occ2;
            while (bnb) {
                int bld = bp_ctz64((uint64_t)bnb);
                bnb &= bnb - 1u;
                if (s->level[bld] < 4 && n < GAME_MAX_LEGAL) {
                    out_moves[n++] = MV_STEP(fr, to, bld);
                }
            }
        }
    }
    return n;
}

static int game_apply_move(GameState* s, uint32_t mv) {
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
    int w_idx = (s->workers[me][0] == fr) ? 0 : ((s->workers[me][1] == fr) ? 1 : -1);
    if (w_idx < 0) return 0;
    if (occ & (1u << (uint32_t)to)) return 0;
    if (!(san_adj_mask(fr) & (1u << (uint32_t)to))) return 0;
    if (s->level[to] >= 4 || (int)s->level[to] > (int)s->level[fr] + 1) return 0;

    // Instant Level-3 ascent win!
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

    // Normal Move + Build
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

    // Check if the next player is completely trapped (no legal moves)
    if (!san_has_any_move(s)) {
        s->winner = (uint8_t)(3 - s->turn);
        s->win_type = 2;
    }
    return 1;
}

static uint64_t game_hash(const GameState* s) {
    uint64_t h = bp_mix64((uint64_t)s->turn ^ ((uint64_t)(s->ply < 4 ? s->ply : 4) << 8));
    for (int i = 0; i < SAN_CELLS; ++i) {
        if (s->level[i]) h ^= bp_mix64((uint64_t)(i * 7 + s->level[i]) + 0x9E3779B97F4A7C15ULL);
    }
    // Order-invariant hash over each player's 2 workers
    for (int p = 0; p < 2; ++p) {
        int a = s->workers[p][0], b = s->workers[p][1];
        if (a > b) { int t = a; a = b; b = t; }
        h ^= bp_mix64((uint64_t)((p + 1) * 1024 + (a + 2) * 32 + (b + 2)) + 0x517CC1B727220A95ULL);
    }
    return h;
}

// 14 Canonical [14, 5, 5] Neural Feature Planes:
//   [0]=my workers, [1]=opp workers, [2..6]=height 0..4 (Dome),
//   [7]=my reachable move squares, [8]=opp reachable move squares,
//   [9]=my L2 workers, [10]=opp L2 workers, [11]=setup phase,
//   [12]=buildable non-Dome empty squares, [13]=side-to-move (P1=1)
static void game_encode_planes(const GameState* s, uint8_t* out_u8) {
    bp_zero(out_u8, (size_t)(14 * SAN_CELLS));
    int me = (int)s->turn - 1;
    int op = 1 - me;
    uint32_t occ = san_occ_mask(s);

    uint32_t my_reach = 0u, op_reach = 0u;
    for (int w = 0; w < 2; ++w) {
        int mf = s->workers[me][w];
        if (mf >= 0) {
            out_u8[0 * SAN_CELLS + mf] = 1;
            if (s->level[mf] == 2) out_u8[9 * SAN_CELLS + mf] = 1;
            uint32_t nb = san_adj_mask(mf) & ~occ;
            while (nb) {
                int to = bp_ctz64((uint64_t)nb); nb &= nb - 1u;
                if (s->level[to] < 4 && (int)s->level[to] <= (int)s->level[mf] + 1) my_reach |= (1u << (uint32_t)to);
            }
        }
        int of = s->workers[op][w];
        if (of >= 0) {
            out_u8[1 * SAN_CELLS + of] = 1;
            if (s->level[of] == 2) out_u8[10 * SAN_CELLS + of] = 1;
            uint32_t nb = san_adj_mask(of) & ~occ;
            while (nb) {
                int to = bp_ctz64((uint64_t)nb); nb &= nb - 1u;
                if (s->level[to] < 4 && (int)s->level[to] <= (int)s->level[of] + 1) op_reach |= (1u << (uint32_t)to);
            }
        }
    }

    uint8_t is_setup = (s->ply < 4) ? 1 : 0;
    uint8_t is_p1 = (s->turn == 1) ? 1 : 0;
    for (int i = 0; i < SAN_CELLS; ++i) {
        int lv = (int)s->level[i];
        if (lv >= 0 && lv <= 4) out_u8[(2 + lv) * SAN_CELLS + i] = 1;
        if (my_reach & (1u << (uint32_t)i)) out_u8[7 * SAN_CELLS + i] = 1;
        if (op_reach & (1u << (uint32_t)i)) out_u8[8 * SAN_CELLS + i] = 1;
        out_u8[11 * SAN_CELLS + i] = is_setup;
        if (lv < 4 && !(occ & (1u << (uint32_t)i))) out_u8[12 * SAN_CELLS + i] = 1;
        out_u8[13 * SAN_CELLS + i] = is_p1;
    }
}

// Custom PerSite + Santorini tactical prior mapper
static inline void game_compute_priors(const GameState* s, int b, const uint32_t* moves, int nm,
                                       float* out_priors, float inv_t) {
    const float* lg = &g_batch_logits[b * (BP_MAX_N + 1)];
    int op = 2 - (int)s->turn;
    uint32_t opp_thr = san_l3_threat_mask(s, op);
    uint32_t opp_nb2 = 0u;
    if (s->ply >= 4) {
        for (int w = 0; w < 2; ++w) {
            int of = s->workers[op][w];
            if (of >= 0 && s->level[of] >= 2) opp_nb2 |= san_adj_mask(of);
        }
    }

    float mx = -1e30f;
    for (int i = 0; i < nm; ++i) {
        uint32_t mv = moves[i];
        float sc;
        if (!MV_IS_STEP(mv)) {
            sc = lg[mv & 31u];
        } else {
            int fr = MV_FR(mv), to = MV_TO(mv), bld = MV_BLD(mv);
            if (bld == (int)SAN_NO_BUILD) {
                sc = 8.0f + lg[to]; // Immediate L3 win!
            } else {
                int hfr = (int)s->level[fr], hto = (int)s->level[to], hb = (int)s->level[bld];
                sc = lg[to] + 0.55f * lg[bld] - 0.12f * lg[fr];
                // Climbing reward
                if (hto > hfr) sc += (hto == 2) ? 0.65f : 0.28f;
                else if (hto < hfr) sc -= 0.18f * (float)(hfr - hto);
                // Blocking an opponent L3 win threat with a Dome!
                if ((opp_thr & (1u << (uint32_t)bld)) && hb == 3) sc += 2.2f;
                // Don't blindly build an L3 right next to an opponent L2 builder!
                if (hb == 2 && (opp_nb2 & (1u << (uint32_t)bld))) sc -= 1.35f;
                // Building L3 next to our own new L2 spot creates an immediate win threat!
                if (hb == 2 && hto == 2 && !(opp_nb2 & (1u << (uint32_t)bld))) sc += 0.85f;
            }
        }
        sc *= inv_t;
        out_priors[i] = sc;
        if (sc > mx) mx = sc;
    }
    bp_softmax_inplace(out_priors, nm, mx);
}

// 1-Ply Santorini Tactical Solver (+Dome Check):
//   1. Immediate ascent to Level 3 (or trapping opponent in 1 move) -> play immediately!
//   2. If opponent threatens a 1-move L3 win and we have a UNIQUE safe move (e.g. forced Dome cap) -> play immediately!
static int32_t game_try_solver(const GameState* s, int mode) {
    if (mode <= 0 || s->winner != 0 || s->ply < 4) return -1;
    uint32_t moves[GAME_MAX_LEGAL];
    int nm = game_gen_moves(s, moves);
    if (nm <= 0) return -1;

    // 1. Check immediate win (L3 ascent or trapping opponent)
    for (int i = 0; i < nm; ++i) {
        if (MV_BLD(moves[i]) == (int)SAN_NO_BUILD) return (int32_t)moves[i];
        GameState tmp = *s;
        if (game_apply_move(&tmp, moves[i]) && tmp.winner == s->turn) return (int32_t)moves[i];
    }

    // 2. Check if opponent threatens immediate L3 win right now -> find safe defenses
    int op = 2 - (int)s->turn;
    uint32_t thr = san_l3_threat_mask(s, op);
    if (thr) {
        int safe_cnt = 0;
        uint32_t last_safe = 0u;
        for (int i = 0; i < nm; ++i) {
            GameState tmp = *s;
            if (!game_apply_move(&tmp, moves[i])) continue;
            if (san_l3_threat_mask(&tmp, op) == 0u) {
                safe_cnt++;
                last_safe = moves[i];
            }
        }
        if (safe_cnt == 1) return (int32_t)(last_safe | 0x10000u); // bit 16 marks Forced Dome Defense (non-winning)
    }
    return -1;
}

// Export full UI state + exact legal move list to JS isometric 3D diorama
static void game_write_ui_state(const GameState* s, int32_t* out) {
    float tv = 0.0f;
    int term = game_is_terminal(s, &tv);
    int w_out = (int)s->winner;
    int wt_out = (int)s->win_type;
    if (term && w_out == 0 && s->ply < 220) {
        w_out = (int)(3 - s->turn);
        wt_out = 2;
    }
    int max_h[2] = {0, 0};
    for (int p = 0; p < 2; ++p) {
        for (int w = 0; w < 2; ++w) {
            int sq = s->workers[p][w];
            if (sq >= 0 && (int)s->level[sq] > max_h[p]) max_h[p] = (int)s->level[sq];
        }
    }
    int domes = 0;
    for (int i = 0; i < SAN_CELLS; ++i) if (s->level[i] == 4) domes++;

    int op = 2 - (int)s->turn;
    uint32_t thr = (!term && s->ply >= 4) ? san_l3_threat_mask(s, op) : 0u;

    uint32_t moves[GAME_MAX_LEGAL];
    int nm = term ? 0 : game_gen_moves(s, moves);

    out[0]  = s->turn;
    out[1]  = s->ply;
    out[2]  = w_out;
    out[3]  = wt_out;
    out[4]  = term;
    out[5]  = s->last_from;
    out[6]  = s->last_to;
    out[7]  = s->last_bld;
    out[8]  = s->workers[0][0];
    out[9]  = s->workers[0][1];
    out[10] = s->workers[1][0];
    out[11] = s->workers[1][1];
    out[12] = max_h[0];
    out[13] = max_h[1];
    out[14] = domes;
    out[15] = (int32_t)thr;
    out[16] = nm;
    for (int i = 0; i < SAN_CELLS; ++i) out[17 + i] = s->level[i];
    for (int i = 0; i < nm; ++i) out[42 + i] = (int32_t)moves[i];
}

#include "bp_sdk_main.h"
