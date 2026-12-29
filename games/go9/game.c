// =============================================================================
// BoardPack :: Go 9x9 Freestanding WASM Engine (Chinese Area, 7.5 Komi, Simple Ko)
// Links ctrl1_common.h + ctrl1_mcts.h (zero external imports!)
// =============================================================================

#include "ctrl1_common.h"

#define GO_N        9
#define GO_PTS      81
#define GO_PASS     81
#define GO_ACTIONS  82
#define GAME_MAX_LEGAL 84
#define GO_KOMI     7.5f

typedef struct { uint64_t lo, hi; } u128;

static inline u128 u128_zero(void) { u128 z = {0ULL, 0ULL}; return z; }
static inline int  u128_nz(u128 a) { return (a.lo | a.hi) != 0ULL; }
static inline int  u128_eq(u128 a, u128 b) { return a.lo == b.lo && a.hi == b.hi; }
static inline u128 u128_or(u128 a, u128 b) { u128 r = {a.lo | b.lo, a.hi | b.hi}; return r; }
static inline u128 u128_and(u128 a, u128 b) { u128 r = {a.lo & b.lo, a.hi & b.hi}; return r; }
static inline u128 u128_xor(u128 a, u128 b) { u128 r = {a.lo ^ b.lo, a.hi ^ b.hi}; return r; }
static inline u128 u128_andnot(u128 a, u128 b) { u128 r = {a.lo & ~b.lo, a.hi & ~b.hi}; return r; }
static inline u128 u128_bit(int sq) {
    u128 r;
    if (sq < 64) { r.lo = 1ULL << sq; r.hi = 0ULL; }
    else { r.lo = 0ULL; r.hi = 1ULL << (sq - 64); }
    return r;
}
static inline int u128_test(u128 a, int sq) {
    return (sq < 64) ? (int)((a.lo >> sq) & 1ULL) : (int)((a.hi >> (sq - 64)) & 1ULL);
}
static inline int u128_pop(u128 a) { return bp_popcnt64(a.lo) + bp_popcnt64(a.hi); }
static inline int u128_ctz(u128 a) { return a.lo ? bp_ctz64(a.lo) : (64 + bp_ctz64(a.hi)); }
static inline u128 u128_shl1(u128 a) { u128 r = {a.lo << 1, (a.hi << 1) | (a.lo >> 63)}; return r; }
static inline u128 u128_shr1(u128 a) { u128 r = {(a.lo >> 1) | (a.hi << 63), a.hi >> 1}; return r; }
static inline u128 u128_shl9(u128 a) { u128 r = {a.lo << 9, (a.hi << 9) | (a.lo >> 55)}; return r; }
static inline u128 u128_shr9(u128 a) { u128 r = {(a.lo >> 9) | (a.hi << 55), a.hi >> 9}; return r; }

static u128 g_board_mask, g_not_c0, g_not_c8;
static int g_go_inited = 0;

static void go_init_masks(void) {
    if (g_go_inited) return;
    g_board_mask.lo = ~0ULL;
    g_board_mask.hi = (1ULL << 17) - 1ULL; // 81 bits total
    g_not_c0 = u128_zero();
    g_not_c8 = u128_zero();
    for (int r = 0; r < 9; ++r) {
        for (int c = 0; c < 9; ++c) {
            u128 b = u128_bit(r * 9 + c);
            if (c != 0) g_not_c0 = u128_or(g_not_c0, b);
            if (c != 8) g_not_c8 = u128_or(g_not_c8, b);
        }
    }
    g_go_inited = 1;
}

static inline u128 go_neighbors(u128 m) {
    u128 n = u128_shr9(m);
    u128 s = u128_and(u128_shl9(m), g_board_mask);
    u128 w = u128_shr1(u128_and(m, g_not_c0));
    u128 e = u128_shl1(u128_and(m, g_not_c8));
    return u128_or(u128_or(n, s), u128_or(w, e));
}

