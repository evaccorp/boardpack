#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [go13]: %s\n", msg); exit(1); }
}

int main(void) {
    check(GO_N == 13 && GO_PTS == 169 && GO_PASS == 169 && GO_ACTIONS == 170, "go13 constants");
    check(wasm_mcts_get_max_legal() == GAME_MAX_LEGAL, "go13 max legal export");

    wasm_game_reset();
    uint32_t mvs[GAME_MAX_LEGAL];
    int nm = game_gen_moves(&g_live, mvs);
    check(nm == 170, "initial 13x13 Go must have 169 + pass = 170 legal actions");

    // Test word boundary shifts across 64-bit word 0 -> 1 -> 2 (sq 63, 64, 127, 128, 168)
    int test_sqs[] = {0, 12, 63, 64, 84, 127, 128, 156, 168};
    for (int i = 0; i < 9; ++i) check(wasm_game_play(test_sqs[i]) == 1, "play across 192-bit word boundaries");
    check(wasm_game_play(84) == 0, "occupied G7 rejected");
    check(wasm_game_play(-1) == 0 && wasm_game_play(170) == 0, "OOB rejected");

    // Suicide & capture at bottom-right corner (12,12) = sq 168 (word 2!)
    wasm_game_reset();
    check(wasm_game_play(84) == 1, "B center");
    check(wasm_game_play(167) == 1, "W (12,11)");
    check(wasm_game_play(85) == 1, "B dummy");
    check(wasm_game_play(155) == 1, "W (11,12)");
    check(go_is_legal(&g_live, 168) == 0 && wasm_game_play(168) == 0, "corner (12,12) suicide rejected");
    check(wasm_game_play(166) == 1, "B (12,10)");
    check(wasm_game_play(0) == 1, "W dummy");
    check(wasm_game_play(154) == 1, "B (11,11)");
    check(wasm_game_play(1) == 1, "W dummy");
    check(wasm_game_play(142) == 1, "B (10,12)");
    check(wasm_game_play(2) == 1, "W dummy");
    check(go_is_legal(&g_live, 168) == 1 && wasm_game_play(168) == 1, "corner (12,12) capture allowed");
    check(g_live.cap_b == 2 && !gobb_test(g_live.white, 167) && !gobb_test(g_live.white, 155), "both corner W stones captured");

    // Dual scoring + dead-stone check on 13x13
    wasm_game_reset();
    for (int r = 0; r < 13; ++r) {
        gobb_set(&g_live.black, r * 13 + 5);
        gobb_set(&g_live.white, r * 13 + 7);
    }
    GoScoreDetail sc;
    wasm_game_set_rules(0, 75);
    go_compute_score(&g_live, g_dead_b, g_dead_w, &sc);
    // B: 13 stones + 65 terr = 78.0; W: 13 stones + 65 terr + 7.5 = 85.5 -> diff = -75
    check(sc.terr_b == 65 && sc.terr_w == 65 && sc.cn_b10 == 780 && sc.cn_w10 == 855 && sc.active_diff10 == -75, "13x13 Chinese exact");
    wasm_game_set_rules(1, 65);
    go_compute_score(&g_live, g_dead_b, g_dead_w, &sc);
    check(sc.jp_b10 == 650 && sc.jp_w10 == 715 && sc.active_diff10 == -65, "13x13 Japanese exact");
    int32_t* est = (int32_t*)wasm_game_estimate_territory(64);
    check(est[8] == 64 && est[4] >= 40 && est[5] >= 40, "13x13 MC territory estimator sanity");

    // 16-plane tactical + global encoding verification (matches go_rules.c bit-for-bit!)
    wasm_game_reset();
    wasm_game_set_rules(1, 65);
    g_sp.C_in = 16;
    check(wasm_game_play(1) == 1 && wasm_game_play(0) == 1, "setup corner Atari for 16-plane test");
    uint8_t pl16[16 * GO_PTS];
    game_encode_planes(&g_live, pl16);
    check(pl16[0 * GO_PTS + 1] == 1 && pl16[1 * GO_PTS + 0] == 1 && pl16[2 * GO_PTS + 13] == 1, "16p stones/empty");
    check(pl16[5 * GO_PTS + 1] == 1, "16p B(0,1) has 2 liberties");
    check(pl16[8 * GO_PTS + 0] == 1, "16p W(0,0) in Atari (1 lib)");
    check(pl16[12 * GO_PTS + 0] == 1, "16p last_move == (0,0)");
    check(pl16[13 * GO_PTS + 13] == 1, "16p capture_spot == (1,0)");
    check(pl16[14 * GO_PTS + 0] == 0 && pl16[15 * GO_PTS + 0] == 1, "16p Black to move + Japanese rules");
    check(wasm_game_play(13) == 1, "Black captures W(0,0)");
    game_encode_planes(&g_live, pl16);
    check(pl16[14 * GO_PTS + 0] == 1 && pl16[14 * GO_PTS + 168] == 1 && pl16[12 * GO_PTS + 13] == 1, "16p White to move + last_move==13");
    g_sp.C_in = 4;
    wasm_game_set_rules(0, 75);

    // 8-game randomized bijection fuzz
    uint64_t rng = 0x13131313ABCDEF01ULL;
    for (int g = 0; g < 8; ++g) {
        wasm_game_reset();
        for (int step = 0; step < 345; ++step) {
            int n = game_gen_moves(&g_live, mvs);
            uint8_t in_gen[GO_ACTIONS] = {0};
            for (int i = 0; i < n; ++i) { check(mvs[i] < GO_ACTIONS, "move in range"); in_gen[mvs[i]] = 1; }
            for (int a = 0; a < GO_ACTIONS; ++a) {
                int leg = go_is_legal(&g_live, a);
                GameState cp = g_live;
                int applied = go_play(&cp, a);
                check(leg == (int)in_gen[a] && leg == applied, "13x13 bijection");
            }
            if (n == 0) break;
            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
            int idx = (n > 1 && ((rng >> 60) != 0)) ? (int)((rng >> 33) % (uint64_t)(n - 1)) : (n - 1);
            check(wasm_game_play((int)mvs[idx]) == 1, "random legal 13x13 move applies");
        }
        float tv = 0.0f;
        check(game_is_terminal(&g_live, &tv) == 1 && game_gen_moves(&g_live, mvs) == 0, "13x13 terminates cleanly");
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
        check(h0_jp != h0_cn, "go13 wasm_game_hash distinguishes Chinese vs Japanese rules");
        const int hseq[4] = {84, 42, GO_PASS, 126};
        uint64_t hh[5];
        hh[0] = h0_jp;
        for (int i = 0; i < 4; ++i) {
            check(wasm_game_play(hseq[i]) == 1, "go13 hash move");
            hp = (const uint32_t*)wasm_game_hash();
            hh[i + 1] = ((uint64_t)hp[1] << 32) | hp[0];
            check(hh[i + 1] != hh[i], "go13 hash changes on move/pass");
        }
        wasm_game_reset();
        for (int i = 0; i < 4; ++i) {
            check(wasm_game_play(hseq[i]) == 1, "go13 replay move");
            hp = (const uint32_t*)wasm_game_hash();
            check((((uint64_t)hp[1] << 32) | hp[0]) == hh[i + 1], "go13 replay hash parity");
        }
        wasm_game_set_rules(0, 75);
    }

    printf("PASS [go13]: 13x13 Go 192-bit bitboards, Chinese/Japanese scoring, MC estimator, wasm_game_hash & 8-game bijection verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
