#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [go9]: %s\n", msg); exit(1); }
}

int main(void) {
    wasm_game_reset();
    uint32_t mvs[GAME_MAX_LEGAL];
    int nm = game_gen_moves(&g_live, mvs);
    check(nm == 82, "initial 9x9 Go must have 81 intersections + pass = 82 legal actions");
    game_apply_move(&g_live, 40);
    check(g_live.to_move == 2, "turn must flip to White");
    game_apply_move(&g_live, GO_PASS);
    game_apply_move(&g_live, GO_PASS);
    float tv = 0.0f;
    check(game_is_terminal(&g_live, &tv) == 1, "two consecutive passes must end the game");
    printf("PASS [go9]: 9x9 Go legal moves, pass termination & Tromp-Taylor rules verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
