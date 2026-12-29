#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [hex9]: %s\n", msg); exit(1); }
}

int main(void) {
    // 1. Fresh module pre-reset safety + MCTS stride
    check(wasm_mcts_get_max_legal() == GAME_MAX_LEGAL, "hex9 max legal export");
    check(wasm_game_play(40) == 1 && g_live.board[40] == 1 && g_live.turn == 2 && g_live.winner == 0,
          "direct wasm_game_play before reset must auto-init live state");

    // 2. Empty board, OOB & occupied rejection
    wasm_game_reset();
    uint32_t mvs[GAME_MAX_LEGAL];
    check(game_gen_moves(&g_live, mvs) == 81, "empty 9x9 Hex must have 81 legal moves");
    check(wasm_game_swap() == 0, "swap rejected on ply 0");
    check(wasm_game_play(-2) == 0 && wasm_game_play(-1) == 0 && wasm_game_play(81) == 0 && wasm_game_play(999) == 0, "OOB rejected");
    check(wasm_game_play(4) == 1, "ply 0 Red plays (0,4)");
    check(wasm_game_play(4) == 0, "occupied square rejected");

    // 3. Pie Rule Swap soundness & Zobrist turn-parity invariant
    check(wasm_game_swap() == 1, "ply 1 swap succeeds");
    check(g_live.board[4] == 0 && g_live.board[36] == 2, "swap transposes (0,4)->(4,0) Blue and frees (0,4)");
    check(g_live.ply == 2 && g_live.stones == 1 && g_live.turn == 1, "post-swap ply=2, stones=1, turn=1");
    check(wasm_game_swap() == 0, "double swap rejected on ply 2");
    check(wasm_game_play(36) == 0, "swapped cell (4,0) is occupied & rejected");
    check(wasm_game_play(4) == 1, "original off-diagonal cell (0,4) is now empty & legal");
    uint64_t h_swap_turn2 = g_live.hash; // Red@4, Blue@36, turn=2

    // Compare against normal game reaching Red@4, Blue@36, turn=1
    wasm_game_reset();
    check(wasm_game_play(4) == 1 && wasm_game_play(36) == 1, "normal game Red@4 Blue@36");
    check(g_live.turn == 1 && g_live.hash != h_swap_turn2, "post-swap hash must NOT collide with opposite-turn hash");
    check((g_live.hash ^ g_hex_zturn) == h_swap_turn2, "post-swap hash differs by exact g_hex_zturn");

    // 4. Regression: Post-swap 80-stone non-terminal board (ply==81, stones==80) MUST allow 81st winning move!
    wasm_game_reset();
    check(wasm_game_play(4) == 1 && wasm_game_swap() == 1, "swap (0,4)->(4,0)"); // Blue@36
    int red_sq[40], rc = 0, blue_sq[39], bc = 0;
    for (int r = 0; r < 9; ++r) {
        for (int c = 0; c < 9; ++c) {
            int sq = r * 9 + c;
            if (sq == 40 || sq == 36) continue; // center (4,4) stays open; (4,0) already Blue
            int is_red = (c == 4) || (r < 4 && c < 4) || (r > 4 && c > 4);
            if (is_red) red_sq[rc++] = sq;
            else blue_sq[bc++] = sq;
        }
    }
    check(rc == 40 && bc == 39, "80-stone partition check");
    for (int i = 0; i < 40; ++i) {
        check(wasm_game_play(red_sq[i]) == 1, "fill Red");
        if (i < 39) check(wasm_game_play(blue_sq[i]) == 1, "fill Blue");
    }
    float tv = 0.0f;
    check(g_live.ply == 81 && g_live.stones == 80 && g_live.winner == 0, "80 stones on board, winner==0");
    check(game_is_terminal(&g_live, &tv) == 0, "post-swap 80-stone board MUST NOT be terminal draw");
    int32_t* st = (int32_t*)wasm_game_get_state();
    check(st[7] == 0, "wasm_game_get_state terminal flag must be 0");
    check(game_gen_moves(&g_live, mvs) == 1 && mvs[0] == 40, "only center (4,4) legal");
    check(wasm_game_try_solver(1) == 40, "solver must find winning center move (4,4)");
    check(wasm_game_play(40) == 1 && g_live.winner == 2, "81st stone completes Blue win");
    check(game_is_terminal(&g_live, &tv) == 1 && wasm_game_play(0) == 0, "post-win moves rejected");

    // 5. Straight N-S Red win & post-win rejection + no wrap-around across row edges
    wasm_game_reset();
    for (int r = 0; r < 9; ++r) {
        check(wasm_game_play(r * 9 + 4) == 1, "Red col 4");
        if (r < 8) check(wasm_game_play(r * 9 + 0) == 1, "Blue col 0");
    }
    check(g_live.winner == 1 && game_is_terminal(&g_live, &tv) == 1, "Red N-S column must trigger win");
    check(game_gen_moves(&g_live, mvs) == 0 && wasm_game_play(1) == 0 && wasm_game_try_solver(1) == -1, "terminal blocks all moves");

    // 5b. Regression: solver distinguishes 1-ply win (<81) vs unique forced block (>=81)
    {
        wasm_game_reset();
        // Red builds col 4 rows 0..7 (8 of 9); Blue blocks (8,3)=75 so (8,4)=76 is Red's UNIQUE 1-ply threat -> encoded as 76 + 81 = 157!
        for (int r = 0; r < 8; ++r) {
            check(wasm_game_play(r * 9 + 4) == 1, "Red col 4 setup");
            if (r < 6) check(wasm_game_play(r * 9 + 0) == 1, "Blue col 0 setup");
            else if (r == 6) check(wasm_game_play(8 * 9 + 3) == 1, "Blue blocks (8,3)=75 leaving only (8,4)=76");
        }
        check(g_live.turn == 2 && g_live.winner == 0, "Blue to move facing unique Red 1-ply threat at sq 76");
        int sres = wasm_game_try_solver(1);
        check(sres == 76 + HEX_CELLS, "unique forced block MUST encode as sq + HEX_CELLS");
    }

    // 6. wasm_game_hash determinism: reset invariance (valid even if internal game_hash==0 at ply 0), swap & replay parity
    {
        wasm_game_reset();
        check(game_hash(&g_live) == 0ULL, "hex9 internal ply-0 game_hash is 0ULL");
        const uint32_t* hp = (const uint32_t*)wasm_game_hash();
        uint64_t h0 = ((uint64_t)hp[1] << 32) | hp[0];
        check(wasm_game_play(12) == 1, "hex9 hash move 1");
        hp = (const uint32_t*)wasm_game_hash();
        uint64_t h1 = ((uint64_t)hp[1] << 32) | hp[0];
        check(h1 != h0, "hex9 hash changes on ply 1");
        check(wasm_game_swap() == 1, "hex9 hash swap");
        hp = (const uint32_t*)wasm_game_hash();
        uint64_t h2 = ((uint64_t)hp[1] << 32) | hp[0];
        check(h2 != h1 && h2 != h0, "hex9 hash changes on Pie Swap");
        check(wasm_game_play(40) == 1, "hex9 hash move 3");
        hp = (const uint32_t*)wasm_game_hash();
        uint64_t h3 = ((uint64_t)hp[1] << 32) | hp[0];
        check(h3 != h2, "hex9 hash changes on ply 3");

        wasm_game_reset();
        hp = (const uint32_t*)wasm_game_hash();
        check((((uint64_t)hp[1] << 32) | hp[0]) == h0, "hex9 post-reset hash equals initial hash");
        check(wasm_game_play(12) == 1, "hex9 replay 1");
        hp = (const uint32_t*)wasm_game_hash();
        check((((uint64_t)hp[1] << 32) | hp[0]) == h1, "hex9 replay ply 1 hash parity");
        check(wasm_game_swap() == 1, "hex9 replay swap");
        hp = (const uint32_t*)wasm_game_hash();
        check((((uint64_t)hp[1] << 32) | hp[0]) == h2, "hex9 replay swap hash parity");
        check(wasm_game_play(40) == 1, "hex9 replay 3");
        hp = (const uint32_t*)wasm_game_hash();
        check((((uint64_t)hp[1] << 32) | hp[0]) == h3, "hex9 replay ply 3 hash parity");
    }

    printf("PASS [hex9]: 9x9 Hex union-find, Pie Swap, Zobrist parity & post-swap 80-stone win verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
