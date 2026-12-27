#pragma once
// =============================================================================
// BoardPack SDK :: Plug-In Board Game C Header (`bp_sdk.h`)
//
// How to plug in ANY board game for WebGL2 + WASM SIMD128 + Native RL speed:
//   1. #include "bp_sdk.h"
//   2. #define GAME_MAX_LEGAL <max_legal_moves>
//   3. Define `typedef struct { ... } GameState;`
//   4. Implement these 7 small static functions:
//        - static void     game_reset(GameState* s);
//        - static int      game_is_terminal(const GameState* s, float* out_val);
//        - static int      game_gen_moves(const GameState* s, uint32_t* out_moves);
//        - static int      game_apply_move(GameState* s, uint32_t mv);
//        - static uint64_t game_hash(const GameState* s);
//        - static void     game_encode_planes(const GameState* s, uint8_t* out_u8);
//        - static void     game_write_ui_state(const GameState* s, int32_t* out_buf);
//      Optional hooks:
//        - #define BP_CUSTOM_PRIORS and implement `game_compute_priors(...)`
//          (otherwise default softmax over PerSite/PerSitePass logits is provided!)
//        - #define BP_HAS_SOLVER and implement `static int32_t game_try_solver(const GameState* s, int mode)`
//   5. #include "bp_sdk_main.h" at the end of your `.c` file!
//
// Your game automatically gains:
//   - Freestanding zero-import WASM SIMD128 engine
//   - 2-wave Async PBO pipelined PUCT MCTS + TT + LCB + PV
//   - Exact `.ctrl1` INT8+FP16 neural evaluator (WebGL2 GPU + SIMD128 CPU)
//   - Optional native C shared library bridge (-DBP_NATIVE_ML_BRIDGE) for Python/PyTorch RL!
// =============================================================================

#include "ctrl1_common.h"

#ifndef BP_GAME_UI_INTS
#define BP_GAME_UI_INTS 256
#endif

// Handy freestanding SplitMix64 mixer for Zobrist / board hashing in plugins
static inline uint64_t bp_mix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

// Helper for writing a single binary plane (value 0 or 1) at (c, r, col)
static inline void bp_set_plane(uint8_t* out_u8, int c, int sq, int N, uint8_t val) {
    out_u8[c * N + sq] = val;
}
