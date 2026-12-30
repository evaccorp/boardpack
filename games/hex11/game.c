// =============================================================================
// BoardPack :: Unified Hex NxN Freestanding WASM Engine (-DHEX_N=9 or -DHEX_N=11)
// Links ctrl1_common.h + ctrl1_mcts.h (zero external imports!)
//   - P1 (color 1, Red) connects Top (r=0) <-> Bottom (r=N-1)
//   - P2 (color 2, Blue) connects Left (c=0) <-> Right (c=N-1)
//   - Canonical planes: P2 transposes (r,c)->(c,r) and swaps my/opp (exact KataHex/SpinorFlow match)
//   - Supports Swap/Pie rule on ply 1, winning chain extraction, 1-ply Win & Save-Bridge solver!
// =============================================================================

#include "ctrl1_common.h"

#ifndef HEX_N
#define HEX_N 11
#endif

#define HEX_CELLS      (HEX_N * HEX_N)
#define HEX_EDGE_TOP   (HEX_CELLS + 0)
#define HEX_EDGE_BOT   (HEX_CELLS + 1)
#define HEX_EDGE_LEFT  (HEX_CELLS + 2)
#define HEX_EDGE_RIGHT (HEX_CELLS + 3)
#define HEX_EDGE_NONE  (HEX_CELLS + 4)
#define GAME_MAX_LEGAL (HEX_CELLS + 2)

static const int kDr[6] = {-1, -1, 0, +1, +1, 0};
static const int kDc[6] = { 0, +1, +1, 0, -1, -1};

static uint8_t  g_hex_neigh[HEX_CELLS][6];
static uint8_t  g_hex_trans[HEX_CELLS];
static uint64_t g_hex_zob[3][HEX_CELLS];
static uint64_t g_hex_zturn;
static int      g_hex_inited = 0;

static void hex_init_tables(void) {
    if (g_hex_inited) return;
    for (int r = 0; r < HEX_N; ++r) {
        for (int c = 0; c < HEX_N; ++c) {
            int sq = r * HEX_N + c;
            g_hex_trans[sq] = (uint8_t)(c * HEX_N + r);
            for (int d = 0; d < 6; ++d) {
                int nr = r + kDr[d], nc = c + kDc[d];
                if (nr >= 0 && nr < HEX_N && nc >= 0 && nc < HEX_N) g_hex_neigh[sq][d] = (uint8_t)(nr * HEX_N + nc);
                else if (nr < 0 && nc >= 0 && nc < HEX_N) g_hex_neigh[sq][d] = HEX_EDGE_TOP;
                else if (nr >= HEX_N && nc >= 0 && nc < HEX_N) g_hex_neigh[sq][d] = HEX_EDGE_BOT;
                else if (nc < 0 && nr >= 0 && nr < HEX_N) g_hex_neigh[sq][d] = HEX_EDGE_LEFT;
                else if (nc >= HEX_N && nr >= 0 && nr < HEX_N) g_hex_neigh[sq][d] = HEX_EDGE_RIGHT;
                else g_hex_neigh[sq][d] = HEX_EDGE_NONE;
            }
        }
    }
    uint64_t s = 0x9E3779B97F4A7C15ULL;
    for (int p = 0; p < 3; ++p) {
        for (int sq = 0; sq < HEX_CELLS; ++sq) {
            s += 0x9E3779B97F4A7C15ULL;
            uint64_t z = s;
            z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
            z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
            g_hex_zob[p][sq] = z ^ (z >> 31);
        }
    }
    s += 0x9E3779B97F4A7C15ULL;
    uint64_t z = s;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
    g_hex_zturn = z ^ (z >> 31);
    g_hex_inited = 1;
}

