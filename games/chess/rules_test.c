#include <stdio.h>
#include <stdlib.h>
#define TEST_PERFT
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [chess]: %s\n", msg); exit(1); }
}

int main(void) {
    wasm_game_reset();
    check(ch_perft(&g_live, 1) == 20ULL, "perft(1) must be 20");
    check(ch_perft(&g_live, 2) == 400ULL, "perft(2) must be 400");
    check(ch_perft(&g_live, 3) == 8902ULL, "perft(3) must be 8902");
    uint8_t planes[18 * 64];
    game_encode_planes(&g_live, planes);
    int pawns = 0;
    for (int sq = 0; sq < 64; ++sq) pawns += planes[sq];
    check(pawns == 8, "initial white pawn plane must have 8 pawns");
    printf("PASS [chess]: FIDE perft(1..3) = 20 / 400 / 8902 & plane encoder verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
