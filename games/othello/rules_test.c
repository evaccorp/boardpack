#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [othello]: %s\n", msg); exit(1); }
}

int main(void) {
    uint64_t my  = (1ULL << 28) | (1ULL << 35);
    uint64_t opp = (1ULL << 27) | (1ULL << 36);
    uint64_t leg = legal_moves_bb(my, opp);
    check(__builtin_popcountll(leg) == 4, "opening must have exactly 4 legal moves");
    check((leg & (1ULL << 19)) != 0ULL, "d3 (sq 19) must be legal");
    uint64_t fl = flips_bb(my, opp, 19);
    check(fl == (1ULL << 27), "d3 must flip exactly d4 (sq 27)");
    uint64_t n_my = my | (1ULL << 19) | fl;
    uint64_t n_opp = opp & ~fl;
    check(__builtin_popcountll(n_my) == 4 && __builtin_popcountll(n_opp) == 1, "disc counts after d3 must be 4 vs 1");
    check(__builtin_popcountll(legal_moves_bb(n_opp, n_my)) == 3, "white must have 3 legal replies after d3");
    printf("PASS [othello]: SWAR bitboard legal moves & flips verified (MAX_BATCH=%d)\n", MAX_BATCH);
    return 0;
}
