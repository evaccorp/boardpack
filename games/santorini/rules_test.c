#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [santorini]: %s\n", msg); exit(1); }
}

int main(void) {
    wasm_game_reset();
    uint32_t mvs[GAME_MAX_LEGAL];
    check(game_gen_moves(&g_live, mvs) == 25, "setup ply 0 must have 25 squares");
    // Place 4 workers: P1 on (1,1)=6, P2 on (3,3)=18, P1 on (1,3)=8, P2 on (3,1)=16
    check(game_apply_move(&g_live, MV_SETUP(6)) == 1, "P1 worker 0 setup");
    check(game_apply_move(&g_live, MV_SETUP(18)) == 1, "P2 worker 0 setup");
    check(game_apply_move(&g_live, MV_SETUP(8)) == 1, "P1 worker 1 setup");
    check(game_apply_move(&g_live, MV_SETUP(16)) == 1, "P2 worker 1 setup");
    int nm = game_gen_moves(&g_live, mvs);
    check(nm > 20, "ply 4 must generate move+build actions");
    // Verify instant Level-3 climb win
    g_live.level[6] = 2;
    g_live.level[7] = 3;
    check(game_apply_move(&g_live, MV_STEP(6, 7, SAN_NO_BUILD)) == 1, "climbing L2->L3 must succeed");
    float tv = 0.0f;
    check(g_live.winner == 1 && game_is_terminal(&g_live, &tv) == 1, "stepping onto L3 roof must immediately win");
    printf("PASS [santorini]: 5x5 Santorini setup, move+build & L3 win rules verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
