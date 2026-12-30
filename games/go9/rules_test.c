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
    check(wasm_game_play(40) == 1, "B dummy");
    check(wasm_game_play(1) == 1, "W (0,1)");
    check(wasm_game_play(41) == 1, "B dummy");
    check(wasm_game_play(9) == 1, "W (1,0)");
    check(go_is_legal(&g_live, 0) == 0 && wasm_game_play(0) == 0, "Black single-stone corner suicide must be rejected");
    check(wasm_game_play(2) == 1, "B (0,2)");
    check(wasm_game_play(80) == 1, "W dummy");
    check(wasm_game_play(10) == 1, "B (1,1)");
    check(wasm_game_play(79) == 1, "W dummy");
    check(wasm_game_play(18) == 1, "B (2,0)");
    check(wasm_game_play(78) == 1, "W dummy");
    check(go_is_legal(&g_live, 0) == 1 && wasm_game_play(0) == 1, "Black playing (0,0) capturing 2 White groups must be ALLOWED");
    check(g_live.cap_b == 2 && !gobb_test(g_live.white, 1) && !gobb_test(g_live.white, 9), "both White stones captured");

    // 4. Simple Ko lifecycle
    wasm_game_reset();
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

    // 5. Terminal rejection
    float tv = 0.0f;
    check(game_is_terminal(&g_live, &tv) == 1, "two consecutive passes must end the game");
    check(game_gen_moves(&g_live, mvs) == 0, "terminal Go must generate 0 moves");
    check(go_is_legal(&g_live, 40) == 0 && go_is_legal(&g_live, GO_PASS) == 0, "go_is_legal must reject moves/pass when terminal");
    check(wasm_game_play(40) == 0 && wasm_game_play(GO_PASS) == 0, "wasm_game_play must reject moves/pass when terminal");
    check(wasm_game_try_solver(1) == -1, "solver on terminal Go must return -1");

    // 6. Snapback ALLOWED
    wasm_game_reset();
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

    // 6b. Active Ko with only eyes remaining MUST NOT trigger false auto-pass
    {
        GameState ko_eyes;
        go_reset(&ko_eyes);
        ko_eyes.to_move = 1;
        ko_eyes.ply = 60;
        ko_eyes.passes = 0;
        for (int i = 0; i < GO_PTS; ++i) {
            if (i != 0 && i != 80) gobb_set(&ko_eyes.black, i);
        }
        ko_eyes.ko_point = 0;
        g_live = ko_eyes;
        check(go_is_true_eye(&g_live, 80, 1) == 1, "sq 80 is a Black simple eye");
        check(wasm_game_try_solver(1) == -1, "active Ko MUST prevent Branch-2 auto-pass");
        g_live.ko_point = -1;
        gobb_set(&g_live.black, 0);
        check(wasm_game_try_solver(1) == GO_PASS, "eyes-only with no Ko MUST auto-pass");
    }

    // 7. Dual Scoring (Chinese 7.5 vs Japanese 6.5) + Dead-Stone +2 Swing + Self-Territory Penalty
    {
        wasm_game_reset();
        // Divide 9x9 cleanly: Black wall at col 3 (9 stones), White wall at col 5 (9 stones),
        // col 4 is neutral dame (9 pts), cols 0..2 = 27 Black terr, cols 6..8 = 27 White terr.
        for (int r = 0; r < 9; ++r) {
            gobb_set(&g_live.black, r * 9 + 3);
            gobb_set(&g_live.white, r * 9 + 5);
        }
        g_live.cap_b = 3;
        g_live.cap_w = 1;
        GoScoreDetail sc;
        wasm_game_set_rules(0, 75);
        go_compute_score(&g_live, g_dead_b, g_dead_w, &sc);
        // Chinese: B = 9 + 27 = 36.0, W = 9 + 27 + 7.5 = 43.5 -> diff = -7.5 (-75)
        check(sc.live_b == 9 && sc.live_w == 9 && sc.terr_b == 27 && sc.terr_w == 27, "clean split counts");
        check(sc.cn_b10 == 360 && sc.cn_w10 == 435 && sc.active_diff10 == -75, "Chinese 7.5 exact math");
        // Japanese: B = 27 + 3 = 30.0, W = 27 + 1 + 6.5 = 34.5 -> diff = -4.5 (-45)
        wasm_game_set_rules(1, 65);
        go_compute_score(&g_live, g_dead_b, g_dead_w, &sc);
        check(sc.jp_b10 == 300 && sc.jp_w10 == 345 && sc.active_diff10 == -45, "Japanese 6.5 exact math");

        // Playing 1 extra Black stone inside Black's own territory (0,0):
        // Chinese unchanged (36.0), Japanese drops by 1.0 (29.0)!
        gobb_set(&g_live.black, 0);
        go_compute_score(&g_live, g_dead_b, g_dead_w, &sc);
        check(sc.cn_b10 == 360, "Chinese score invariant to playing inside own territory");
        check(sc.jp_b10 == 290, "Japanese score loses 1 pt when filling own territory");

        // Drop a lone dead White stone at (1,1)=10 inside Black territory and mark it dead!
        gobb_set(&g_live.white, 10);
        check(wasm_game_toggle_dead(10) == 1, "toggle dead stone at (1,1)");
        go_compute_score(&g_live, g_dead_b, g_dead_w, &sc);
        // Vacates (1,1) back to Black territory (26 pts -> same 26), dead_w = 1 -> Japanese B = 26 + 3 + 1 = 30.0!
        check(sc.dead_w == 1 && sc.terr_b == 26 && sc.jp_b10 == 300, "Japanese dead stone gives +1 territory +1 prisoner");
        check(sc.cn_b10 == 360 && sc.cn_w10 == 435, "Chinese dead stone vacates point to Black and removes White stone");

        // Auto dead-stone Monte-Carlo detector MUST detect lone trapped White stone at (1,1) as dead!
        wasm_game_clear_dead();
        // Give both walls solid 2-eye structures & test MC estimator on lone trapped W stone at (1,1)
        gobb_set(&g_live.black, 0 * 9 + 1);
        gobb_set(&g_live.black, 0 * 9 + 2);
        gobb_set(&g_live.black, 2 * 9 + 0);
        gobb_set(&g_live.black, 2 * 9 + 1);
        gobb_set(&g_live.black, 2 * 9 + 2);
        int32_t* est = (int32_t*)wasm_game_auto_mark_dead(128);
        check(est[8] == 128, "MC ran 128 playouts");
        check(gobb_test(g_dead_w, 10) == 1, "MC auto dead-stone detector must mark lone trapped White stone dead");
        check(est[4] >= 15 && est[5] >= 15, "MC estimator identifies both Black and White territory");
        wasm_game_set_rules(0, 75);
    }

    // 8. 20-game randomized bijection fuzz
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

    // 9. wasm_game_hash determinism: reset invariance, move/pass/ruleset sensitivity, replay parity
    {
        wasm_game_set_rules(0, 75);
        wasm_game_reset();
        const uint32_t* hp = (const uint32_t*)wasm_game_hash();
        uint64_t h0_cn = ((uint64_t)hp[1] << 32) | hp[0];
        wasm_game_set_rules(1, 65);
        hp = (const uint32_t*)wasm_game_hash();
        uint64_t h0_jp = ((uint64_t)hp[1] << 32) | hp[0];
        check(h0_jp != h0_cn, "go9 wasm_game_hash must distinguish Chinese vs Japanese rules");
        wasm_game_set_rules(0, 75);
        const int hseq[5] = {40, 20, 60, GO_PASS, 22};
        uint64_t hh[6];
        hh[0] = h0_cn;
        for (int i = 0; i < 5; ++i) {
            check(wasm_game_play(hseq[i]) == 1, "go9 hash move");
            hp = (const uint32_t*)wasm_game_hash();
            hh[i + 1] = ((uint64_t)hp[1] << 32) | hp[0];
            check(hh[i + 1] != hh[i], "go9 wasm_game_hash must change on move/pass");
        }
        wasm_game_reset();
        hp = (const uint32_t*)wasm_game_hash();
        check((((uint64_t)hp[1] << 32) | hp[0]) == h0_cn, "go9 post-reset hash equals initial hash");
        for (int i = 0; i < 5; ++i) {
            check(wasm_game_play(hseq[i]) == 1, "go9 replay move");
            hp = (const uint32_t*)wasm_game_hash();
            check((((uint64_t)hp[1] << 32) | hp[0]) == hh[i + 1], "go9 replay produces identical wasm_game_hash");
        }
    }

    printf("PASS [go9]: 9x9 Go rules, Chinese/Japanese scoring, dead-stone MC estimator, wasm_game_hash & 20-game bijection verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