typedef struct {
    uint8_t  board[HEX_CELLS];
    uint8_t  parent[HEX_CELLS + 4];
    uint64_t hash;
    uint8_t  turn;      // 1 = Red (Top-Bot), 2 = Blue (Left-Right)
    uint8_t  ply;
    uint8_t  stones;    // stones currently on board (equals ply, or ply - 1 after swap)
    uint8_t  winner;    // 0 = ongoing, 1 = P1, 2 = P2
    int16_t  last_move;
} GameState;

static inline uint8_t hex_find(GameState* s, uint8_t x) {
    while (s->parent[x] != x) { s->parent[x] = s->parent[s->parent[x]]; x = s->parent[x]; }
    return x;
}
static inline uint8_t hex_find_c(const GameState* s, uint8_t x) {
    while (s->parent[x] != x) x = s->parent[x];
    return x;
}
static inline void hex_unite(GameState* s, uint8_t a, uint8_t b) {
    a = hex_find(s, a); b = hex_find(s, b);
    if (a != b) s->parent[a] = b;
}

static void hex_reset(GameState* s) {
    hex_init_tables();
    bp_zero(s->board, HEX_CELLS);
    for (int i = 0; i < HEX_CELLS + 4; ++i) s->parent[i] = (uint8_t)i;
    s->hash = 0ULL;
    s->turn = 1;
    s->ply = 0;
    s->stones = 0;
    s->winner = 0;
    s->last_move = -1;
}

static int hex_play(GameState* s, int sq) {
    if ((s->turn != 1 && s->turn != 2) || s->winner != 0 || sq < 0 || sq >= HEX_CELLS || s->board[sq] != 0) return 0;
    uint8_t p = s->turn;
    s->board[sq] = p;
    const uint8_t* nb = g_hex_neigh[sq];
    if (p == 1) {
        for (int d = 0; d < 6; ++d) {
            uint8_t u = nb[d];
            if (u < HEX_CELLS) { if (s->board[u] == 1) hex_unite(s, (uint8_t)sq, u); }
            else if (u == HEX_EDGE_TOP || u == HEX_EDGE_BOT) hex_unite(s, (uint8_t)sq, u);
        }
        if (hex_find(s, HEX_EDGE_TOP) == hex_find(s, HEX_EDGE_BOT)) s->winner = 1;
    } else {
        for (int d = 0; d < 6; ++d) {
            uint8_t u = nb[d];
            if (u < HEX_CELLS) { if (s->board[u] == 2) hex_unite(s, (uint8_t)sq, u); }
            else if (u == HEX_EDGE_LEFT || u == HEX_EDGE_RIGHT) hex_unite(s, (uint8_t)sq, u);
        }
        if (hex_find(s, HEX_EDGE_LEFT) == hex_find(s, HEX_EDGE_RIGHT)) s->winner = 2;
    }
    s->hash ^= g_hex_zob[p][sq] ^ g_hex_zturn;
    s->turn = (uint8_t)(3 - p);
    s->ply++;
    s->stones++;
    s->last_move = (int16_t)sq;
    return 1;
}

// Swap/Pie rule on ply 1: transposes P1's first move (r,c)->(c,r) into P2's stone, P1 to move!
static int hex_swap(GameState* s) {
    if (s->winner != 0 || s->ply != 1 || s->last_move < 0 || s->last_move >= HEX_CELLS) return 0;
    int tsq = g_hex_trans[s->last_move];
    hex_reset(s);
    s->turn = 2;
    s->hash ^= g_hex_zturn; // maintain invariant: zturn XORed iff turn == 2
    hex_play(s, tsq);       // places Blue at tsq, XORs zturn back off, sets turn = 1, stones = 1
    s->ply = 2;
    return 1;
}

// --- MCTS Hooks ---
static inline int game_is_terminal(const GameState* s, float* out_val) {
    if (s->winner != 0) {
        *out_val = (s->winner == s->turn) ? 1.0f : -1.0f;
        return 1;
    }
    if (s->stones >= HEX_CELLS) { *out_val = 0.0f; return 1; }
    return 0;
}