static inline u128 go_flood(u128 seed, u128 allowed) {
    u128 g = u128_and(seed, allowed);
    for (;;) {
        u128 nxt = u128_or(g, u128_and(go_neighbors(g), allowed));
        if (u128_eq(nxt, g)) break;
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

typedef struct {
    u128     black;
    u128     white;
    int8_t   ko_point;
    uint8_t  to_move;   // 1 = Black, 2 = White
    uint8_t  passes;
    uint8_t  pad;
    uint16_t ply;
    uint16_t cap_b;     // stones captured BY black
    uint16_t cap_w;     // stones captured BY white
    uint16_t pad2;
} GameState;

static void go_reset(GameState* s) {
    go_init_masks();
    s->black = u128_zero();
    s->white = u128_zero();
    s->ko_point = -1;
    s->to_move = 1;
    s->passes = 0;
    s->ply = 0;
    s->cap_b = 0;
    s->cap_w = 0;
}

static float go_score_black(const GameState* s) {
    int b_area = u128_pop(s->black);
    int w_area = u128_pop(s->white);
    u128 rem = u128_xor(g_board_mask, u128_or(s->black, s->white));
    while (u128_nz(rem)) {
        int p = u128_ctz(rem);
        u128 comp = go_flood(u128_bit(p), rem);
        rem = u128_xor(rem, comp);
        u128 bdr = go_neighbors(comp);
        int tb = u128_nz(u128_and(bdr, s->black));
        int tw = u128_nz(u128_and(bdr, s->white));
        if (tb && !tw) b_area += u128_pop(comp);
        else if (tw && !tb) w_area += u128_pop(comp);
    }
    return (float)(b_area - w_area) - GO_KOMI;
}

static inline int go_is_over(const GameState* s) {
    return (s->passes >= 2 || s->ply >= 200) ? 1 : 0;
}

static int go_is_legal(const GameState* s, int act) {
    if (go_is_over(s)) return 0;
    if (act == GO_PASS) return 1;
    if (act < 0 || act >= GO_PTS || act == s->ko_point) return 0;
    u128 bit = u128_bit(act);
    u128 occ = u128_or(s->black, s->white);
    if (u128_nz(u128_and(occ, bit))) return 0;
    u128 emp = u128_xor(g_board_mask, occ);
    u128 adj = go_neighbors(bit);
    if (u128_nz(u128_and(adj, emp))) return 1;
    u128 my  = (s->to_move == 1) ? s->black : s->white;
    u128 opp = (s->to_move == 1) ? s->white : s->black;
    if (u128_nz(u128_and(adj, my))) {
        u128 ch = go_flood(bit, u128_or(my, bit));
        if (u128_nz(u128_and(go_neighbors(ch), u128_xor(emp, bit)))) return 1;
    }
    u128 ro = u128_and(adj, opp);
    while (u128_nz(ro)) {
        int q = u128_ctz(ro);
        u128 och = go_flood(u128_bit(q), opp);
        ro = u128_andnot(ro, och);
        if (u128_eq(u128_and(go_neighbors(och), emp), bit)) return 1;
    }
    return 0;
}

static int go_play(GameState* s, int act) {
    if (go_is_over(s)) return 0;
    if (act == GO_PASS) {
        s->ko_point = -1;
        if (s->passes < 255) s->passes++;
        s->to_move = (s->to_move == 1) ? 2 : 1;
        s->ply++;
        return 1;
    }
    if (act < 0 || act >= GO_PTS || act == s->ko_point) return 0;
    u128 bit = u128_bit(act);
    if (u128_nz(u128_and(u128_or(s->black, s->white), bit))) return 0;

    u128 my  = (s->to_move == 1) ? s->black : s->white;
    u128 opp = (s->to_move == 1) ? s->white : s->black;
    u128 my_new = u128_or(my, bit);
    u128 emp_ap = u128_xor(g_board_mask, u128_or(my_new, opp));

    u128 cap = u128_zero();
    u128 ro = u128_and(go_neighbors(bit), opp);
    while (u128_nz(ro)) {
        int q = u128_ctz(ro);
        u128 och = go_flood(u128_bit(q), opp);
        ro = u128_andnot(ro, och);
        if (!u128_nz(u128_and(go_neighbors(och), emp_ap))) cap = u128_or(cap, och);
    }

    u128 opp_new = u128_xor(opp, cap);
    u128 emp_fin = u128_xor(g_board_mask, u128_or(my_new, opp_new));
    u128 my_ch = go_flood(bit, my_new);
    u128 my_libs = u128_and(go_neighbors(my_ch), emp_fin);
    if (!u128_nz(my_libs)) return 0;

    int ncap = u128_pop(cap);
    if (s->to_move == 1) { s->black = my_new; s->white = opp_new; s->cap_b += (uint16_t)ncap; }
    else                 { s->white = my_new; s->black = opp_new; s->cap_w += (uint16_t)ncap; }

    if (ncap == 1 && u128_eq(my_ch, bit) && u128_pop(my_libs) == 1) {
        s->ko_point = (int8_t)u128_ctz(cap);
    } else {
        s->ko_point = -1;
    }
    s->passes = 0;
    s->to_move = (s->to_move == 1) ? 2 : 1;
    s->ply++;
    return 1;
}

static int go_is_true_eye(const GameState* s, int a, uint8_t color) {
    if (a < 0 || a >= GO_PTS) return 0;
    u128 bit = u128_bit(a);
    if (u128_nz(u128_and(u128_or(s->black, s->white), bit))) return 0;
    u128 my  = (color == 1) ? s->black : s->white;
    u128 opp = (color == 1) ? s->white : s->black;
    u128 adj = go_neighbors(bit);
    if (!u128_eq(u128_and(adj, my), adj)) return 0;
    int r = a / 9, c = a % 9, opp_d = 0, off = 0;
    static const int dr[4] = {-1,-1,1,1}, dc[4] = {-1,1,-1,1};
    for (int k = 0; k < 4; ++k) {
        int rr = r + dr[k], cc = c + dc[k];
        if (rr < 0 || rr >= 9 || cc < 0 || cc >= 9) ++off;
        else if (u128_test(opp, rr * 9 + cc)) ++opp_d;
    }
    return off > 0 ? (opp_d == 0) : (opp_d <= 1);
}

// --- MCTS GameState Hooks ---
static inline int game_is_terminal(const GameState* s, float* out_val) {
    if (s->passes >= 2 || s->ply >= 200) {
        float sb = go_score_black(s);
        float sm = (s->to_move == 1) ? sb : -sb;
        *out_val = (sm > 0.0f) ? 1.0f : ((sm < 0.0f) ? -1.0f : 0.0f);
        return 1;
    }
    return 0;
}

static inline int game_gen_moves(const GameState* s, uint32_t* out_moves) {
    if (go_is_over(s)) return 0;
    u128 occ = u128_or(s->black, s->white);
    u128 emp = u128_xor(g_board_mask, occ);
    // Any empty intersection adjacent to another empty intersection is immediately legal (modulo ko)!
    u128 fast_ok = u128_and(emp, go_neighbors(emp));
    int n = 0;
    uint64_t lo = emp.lo;
    while (lo) {
        int i = bp_ctz64(lo);
        lo &= lo - 1ULL;
        if (i == s->ko_point) continue;
        if (((fast_ok.lo >> i) & 1ULL) || go_is_legal(s, i)) out_moves[n++] = (uint32_t)i;
    }
    uint64_t hi = emp.hi;
    while (hi) {
        int b = bp_ctz64(hi);
        hi &= hi - 1ULL;
        int i = 64 + b;
        if (i == s->ko_point) continue;
        if (((fast_ok.hi >> b) & 1ULL) || go_is_legal(s, i)) out_moves[n++] = (uint32_t)i;
    }
    out_moves[n++] = GO_PASS;
    return n;
}

static inline void game_apply_move(GameState* s, uint32_t mv) { go_play(s, (int)mv); }

static inline uint64_t game_hash(const GameState* s) {
    uint64_t h = go_sm64(s->black.lo ^ 0x55aa55aa55aa55aaULL);
    h = go_sm64(h ^ s->black.hi);
    h = go_sm64(h ^ s->white.lo);
    h = go_sm64(h ^ s->white.hi);
    h = go_sm64(h ^ ((uint64_t)s->to_move << 16) ^ ((uint64_t)(s->ko_point + 2) << 8) ^ (uint64_t)s->passes);
    return h;
}

static inline void game_encode_planes(const GameState* s, uint8_t* out_324) {
    bp_zero(out_324, 324);
    u128 my  = (s->to_move == 1) ? s->black : s->white;
    u128 opp = (s->to_move == 1) ? s->white : s->black;
    u128 emp = u128_xor(g_board_mask, u128_or(s->black, s->white));
    for (int i = 0; i < GO_PTS; ++i) {
        if (u128_test(my, i))       out_324[i] = 1;
        else if (u128_test(opp, i)) out_324[GO_PTS + i] = 1;
        else if (u128_test(emp, i)) out_324[2 * GO_PTS + i] = 1;
    }
    if (s->ko_point >= 0 && s->ko_point < GO_PTS) out_324[3 * GO_PTS + s->ko_point] = 1;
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
// Live Game State & JS Exports
// -----------------------------------------------------------------------------
static GameState g_live;
static int       g_live_inited = 0;
static int32_t   g_state_out[200];
static uint32_t  g_hash_out[2];

static inline void go_ensure_live(void) {
    go_init_masks();
    if (!g_live_inited) {
        go_reset(&g_live);
        g_live_inited = 1;
    }
}

BP_EXPORT void wasm_game_reset(void) {
    go_reset(&g_live);
    g_live_inited = 1;
}

BP_EXPORT int wasm_game_play(int act) {
    go_ensure_live();
    return go_play(&g_live, act);
}

BP_EXPORT uintptr_t wasm_game_get_state(void) {
    go_ensure_live();
    float sb = go_score_black(&g_live);
    float tv = 0.0f;
    int term = game_is_terminal(&g_live, &tv);
    g_state_out[0] = g_live.to_move;
    g_state_out[1] = g_live.passes;
    g_state_out[2] = g_live.ko_point;
    g_state_out[3] = g_live.ply;
    g_state_out[4] = g_live.cap_b;
    g_state_out[5] = g_live.cap_w;
    g_state_out[6] = (int32_t)(sb * 10.0f + (sb >= 0.0f ? 0.5f : -0.5f));
    g_state_out[7] = term;
    for (int i = 0; i < GO_PTS; ++i) {
        g_state_out[8 + i] = u128_test(g_live.black, i) ? 1 : (u128_test(g_live.white, i) ? 2 : 0);
    }
    for (int i = 0; i < GO_ACTIONS; ++i) {
        g_state_out[8 + GO_PTS + i] = term ? 0 : go_is_legal(&g_live, i);
    }
    return (uintptr_t)g_state_out;
}

BP_EXPORT int wasm_game_reset_mcts(int reuse) {
    go_ensure_live();
    return bp_mcts_reset_to_state(&g_live, reuse);
}

BP_EXPORT void wasm_game_prepare_root_eval(void) {
    go_ensure_live();
    game_encode_planes(&g_live, g_batch_planes_u8);
    ctrl_pack_batch_planes_gpu(1);
}

// Returns packed solver action (>=0) or -1 if MCTS should search
BP_EXPORT int wasm_game_try_solver(int solver_mode) {
    go_ensure_live();
    if (solver_mode <= 0 || go_is_over(&g_live)) return -1;
    // 1. If opponent just passed and passing immediately wins by Chinese score, PASS!
    if (g_live.passes >= 1 && g_live.ply >= 24) {
        float sb = go_score_black(&g_live);
        float sm = (g_live.to_move == 1) ? sb : -sb;
        if (sm > 0.0f) return GO_PASS;
    }
    // 2. If no Ko is active and every legal board point is our own true simple eye, PASS!
    // (When a Ko is active, filling a surplus eye can clear Ko and win the Ko fight.)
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
    uint64_t h = go_sm64(game_hash(&g_live) ^ ((uint64_t)g_live.ply * 0x9E3779B97F4A7C15ULL));
    g_hash_out[0] = (uint32_t)(h & 0xFFFFFFFFULL);
    g_hash_out[1] = (uint32_t)(h >> 32);
    return (uintptr_t)g_hash_out;
}
