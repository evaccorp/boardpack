#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [hex11]: %s\n", msg); exit(1); }
}

int main(void) {
    wasm_game_reset();
    uint32_t mvs[GAME_MAX_LEGAL];
    int nm = game_gen_moves(&g_live, mvs);
    check(nm == 121, "empty 11x11 Hex must have 121 legal moves");
    for (int r = 0; r < 11; ++r) {
        game_apply_move(&g_live, (uint32_t)(r * 11 + 5));
        if (r < 10) {
            game_apply_move(&g_live, (uint32_t)(r * 11 + 0));
        }
    }
    float tv = 0.0f;
    check(g_live.winner == 1 && game_is_terminal(&g_live, &tv) == 1, "Red N-S column must win 11x11 Hex");
    printf("PASS [hex11]: 11x11 Hex union-find connection & terminal rules verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
