#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [connect4]: %s\n", msg); exit(1); }
}

int main(void) {
    wasm_game_reset();
    uint32_t mvs[GAME_MAX_LEGAL];
    check(game_gen_moves(&g_live, mvs) == 7, "empty Connect Four must have 7 legal columns");
    // 1. Vertical 4-in-a-row in col 3
    for (int i = 0; i < 3; ++i) {
        check(game_apply_move(&g_live, 3) == 1, "P1 col 3 drop");
        check(game_apply_move(&g_live, 2) == 1, "P2 col 2 drop");
    }
    check(game_apply_move(&g_live, 3) == 1, "P1 winning 4th disc in col 3");
    float tv = 0.0f;
    check(g_live.winner == 1 && game_is_terminal(&g_live, &tv) == 1, "vertical 4-in-a-row must win");
    // 2. Verify horizontal, diag-up, and diag-down bitboard win detectors
    check(c4_has_won((1ULL<<0)|(1ULL<<7)|(1ULL<<14)|(1ULL<<21)) == 1, "horizontal 4-in-a-row");
    check(c4_has_won((1ULL<<0)|(1ULL<<8)|(1ULL<<16)|(1ULL<<24)) == 1, "diag up-right 4-in-a-row");
    check(c4_has_won((1ULL<<3)|(1ULL<<9)|(1ULL<<15)|(1ULL<<21)) == 1, "diag down-right 4-in-a-row");
    printf("PASS [connect4]: 6x7 bitboard gravity & all 4-in-a-row directions verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
