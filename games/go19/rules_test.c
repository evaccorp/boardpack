#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [go19]: %s\n", msg); exit(1); }
}

int main(void) {
    check(GO_N == 19 && GO_PTS == 361 && GO_PASS == 361 && GO_ACTIONS == 362, "go19 constants");
    check(GO_WORDS == 6 && wasm_mcts_get_max_legal() == GAME_MAX_LEGAL, "go19 384-bit bitboard & max legal");

    wasm_game_reset();
    uint32_t mvs[GAME_MAX_LEGAL];
    int nm = game_gen_moves(&g_live, mvs);
    check(nm == 362, "initial 19x19 Go must have 361 + pass = 362 legal actions");

    // Test all 6 64-bit word boundaries (sq 63/64, 127/128, 191/192, 255/256, 319/320, 360)
    int bnd[] = {0, 18, 63, 64, 127, 128, 180, 191, 192, 255, 256, 319, 320, 342, 360};
    for (int i = 0; i < 15; ++i) check(wasm_game_play(bnd[i]) == 1, "play across all 6 words");
    check(wasm_game_play(180) == 0, "occupied Tengen K10 rejected");
    check(wasm_game_play(-1) == 0 && wasm_game_play(362) == 0, "OOB rejected");

    // Suicide & capture at bottom-right corner (18,18) = sq 360 (word 5!)
    wasm_game_reset();
    check(wasm_game_play(180) == 1, "B Tengen");
    check(wasm_game_play(359) == 1, "W (18,17)");
    check(wasm_game_play(181) == 1, "B dummy");
    check(wasm_game_play(341) == 1, "W (17,18)");
    check(go_is_legal(&g_live, 360) == 0 && wasm_game_play(360) == 0, "19x19 corner (18,18) suicide rejected");
    check(wasm_game_play(358) == 1, "B (18,16)");
    check(wasm_game_play(0) == 1, "W dummy");
    check(wasm_game_play(340) == 1, "B (17,17)");
    check(wasm_game_play(1) == 1, "W dummy");
    check(wasm_game_play(322) == 1, "B (16,18)");
    check(wasm_game_play(2) == 1, "W dummy");
    check(go_is_legal(&g_live, 360) == 1 && wasm_game_play(360) == 1, "19x19 corner capture allowed");
    check(g_live.cap_b == 2 && !gobb_test(g_live.white, 359) && !gobb_test(g_live.white, 341), "both corner W stones captured");

    // Dual scoring + dead-stone check on 19x19
    wasm_game_reset();
    for (int r = 0; r < 19; ++r) {
        gobb_set(&g_live.black, r * 19 + 8);
        gobb_set(&g_live.white, r * 19 + 10);
    }
    GoScoreDetail sc;
    wasm_game_set_rules(0, 75);
    go_compute_score(&g_live, g_dead_b, g_dead_w, &sc);
    // B: 19 stones + 8*19=152 terr = 171.0; W: 19 + 152 + 7.5 = 178.5 -> diff = -75
    check(sc.terr_b == 152 && sc.terr_w == 152 && sc.cn_b10 == 1710 && sc.cn_w10 == 1785 && sc.active_diff10 == -75, "19x19 Chinese exact");
    wasm_game_set_rules(1, 65);
    go_compute_score(&g_live, g_dead_b, g_dead_w, &sc);
    check(sc.jp_b10 == 1520 && sc.jp_w10 == 1585 && sc.active_diff10 == -65, "19x19 Japanese exact");
    // Reinforce Black's left & White's right sectors with 4th-line interior walls so they cannot be invaded in MC playouts
    for (int r = 0; r < 19; ++r) {
        if (r != 5 && r != 13) {
            gobb_set(&g_live.black, r * 19 + 3);
            gobb_set(&g_live.white, r * 19 + 15);
        }
    }
    int32_t* est = (int32_t*)wasm_game_estimate_territory(48);
    check(est[8] == 48 && est[4] >= 75 && est[5] >= 75, "19x19 MC territory estimator sanity");
    wasm_game_set_rules(0, 75);

    // 4-game randomized bijection fuzz
    uint64_t rng = 0x19191919FEDCBA98ULL;
    for (int g = 0; g < 4; ++g) {
        wasm_game_reset();
        for (int step = 0; step < 525; ++step) {
            int n = game_gen_moves(&g_live, mvs);
            uint8_t in_gen[GO_ACTIONS] = {0};
            for (int i = 0; i < n; ++i) { check(mvs[i] < GO_ACTIONS, "move in range"); in_gen[mvs[i]] = 1; }
            for (int a = 0; a < GO_ACTIONS; ++a) {
                int leg = go_is_legal(&g_live, a);
                GameState cp = g_live;
                int applied = go_play(&cp, a);
                check(leg == (int)in_gen[a] && leg == applied, "19x19 bijection");
            }
            if (n == 0) break;
            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
            int idx = (n > 1 && ((rng >> 60) != 0)) ? (int)((rng >> 33) % (uint64_t)(n - 1)) : (n - 1);
            check(wasm_game_play((int)mvs[idx]) == 1, "random legal 19x19 move applies");
        }
        float tv = 0.0f;
        check(game_is_terminal(&g_live, &tv) == 1 && game_gen_moves(&g_live, mvs) == 0, "19x19 terminates cleanly");
    }

    // wasm_game_hash determinism & Chinese/Japanese rule sensitivity
    {
        wasm_game_set_rules(0, 75);
        wasm_game_reset();
        const uint32_t* hp = (const uint32_t*)wasm_game_hash();
        uint64_t h0_cn = ((uint64_t)hp[1] << 32) | hp[0];
        wasm_game_set_rules(1, 65);
        hp = (const uint32_t*)wasm_game_hash();
        uint64_t h0_jp = ((uint64_t)hp[1] << 32) | hp[0];
        check(h0_jp != h0_cn, "go19 wasm_game_hash distinguishes Chinese vs Japanese rules");
        const int hseq[4] = {180, 60, GO_PASS, 300};
        uint64_t hh[5];
        hh[0] = h0_jp;
        for (int i = 0; i < 4; ++i) {
            check(wasm_game_play(hseq[i]) == 1, "go19 hash move");
            hp = (const uint32_t*)wasm_game_hash();
            hh[i + 1] = ((uint64_t)hp[1] << 32) | hp[0];
            check(hh[i + 1] != hh[i], "go19 hash changes on move/pass");
        }
        wasm_game_reset();
        for (int i = 0; i < 4; ++i) {
            check(wasm_game_play(hseq[i]) == 1, "go19 replay move");
            hp = (const uint32_t*)wasm_game_hash();
            check((((uint64_t)hp[1] << 32) | hp[0]) == hh[i + 1], "go19 replay hash parity");
        }
        wasm_game_set_rules(0, 75);
    }

    printf("PASS [go19]: 19x19 Go 384-bit bitboards, Chinese/Japanese scoring, MC estimator, wasm_game_hash & 4-game bijection verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
