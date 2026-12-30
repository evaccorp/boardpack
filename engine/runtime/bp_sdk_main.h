#pragma once
// =============================================================================
// BoardPack SDK :: Plug-In Engine Wiring (`bp_sdk_main.h`)
// Include at the bottom of your game `.c` file after implementing the 7 hooks.
// =============================================================================

#ifndef BP_CUSTOM_PRIORS
// Default PerSite / PerSitePass policy softmax over g_batch_logits[b][mv]
static inline void game_compute_priors(const GameState* s, int b, const uint32_t* moves, int nm,
                                       float* out_priors, float inv_t) {
    (void)s;
    const float* lg = &g_batch_logits[b * (BP_MAX_N + 1)];
    float mx = -1e30f;
    for (int i = 0; i < nm; ++i) {
        int idx = (int)moves[i];
        float sc = (idx >= 0 && idx <= BP_MAX_N) ? (lg[idx] * inv_t) : 0.0f;
        out_priors[i] = sc;
        if (sc > mx) mx = sc;
    }
    bp_softmax_inplace(out_priors, nm, mx);
}
#endif

#ifndef BP_HAS_SOLVER
static inline int32_t game_try_solver(const GameState* s, int mode) {
    (void)s; (void)mode;
    return -1;
}
#endif

#include "ctrl1_mcts.h"

// -----------------------------------------------------------------------------
// Standard WASM Live Game Exports consumed by BoardPack Web Shell
// -----------------------------------------------------------------------------
static GameState g_live;
static int       g_live_inited = 0;
static int32_t   g_state_out[BP_GAME_UI_INTS];
static uint32_t  g_hash_out[2];

static inline void bp_ensure_live(void) {
    if (!g_live_inited) {
        game_reset(&g_live);
        g_live_inited = 1;
    }
}

BP_EXPORT void wasm_game_reset(void) {
    game_reset(&g_live);
    g_live_inited = 1;
}

BP_EXPORT int wasm_game_play(uint32_t mv) {
    bp_ensure_live();
    float tv = 0.0f;
    if (game_is_terminal(&g_live, &tv)) return 0;
    return game_apply_move(&g_live, mv);
}

BP_EXPORT uintptr_t wasm_game_get_state(void) {
    bp_ensure_live();
    bp_zero(g_state_out, sizeof(g_state_out));
    game_write_ui_state(&g_live, g_state_out);
    return (uintptr_t)g_state_out;
}

BP_EXPORT int wasm_game_reset_mcts(int reuse) {
    bp_ensure_live();
    return bp_mcts_reset_to_state(&g_live, reuse);
}

BP_EXPORT uintptr_t wasm_game_peek_mcts(int use_lcb) {
    bp_ensure_live();
    return bp_mcts_peek_state(&g_live, use_lcb);
}

BP_EXPORT uintptr_t wasm_game_eval_root_priors(void) {
    bp_ensure_live();
    return bp_mcts_eval_root_priors(&g_live);
}

BP_EXPORT void wasm_game_prepare_root_eval(void) {
    bp_ensure_live();
    game_encode_planes(&g_live, g_batch_planes_u8);
    ctrl_pack_batch_planes_gpu(1);
}

BP_EXPORT int32_t wasm_game_try_solver(int solver_mode) {
    bp_ensure_live();
    float tv = 0.0f;
    if (game_is_terminal(&g_live, &tv)) return -1;
    return game_try_solver(&g_live, solver_mode);
}

BP_EXPORT uintptr_t wasm_game_hash(void) {
    bp_ensure_live();
    uint64_t h = bp_mix64(game_hash(&g_live) ^ ((uint64_t)g_live.ply * 0x9E3779B97F4A7C15ULL));
    g_hash_out[0] = (uint32_t)(h & 0xFFFFFFFFULL);
    g_hash_out[1] = (uint32_t)(h >> 32);
    return (uintptr_t)g_hash_out;
}

// -----------------------------------------------------------------------------
// Optional Native Shared-Library ML Bridge (`-DBP_NATIVE_ML_BRIDGE`)
// Enables zero-drift Python / PyTorch self-play & training directly against C!
// -----------------------------------------------------------------------------
#ifdef BP_NATIVE_ML_BRIDGE
#ifdef _WIN32
#define BP_API __declspec(dllexport)
#else
#define BP_API __attribute__((visibility("default")))
#endif

BP_API int bp_env_state_bytes(void) { return (int)sizeof(GameState); }
BP_API int bp_env_max_legal(void)   { return (int)GAME_MAX_LEGAL; }
BP_API void bp_env_reset(void* st)  { game_reset((GameState*)st); }
BP_API int bp_env_is_terminal(const void* st, float* out_val) {
    return game_is_terminal((const GameState*)st, out_val);
}
BP_API int bp_env_gen_moves(const void* st, uint32_t* out_moves) {
    return game_gen_moves((const GameState*)st, out_moves);
}
BP_API int bp_env_apply_move(void* st, uint32_t mv) {
    return game_apply_move((GameState*)st, mv);
}
BP_API uint64_t bp_env_hash(const void* st) {
    return game_hash((const GameState*)st);
}
BP_API void bp_env_encode_planes(const void* st, uint8_t* out_u8) {
    game_encode_planes((const GameState*)st, out_u8);
}
BP_API int32_t bp_env_try_solver(const void* st, int mode) {
    return game_try_solver((const GameState*)st, mode);
}
#endif
