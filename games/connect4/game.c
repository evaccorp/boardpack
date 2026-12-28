// =============================================================================
// BoardPack SDK Reference Plugin :: Connect Four (6x7)
// Demonstrates building a complete WebGL2 + WASM SIMD128 + Native RL game
// using ONLY `#include "bp_sdk.h"` and `#include "bp_sdk_main.h"`!
// =============================================================================
#include "bp_sdk.h"

#define C4_R 6
#define C4_C 7
#define C4_N 42
#define GAME_MAX_LEGAL 8
#define BP_CUSTOM_PRIORS
#define BP_HAS_SOLVER

// Standard bitboard layout: column c uses bits [c*7 .. c*7 + 5] (bit c*7 + 6 is sentinel 0!)
// row 0 = bottom, row 5 = top in bitboard; UI & neural planes use row 0 = top, row 5 = bottom.
typedef struct {
    uint64_t bb[2];     // bb[0]=P1 (Crimson), bb[1]=P2 (Gold)
    uint8_t  height[7]; // number of discs in each column (0..6)
    uint8_t  turn;      // 1 or 2
    uint8_t  winner;    // 0=none, 1=P1, 2=P2
    uint8_t  ply;
    int8_t   last_sq;   // 0..41 top-row-first index, or -1
} GameState;

static inline int c4_has_won(uint64_t m) {
    uint64_t y;
    y = m & (m >> 7); if (y & (y >> 14)) return 1; // horizontal
    y = m & (m >> 6); if (y & (y >> 12)) return 1; // diag down-right
    y = m & (m >> 8); if (y & (y >> 16)) return 1; // diag up-right
    y = m & (m >> 1); if (y & (y >> 2))  return 1; // vertical
    return 0;
}

static void game_reset(GameState* s) {
    bp_zero(s, sizeof(*s));
    s->turn = 1;
    s->last_sq = -1;
}

static int game_is_terminal(const GameState* s, float* out_val) {
    if (s->winner != 0) {
        *out_val = (s->winner == s->turn) ? 1.0f : -1.0f;
        return 1;
    }
    if (s->ply >= C4_N) {
        *out_val = 0.0f;
        return 1;
    }
    return 0;
}

static int game_gen_moves(const GameState* s, uint32_t* out_moves) {
    if ((s->turn != 1 && s->turn != 2) || s->winner != 0 || s->ply >= C4_N) return 0;
    static const uint32_t order[7] = {3, 2, 4, 1, 5, 0, 6}; // center-first ordering
    int n = 0;
    for (int i = 0; i < 7; ++i) {
        uint32_t c = order[i];
        if (s->height[c] < C4_R) out_moves[n++] = c;
    }
    return n;
}