static inline int game_gen_moves(const GameState* s, uint32_t* out_moves) {
    if (s->winner != 0) return 0;
    int n = 0;
    for (int sq = 0; sq < HEX_CELLS; ++sq) if (s->board[sq] == 0) out_moves[n++] = (uint32_t)sq;
    return n;
}

static inline void game_apply_move(GameState* s, uint32_t mv) { hex_play(s, (int)mv); }
static inline uint64_t game_hash(const GameState* s) { return s->hash; }

static inline void game_encode_planes(const GameState* s, uint8_t* out) {
    bp_zero(out, 3 * HEX_CELLS);
    if (s->turn == 1) {
        for (int sq = 0; sq < HEX_CELLS; ++sq) {
            uint8_t v = s->board[sq];
            if (v == 1) out[sq] = 1;
            else if (v == 2) out[HEX_CELLS + sq] = 1;
            else out[2 * HEX_CELLS + sq] = 1;
        }
    } else {
        for (int raw = 0; raw < HEX_CELLS; ++raw) {
            int csq = g_hex_trans[raw];
            uint8_t v = s->board[raw];
            if (v == 2) out[csq] = 1;
            else if (v == 1) out[HEX_CELLS + csq] = 1;
            else out[2 * HEX_CELLS + csq] = 1;
        }
    }
}

static inline void game_compute_priors(const GameState* s, int b, const uint32_t* moves, int nm,
                                       float* out_priors, float inv_t) {
    const float* lg = &g_batch_logits[b * (BP_MAX_N + 1)];
    float mx = -1e30f;
    for (int i = 0; i < nm; ++i) {
        int raw = (int)moves[i];
        int csq = (s->turn == 1) ? raw : (int)g_hex_trans[raw];
        float sc = lg[csq] * inv_t;
        out_priors[i] = sc;
        if (sc > mx) mx = sc;
    }
    bp_softmax_inplace(out_priors, nm, mx);
}

#include "ctrl1_mcts.h"

// -----------------------------------------------------------------------------
// Tactical 1-Ply Win / Mustplay & Winning Chain Highlighter
// -----------------------------------------------------------------------------
static int hex_find_one_ply_wins(const GameState* s, uint8_t player, int* out_all, int* out_cnt) {
    uint8_t e1 = (player == 1) ? HEX_EDGE_TOP : HEX_EDGE_LEFT;
    uint8_t e2 = (player == 1) ? HEX_EDGE_BOT : HEX_EDGE_RIGHT;
    uint8_t r1 = hex_find_c(s, e1), r2 = hex_find_c(s, e2);
    if (r1 == r2) { if (out_cnt) *out_cnt = 0; return -1; }
    int first = -1, cnt = 0;
    for (int sq = 0; sq < HEX_CELLS; ++sq) {
        if (s->board[sq] != 0) continue;
        int t1 = 0, t2 = 0;
        const uint8_t* nb = g_hex_neigh[sq];
        for (int d = 0; d < 6; ++d) {
            uint8_t u = nb[d];
            if (u < HEX_CELLS) {
                if (s->board[u] == player) {
                    uint8_t ru = hex_find_c(s, u);
                    if (ru == r1) t1 = 1;
                    if (ru == r2) t2 = 1;
                }
            } else if (u == e1) t1 = 1;
            else if (u == e2) t2 = 1;
        }
        if (t1 && t2) {
            if (first < 0) first = sq;
            if (out_all) out_all[cnt] = sq;
            ++cnt;
        }
    }
    if (out_cnt) *out_cnt = cnt;
    return first;
}

static GameState g_live;
static int       g_live_inited = 0;
static int32_t   g_state_out[8 + 2 * HEX_CELLS];
static uint32_t  g_hash_out[2];

static inline uint64_t hex_mix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

static inline void hex_ensure_live(void) {
    hex_init_tables();
    if (!g_live_inited || (g_live.turn != 1 && g_live.turn != 2)) {
        hex_reset(&g_live);
        g_live_inited = 1;
    }
}

