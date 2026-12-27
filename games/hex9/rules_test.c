#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [hex9]: %s\n", msg); exit(1); }
}

int main(void) {
    wasm_game_reset();
    uint32_t mvs[GAME_MAX_LEGAL];
    int nm = game_gen_moves(&g_live, mvs);
    check(nm == 81, "empty 9x9 Hex must have 81 legal moves");
    // Build a straight North->South winning column for Red (P1) on col 4
    for (int r = 0; r < 9; ++r) {
        game_apply_move(&g_live, (uint32_t)(r * 9 + 4));
        if (r < 8) {
            game_apply_move(&g_live, (uint32_t)(r * 9 + 0));
        }
    }
    float tv = 0.0f;
    check(g_live.winner == 1 && game_is_terminal(&g_live, &tv) == 1, "Red N-S column must trigger win");
    printf("PASS [hex9]: 9x9 Hex union-find connection & terminal rules verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