static int game_apply_move(GameState* s, uint32_t mv) {
    if ((s->turn != 1 && s->turn != 2) || mv >= C4_C || s->winner != 0 || s->ply >= C4_N || s->height[mv] >= C4_R) return 0;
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

static uint64_t game_hash(const GameState* s) {
    uint64_t h = bp_mix64(s->bb[0] ^ 0xA17C9B5E3F12D409ULL);
    h ^= bp_mix64(s->bb[1] + 0x517CC1B727220A95ULL);
    return bp_mix64(h ^ (uint64_t)s->turn);
}

// Encode canonical [3, 6, 7] planes: [0]=my discs, [1]=opp discs, [2]=playable drop cells
static void game_encode_planes(const GameState* s, uint8_t* out_u8) {
    bp_zero(out_u8, (size_t)(3 * C4_N));
    if (s->turn != 1 && s->turn != 2) return;
    uint64_t my  = s->bb[s->turn - 1];
    uint64_t opp = s->bb[2 - s->turn];
    for (int c = 0; c < C4_C; ++c) {
        for (int r_bot = 0; r_bot < C4_R; ++r_bot) {
            uint64_t bit = 1ULL << (c * 7 + r_bot);
            int sq = ((C4_R - 1) - r_bot) * C4_C + c;
            if (my & bit)  out_u8[0 * C4_N + sq] = 1;
            else if (opp & bit) out_u8[1 * C4_N + sq] = 1;
        }
        if (s->height[c] < C4_R) {
            int sq_drop = ((C4_R - 1) - s->height[c]) * C4_C + c;
            out_u8[2 * C4_N + sq_drop] = 1;
        }
    }
}

// Map spatial PerSite neural logits at each column's landing square -> column priors!
static inline void game_compute_priors(const GameState* s, int b, const uint32_t* moves, int nm,
                                       float* out_priors, float inv_t) {
    const float* lg = &g_batch_logits[b * (BP_MAX_N + 1)];
    float mx = -1e30f;
    for (int i = 0; i < nm; ++i) {
        int c = (int)moves[i];
        int r_top = (C4_R - 1) - (int)s->height[c];
        int sq = r_top * C4_C + c;
        float sc = lg[sq] * inv_t;
        out_priors[i] = sc;
        if (sc > mx) mx = sc;
    }
    bp_softmax_inplace(out_priors, nm, mx);
}

// Fast 1-ply immediate win & forced block tactical solver!
static inline int32_t game_try_solver(const GameState* s, int mode) {
    if (mode <= 0 || (s->turn != 1 && s->turn != 2) || s->winner != 0 || s->ply >= C4_N) return -1;
    int us = (int)s->turn - 1, them = 1 - us;
    // 1. Immediate winning drop
    for (int c = 0; c < C4_C; ++c) {
        if (s->height[c] >= C4_R) continue;
        uint64_t bit = 1ULL << (c * 7 + s->height[c]);
        if (c4_has_won(s->bb[us] | bit)) return c;
    }
    // 2. Must block opponent's immediate winning drop
    for (int c = 0; c < C4_C; ++c) {
        if (s->height[c] >= C4_R) continue;
        uint64_t bit = 1ULL << (c * 7 + s->height[c]);
        if (c4_has_won(s->bb[them] | bit)) return c;
    }
    return -1;
}

// Mark exact 4-in-a-row cells for winning glow in UI
static void c4_mark_win_cells(uint64_t m, int32_t* wmask) {
    static const int dr[4] = {0, 1, 1, -1};
    static const int dc[4] = {1, 0, 1,  1};
    for (int r = 0; r < C4_R; ++r) {
        for (int c = 0; c < C4_C; ++c) {
            for (int d = 0; d < 4; ++d) {
                int ok = 1;
                for (int k = 0; k < 4; ++k) {
                    int nr = r + dr[d] * k, nc = c + dc[d] * k;
                    if (nr < 0 || nr >= C4_R || nc < 0 || nc >= C4_C) { ok = 0; break; }
                    int rb = (C4_R - 1) - nr;
                    if (!(m & (1ULL << (nc * 7 + rb)))) { ok = 0; break; }
                }
                if (ok) {
                    for (int k = 0; k < 4; ++k) wmask[(r + dr[d] * k) * C4_C + (c + dc[d] * k)] = 1;
                }
            }
        }
    }
}

// UI state layout: [turn, ply, winner, terminal, last_sq, h0..h6, board[42], wmask[42]]
static void game_write_ui_state(const GameState* s, int32_t* out) {
    out[0] = s->turn;
    out[1] = s->ply;
    out[2] = s->winner;
    out[3] = (s->winner != 0 || s->ply >= C4_N) ? 1 : 0;
    out[4] = s->last_sq;
    for (int c = 0; c < C4_C; ++c) out[5 + c] = s->height[c];
    for (int c = 0; c < C4_C; ++c) {
        for (int r_bot = 0; r_bot < C4_R; ++r_bot) {
            uint64_t bit = 1ULL << (c * 7 + r_bot);
            int sq = ((C4_R - 1) - r_bot) * C4_C + c;
            out[12 + sq] = (s->bb[0] & bit) ? 1 : ((s->bb[1] & bit) ? 2 : 0);
        }
    }
    if (s->winner != 0) c4_mark_win_cells(s->bb[s->winner - 1], &out[12 + C4_N]);
}

#include "bp_sdk_main.h"
