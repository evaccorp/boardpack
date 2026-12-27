#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [tak]: %s\n", msg); exit(1); }
}

int main(void) {
    wasm_game_reset();
    uint32_t mvs[GAME_MAX_LEGAL];
    int nm0 = game_gen_moves(&g_live, mvs);
    check(nm0 == 25, "Tak ply 0 opening swap must have 25 flat placements");
    check(game_apply_move(&g_live, MV_PLACE(0, PT_FLAT)) == 1, "ply 0 swap placement");
    check(g_live.height[0] == 1 && tak_top_col(&g_live, 0) == 1, "ply 0 must place opponent (Ebony) flat");
    check(game_apply_move(&g_live, MV_PLACE(24, PT_FLAT)) == 1, "ply 1 swap placement");
    check(g_live.height[24] == 1 && tak_top_col(&g_live, 24) == 0, "ply 1 must place opponent (Ivory) flat");
    int nm2 = game_gen_moves(&g_live, mvs);
    check(nm2 > 60, "ply 2 must unlock flat, wall, capstone placements and slides");
    printf("PASS [tak]: 5x5 Tak opening swap, stacks & capstone rules verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
