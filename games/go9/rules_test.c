#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [go9]: %s\n", msg); exit(1); }
}

int main(void) {
    // 1. Fresh module safety before explicit reset
    check(wasm_mcts_get_max_legal() == GAME_MAX_LEGAL, "go9 max legal export");
    check(wasm_game_try_solver(1) == -1, "solver on fresh empty board must return -1 (not PASS)");

    wasm_game_reset();
    uint32_t mvs[GAME_MAX_LEGAL];
    int nm = game_gen_moves(&g_live, mvs);
    check(nm == 82, "initial 9x9 Go must have 81 intersections + pass = 82 legal actions");

    // 2. Occupied & OOB rejection
    check(wasm_game_play(40) == 1, "play E5");
    check(wasm_game_play(40) == 0, "occupied E5 rejected");
    check(wasm_game_play(-1) == 0 && wasm_game_play(82) == 0 && wasm_game_play(255) == 0, "OOB actions rejected");

    // 3. Single-stone suicide rejected & capture-that-looks-like-suicide allowed
    wasm_game_reset();
    // Surround corner (0,0)=0 with White at (0,1)=1 and (1,0)=9
    check(wasm_game_play(40) == 1, "B dummy");
    check(wasm_game_play(1) == 1, "W (0,1)");
    check(wasm_game_play(41) == 1, "B dummy");
    check(wasm_game_play(9) == 1, "W (1,0)");
    check(go_is_legal(&g_live, 0) == 0 && wasm_game_play(0) == 0, "Black single-stone corner suicide must be rejected");
    // Now surround White (0,1)=1 and (1,0)=9 with Black at (0,2)=2, (1,1)=10, (2,0)=18 so (0,0) captures BOTH!
    check(wasm_game_play(2) == 1, "B (0,2)");
    check(wasm_game_play(80) == 1, "W dummy");
    check(wasm_game_play(10) == 1, "B (1,1)");
    check(wasm_game_play(79) == 1, "W dummy");
    check(wasm_game_play(18) == 1, "B (2,0)");
    check(wasm_game_play(78) == 1, "W dummy");
    check(go_is_legal(&g_live, 0) == 1 && wasm_game_play(0) == 1, "Black playing (0,0) capturing 2 White groups must be ALLOWED");
    check(g_live.cap_b == 2 && !u128_test(g_live.white, 1) && !u128_test(g_live.white, 9), "both White stones captured");

    // 4. Simple Ko lifecycle (reject immediate recapture, allow after another move or pass)
    wasm_game_reset();
    // B: (0,1)=1, (1,0)=9, (1,2)=11, (2,1)=19; W: (0,2)=2, (1,3)=12, (2,2)=20 -> W plays (1,1)=10 capturing? No, let B capture W at (1,1):
    // Standard center ko:
    // B at (1,2)=11, (2,1)=19, (2,3)=21, (3,2)=29; W at (1,3)=12, (2,4)=22, (3,3)=30, and W at (2,2)=20?
    // Wait: B at (1,2)=11, (2,1)=19, (3,2)=29; W at (1,3)=12, (2,4)=22, (3,3)=30, (2,2)=20.
    // B plays (2,3)=21 capturing W(2,2)=20! Then W cannot immediately play (2,2)=20 (Ko!).
    int b_ko[] = {11, 19, 29};
    int w_ko[] = {12, 22, 30, 20};
    for (int i = 0; i < 3; ++i) {
        check(wasm_game_play(b_ko[i]) == 1, "ko setup B");
        check(wasm_game_play(w_ko[i]) == 1, "ko setup W");
    }
    check(wasm_game_play(80) == 1, "B tenuki");
    check(wasm_game_play(w_ko[3]) == 1, "W (2,2)");
    check(wasm_game_play(21) == 1, "B captures (2,2) creating Ko");
    check(g_live.ko_point == 20, "ko_point must be 20");
    check(go_is_legal(&g_live, 20) == 0 && wasm_game_play(20) == 0, "immediate Ko recapture must be rejected");
    check(wasm_game_play(GO_PASS) == 1, "W passes to clear Ko");
    check(g_live.ko_point == -1, "Ko cleared after pass");
    check(wasm_game_play(GO_PASS) == 1, "B passes -> double pass terminal!");

    // 5. Regression: terminal game (passes >= 2) MUST reject all moves & passes and NEVER resurrect!
    float tv = 0.0f;
    check(game_is_terminal(&g_live, &tv) == 1, "two consecutive passes must end the game");
    check(game_gen_moves(&g_live, mvs) == 0, "terminal Go must generate 0 moves");
    check(go_is_legal(&g_live, 40) == 0 && go_is_legal(&g_live, GO_PASS) == 0, "go_is_legal must reject moves/pass when terminal");
    check(wasm_game_play(40) == 0 && wasm_game_play(GO_PASS) == 0, "wasm_game_play must reject moves/pass when terminal");
    check(g_live.passes == 2 && game_is_terminal(&g_live, &tv) == 1, "finished game must never resurrect");
    check(wasm_game_try_solver(1) == -1, "solver on terminal Go must return -1");

    // 6. Snapback ALLOWED (must NOT falsely set ko_point)
    wasm_game_reset();
    // Corner snapback: B at (0,0)=0, (0,2)=2, (1,2)=11, (2,0)=18, (2,1)=19; W at (1,0)=9, (1,1)=10
    int sb_b[] = {0, 2, 11, 18, 19};
    int sb_w[] = {9, 10, 70, 71};
    for (int i = 0; i < 4; ++i) {
        check(wasm_game_play(sb_b[i]) == 1, "snapback B");
        check(wasm_game_play(sb_w[i]) == 1, "snapback W");
    }
    check(wasm_game_play(sb_b[4]) == 1, "snapback B5");
    check(wasm_game_play(1) == 1, "W plays (0,1) capturing B(0,0) in snapback shape");
    check(g_live.ko_point == -1, "snapback capture connects to W chain so ko_point must be -1");
    check(go_is_legal(&g_live, 0) == 1 && wasm_game_play(0) == 1, "B immediate snapback recapture at (0,0) must be ALLOWED");
    check(g_live.cap_b == 3, "snapback recaptures all 3 White stones");

    // 6b. Regression: active Ko with only eyes remaining MUST NOT trigger false auto-pass!
    {
        GameState ko_eyes;
        go_reset(&ko_eyes);
        ko_eyes.to_move = 1;
        ko_eyes.ply = 60;
        ko_eyes.passes = 0;
        // Fill board with Black except a Ko point (0) and one Black simple eye (80)
        for (int i = 0; i < GO_PTS; ++i) {
            if (i != 0 && i != 80) ko_eyes.black = u128_or(ko_eyes.black, u128_bit(i));
        }
        ko_eyes.ko_point = 0;
        g_live = ko_eyes;
        check(go_is_true_eye(&g_live, 80, 1) == 1, "sq 80 is a Black simple eye");
        check(wasm_game_try_solver(1) == -1, "active Ko MUST prevent Branch-2 auto-pass");
        g_live.ko_point = -1;
        // With Ko cleared and sq 0 occupied by Black, only eye 80 remains -> auto-pass triggers!
        g_live.black = u128_or(g_live.black, u128_bit(0));
        check(wasm_game_try_solver(1) == GO_PASS, "eyes-only with no Ko MUST auto-pass");
    }

    // 7. 20-game randomized bijection fuzz: go_is_legal == in(game_gen_moves) == go_play(copy)
    uint64_t rng = 0xDEADBEEF09090909ULL;
    for (int g = 0; g < 20; ++g) {
        wasm_game_reset();
        for (int step = 0; step < 205; ++step) {
            int n = game_gen_moves(&g_live, mvs);
            uint8_t in_gen[GO_ACTIONS] = {0};
            for (int i = 0; i < n; ++i) { check(mvs[i] < GO_ACTIONS, "move in range"); in_gen[mvs[i]] = 1; }
            for (int a = 0; a < GO_ACTIONS; ++a) {
                int leg = go_is_legal(&g_live, a);
                GameState cp = g_live;
                int applied = go_play(&cp, a);
                check(leg == (int)in_gen[a] && leg == applied, "go_is_legal == game_gen_moves == go_play bijection");
            }
            if (n == 0) break;
            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
            int idx = (n > 1 && ((rng >> 60) != 0)) ? (int)((rng >> 33) % (uint64_t)(n - 1)) : (n - 1);
            check(wasm_game_play((int)mvs[idx]) == 1, "random legal Go move applies");
        }
        check(game_is_terminal(&g_live, &tv) == 1 && game_gen_moves(&g_live, mvs) == 0, "game terminates cleanly with 0 legal moves");
    }

    // 8. wasm_game_hash determinism: reset invariance, move/pass sensitivity, replay parity
    {
        wasm_game_reset();
        const uint32_t* hp = (const uint32_t*)wasm_game_hash();
        uint64_t h0 = ((uint64_t)hp[1] << 32) | hp[0];
        const int hseq[5] = {40, 20, 60, GO_PASS, 22};
        uint64_t hh[6];
        hh[0] = h0;
        for (int i = 0; i < 5; ++i) {
            check(wasm_game_play(hseq[i]) == 1, "go9 hash move");
            hp = (const uint32_t*)wasm_game_hash();
            hh[i + 1] = ((uint64_t)hp[1] << 32) | hp[0];
            check(hh[i + 1] != hh[i], "go9 wasm_game_hash must change on move/pass");
        }
        wasm_game_reset();
        hp = (const uint32_t*)wasm_game_hash();
        check((((uint64_t)hp[1] << 32) | hp[0]) == h0, "go9 post-reset hash equals initial hash");
        for (int i = 0; i < 5; ++i) {
            check(wasm_game_play(hseq[i]) == 1, "go9 replay move");
            hp = (const uint32_t*)wasm_game_hash();
            check((((uint64_t)hp[1] << 32) | hp[0]) == hh[i + 1], "go9 replay produces identical wasm_game_hash");
        }
    }

    printf("PASS [go9]: 9x9 Go suicide, Ko, snapback, terminal rejection & 20-game bijection verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