BP_EXPORT void wasm_game_reset(void) { hex_reset(&g_live); g_live_inited = 1; }
BP_EXPORT int  wasm_game_play(int sq) { hex_ensure_live(); return hex_play(&g_live, sq); }
BP_EXPORT int  wasm_game_swap(void)   { hex_ensure_live(); return hex_swap(&g_live); }

BP_EXPORT uintptr_t wasm_game_get_state(void) {
    hex_ensure_live();
    g_state_out[0] = g_live.turn;
    g_state_out[1] = g_live.ply;
    g_state_out[2] = g_live.winner;
    g_state_out[3] = g_live.last_move;
    g_state_out[4] = HEX_N;
    g_state_out[5] = (g_live.ply == 1 && g_live.winner == 0) ? 1 : 0; // swap available
    g_state_out[6] = 0;
    g_state_out[7] = (g_live.winner != 0 || g_live.stones >= HEX_CELLS) ? 1 : 0;
    for (int i = 0; i < HEX_CELLS; ++i) g_state_out[8 + i] = g_live.board[i];
    // Mark winning connected component cells for UI glow!
    int32_t* wmask = &g_state_out[8 + HEX_CELLS];
    for (int i = 0; i < HEX_CELLS; ++i) wmask[i] = 0;
    if (g_live.winner != 0) {
        uint8_t w = g_live.winner;
        uint8_t root = hex_find_c(&g_live, (w == 1) ? HEX_EDGE_TOP : HEX_EDGE_LEFT);
        for (int i = 0; i < HEX_CELLS; ++i) {
            if (g_live.board[i] == w && hex_find_c(&g_live, (uint8_t)i) == root) wmask[i] = 1;
        }
    }
    return (uintptr_t)g_state_out;
}

BP_EXPORT int wasm_game_reset_mcts(int reuse) { hex_ensure_live(); return bp_mcts_reset_to_state(&g_live, reuse); }
BP_EXPORT uintptr_t wasm_game_peek_mcts(int use_lcb) { hex_ensure_live(); return bp_mcts_peek_state(&g_live, use_lcb); }
BP_EXPORT uintptr_t wasm_game_eval_root_priors(void) { hex_ensure_live(); return bp_mcts_eval_root_priors(&g_live); }

BP_EXPORT void wasm_game_prepare_root_eval(void) {
    hex_ensure_live();
    game_encode_planes(&g_live, g_batch_planes_u8);
    ctrl_pack_batch_planes_gpu(1);
}

BP_EXPORT int wasm_game_try_solver(int solver_mode) {
    hex_ensure_live();
    if (solver_mode <= 0 || g_live.winner != 0 || g_live.stones >= HEX_CELLS) return -1;
    // 1. Immediate 1-ply winning connection!
    int w1 = hex_find_one_ply_wins(&g_live, g_live.turn, 0, 0);
    if (w1 >= 0) return w1;
    // 2. If opponent has a unique 1-ply winning threat, block it immediately!
    // Encode forced block as opp_wins[0] + HEX_CELLS so UI distinguishes block from 1-ply win!
    int opp_wins[HEX_CELLS], ocnt = 0;
    hex_find_one_ply_wins(&g_live, (uint8_t)(3 - g_live.turn), opp_wins, &ocnt);
    if (ocnt == 1) return opp_wins[0] + HEX_CELLS;
    return -1;
}

BP_EXPORT uintptr_t wasm_game_hash(void) {
    hex_ensure_live();
    uint64_t h = hex_mix64(game_hash(&g_live) ^ ((uint64_t)g_live.ply * 0x9E3779B97F4A7C15ULL));
    g_hash_out[0] = (uint32_t)(h & 0xFFFFFFFFULL);
    g_hash_out[1] = (uint32_t)(h >> 32);
    return (uintptr_t)g_hash_out;
}
