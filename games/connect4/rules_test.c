#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [connect4]: %s\n", msg); exit(1); }
}

int main(void) {
    // 1. Uninitialized state safety + MCTS stride
    {
        GameState z; bp_zero(&z, sizeof(z));
        uint32_t zm[GAME_MAX_LEGAL];
        check(game_apply_move(&z, 0) == 0, "zero-init GameState must reject moves");
        check(game_gen_moves(&z, zm) == 0, "zero-init GameState must generate 0 moves");
        check(game_try_solver(&z, 1) == -1, "zero-init GameState solver must return -1");
        check(wasm_mcts_get_max_legal() == GAME_MAX_LEGAL, "connect4 max legal export");
    }

    wasm_game_reset();
    uint32_t mvs[GAME_MAX_LEGAL];
    check(game_gen_moves(&g_live, mvs) == 7, "empty Connect Four must have 7 legal columns");

    // 2. OOB & Full-column rejection
    check(wasm_game_play(7) == 0 && wasm_game_play(99) == 0 && wasm_game_play((uint32_t)-1) == 0, "OOB columns rejected");
    for (int i = 0; i < 6; ++i) check(wasm_game_play(0) == 1, "fill col 0");
    check(g_live.height[0] == 6 && wasm_game_play(0) == 0, "7th disc in full col 0 MUST be rejected");
    int nm = game_gen_moves(&g_live, mvs);
    check(nm == 6, "6 open columns remain");
    for (int i = 0; i < nm; ++i) check(mvs[i] != 0, "full col 0 excluded from gen_moves");

    // 3. Vertical 4-in-a-row + solver + post-terminal rejection
    wasm_game_reset();
    for (int i = 0; i < 3; ++i) {
        check(wasm_game_play(3) == 1, "P1 col 3 drop");
        check(wasm_game_play(2) == 1, "P2 col 2 drop");
    }
    check(wasm_game_try_solver(1) == 3, "solver takes immediate 1-ply win over opponent threat");
    check(wasm_game_play(3) == 1, "P1 winning 4th disc in col 3");
    float tv = 0.0f;
    check(g_live.winner == 1 && game_is_terminal(&g_live, &tv) == 1 && tv == -1.0f, "vertical 4-in-a-row must win");
    check(game_gen_moves(&g_live, mvs) == 0 && wasm_game_try_solver(1) == -1, "terminal has 0 moves & no solver");
    for (uint32_t c = 0; c < 7; ++c) check(wasm_game_play(c) == 0, "all post-win drops rejected");

    // 4. Exhaustive 69-window win completeness & sentinel wrap-around soundness
    int windows = 0;
    const int dr[4] = {0, 1, 1, -1}, dc[4] = {1, 0, 1, 1};
    for (int r = 0; r < C4_R; ++r) {
        for (int c = 0; c < C4_C; ++c) {
            for (int d = 0; d < 4; ++d) {
                uint64_t mask = 0ULL;
                int ok = 1;
                for (int k = 0; k < 4; ++k) {
                    int nr = r + dr[d] * k, nc = c + dc[d] * k;
                    if (nr < 0 || nr >= C4_R || nc < 0 || nc >= C4_C) { ok = 0; break; }
                    mask |= 1ULL << (nc * 7 + nr);
                }
                if (ok) {
                    check(c4_has_won(mask) == 1, "every valid 4-in-a-row window must be detected");
                    ++windows;
                }
            }
        }
    }
    check(windows == 69, "exact 69 four-in-a-row windows");
    // Sentinel wrap-around candidates MUST NOT trigger wins
    check(c4_has_won((1ULL<<3)|(1ULL<<4)|(1ULL<<5)|(1ULL<<7)) == 0, "no vertical wrap across column seam");
    check(c4_has_won((1ULL<<5)|(1ULL<<7)|(1ULL<<8)|(1ULL<<9)) == 0, "no vertical wrap across column seam #2");
    check(c4_has_won((1ULL<<0)|(1ULL<<12)|(1ULL<<18)|(1ULL<<24)) == 0, "no diag-6 wrap");
    check(c4_has_won((1ULL<<5)|(1ULL<<14)|(1ULL<<22)|(1ULL<<30)) == 0, "no diag-8 wrap");

    // 5. Full 42-disc draw & post-draw rejection
    // Fill pattern with no 4-in-a-row: cols (0,1), (2,3), (4,5) in 3-row alternating bands, then col 6
    wasm_game_reset();
    // Standard verified 42-disc draw column sequence:
    const uint32_t draw_seq[42] = {
        0,1, 0,1, 0,1,
        1,0, 1,0, 1,0,
        2,3, 2,3, 2,3,
        3,2, 3,2, 3,2,
        4,5, 4,5, 4,5,
        5,4, 5,4, 5,4,
        6,6, 6,6, 6,6
    };
    for (int i = 0; i < 42; ++i) check(wasm_game_play(draw_seq[i]) == 1, "42-disc draw move");
    check(g_live.ply == 42 && g_live.winner == 0 && game_is_terminal(&g_live, &tv) == 1 && tv == 0.0f, "42-disc draw terminal");
    check(game_gen_moves(&g_live, mvs) == 0 && wasm_game_try_solver(1) == -1, "draw has 0 moves");
    for (uint32_t c = 0; c < 7; ++c) check(wasm_game_play(c) == 0, "all post-draw drops rejected");

    // 6. wasm_game_hash determinism: reset invariance, move sensitivity, replay parity
    {
        wasm_game_reset();
        const uint32_t* hp = (const uint32_t*)wasm_game_hash();
        uint64_t h0 = ((uint64_t)hp[1] << 32) | hp[0];
        const uint32_t hseq[5] = {3, 2, 3, 4, 0};
        uint64_t hh[6];
        hh[0] = h0;
        for (int i = 0; i < 5; ++i) {
            check(wasm_game_play(hseq[i]) == 1, "connect4 hash move");
            hp = (const uint32_t*)wasm_game_hash();
            hh[i + 1] = ((uint64_t)hp[1] << 32) | hp[0];
            check(hh[i + 1] != hh[i], "connect4 wasm_game_hash changes on move");
        }
        wasm_game_reset();
        hp = (const uint32_t*)wasm_game_hash();
        check((((uint64_t)hp[1] << 32) | hp[0]) == h0, "connect4 post-reset hash equals initial hash");
        for (int i = 0; i < 5; ++i) {
            check(wasm_game_play(hseq[i]) == 1, "connect4 replay move");
            hp = (const uint32_t*)wasm_game_hash();
            check((((uint64_t)hp[1] << 32) | hp[0]) == hh[i + 1], "connect4 replay produces identical wasm_game_hash");
        }
    }

    printf("PASS [connect4]: 6x7 gravity, 69 windows, sentinel safety, 42-disc draw & solver verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
