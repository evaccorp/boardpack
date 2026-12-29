#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [santorini]: %s\n", msg); exit(1); }
}

static void assert_bijection_16bit(const GameState* s) {
    uint32_t mvs[GAME_MAX_LEGAL];
    int nm = game_gen_moves(s, mvs);
    static uint8_t in_gen[65536];
    bp_zero(in_gen, sizeof(in_gen));
    for (int i = 0; i < nm; ++i) {
        check(mvs[i] <= 0xFFFFu, "generated move fits in 16 bits");
        in_gen[mvs[i]] = 1;
    }
    for (uint32_t mv = 0; mv <= 0xFFFFu; ++mv) {
        GameState cp = *s;
        int ok = game_apply_move(&cp, mv);
        check(ok == (int)in_gen[mv], "exhaustive [0..0xFFFF] bijection: apply_move == in(gen_moves)");
    }
}

int main(void) {
    check(wasm_mcts_get_max_legal() == GAME_MAX_LEGAL, "santorini max legal export");
    wasm_game_reset();
    uint32_t mvs[GAME_MAX_LEGAL];

    // 1. Setup phase soundness & completeness (25, 24, 23, 22) + upper-bit rejection
    check(game_gen_moves(&g_live, mvs) == 25, "setup ply 0 must have 25 squares");
    assert_bijection_16bit(&g_live);
    check(wasm_game_play(25u) == 0 && wasm_game_play(32u) == 0 && wasm_game_play(64u) == 0 && wasm_game_play(0x10000u) == 0,
          "setup OOB / upper-bit moves rejected");
    check(wasm_game_play(MV_STEP(0, 1, 2)) == 0, "setup rejects step move");

    check(wasm_game_play(MV_SETUP(6)) == 1, "P1 worker 0 setup");
    check(wasm_game_play(MV_SETUP(6)) == 0, "setup rejects occupied square");
    check(game_gen_moves(&g_live, mvs) == 24, "setup ply 1 has 24 squares");
    check(wasm_game_play(MV_SETUP(18)) == 1, "P2 worker 0 setup");
    check(game_gen_moves(&g_live, mvs) == 23, "setup ply 2 has 23 squares");
    check(wasm_game_play(MV_SETUP(8)) == 1, "P1 worker 1 setup");
    check(game_gen_moves(&g_live, mvs) == 22, "setup ply 3 has 22 squares");
    check(wasm_game_play(MV_SETUP(16)) == 1, "P2 worker 1 setup");

    // 2. Step phase exhaustive bijection, upper-bit rejection, climb/+2, drop, build-on-vacated
    int nm = game_gen_moves(&g_live, mvs);
    check(nm > 20, "ply 4 must generate move+build actions");
    assert_bijection_16bit(&g_live);
    check(wasm_game_play(mvs[0] | 0x10000u) == 0 && wasm_game_play(mvs[0] | 0xFFFF0000u) == 0,
          "step move with non-zero upper 16 bits MUST be rejected");
    check(wasm_game_play(MV_SETUP(0)) == 0, "step phase rejects setup move");

    // Building back onto vacated `fr` (6 -> 7, build on 6) MUST be allowed!
    check(wasm_game_play(MV_STEP(6, 7, 6)) == 1, "building back on vacated square MUST succeed");
    check(g_live.workers[0][0] == 7 && g_live.level[6] == 1, "builder moved to 7 and built L1 on 6");

    // Climb > +1 rejected; drop L2 -> L0 allowed
    {
        GameState st = g_live;
        st.turn = 1;
        st.level[7] = 0; st.level[12] = 2; // +2 climb
        check(game_apply_move(&st, MV_STEP(7, 12, 7)) == 0, "climbing L0->L2 (+2) MUST be rejected");
        st.level[7] = 2; st.level[12] = 0; // -2 drop
        check(game_apply_move(&st, MV_STEP(7, 12, 7)) == 1, "dropping L2->L0 MUST be allowed");
    }

    // 3. Instant L3 win even when ALL other neighbors of L3 are Domes (and rejects non-NO_BUILD on L3!)
    {
        GameState w = g_live;
        w.turn = 1;
        w.workers[0][0] = 6; w.level[6] = 2;
        w.level[7] = 3;
        // Dome every other neighbor of 7: {1,2,3,8,11,12,13}
        int doms[] = {1, 2, 3, 8, 11, 12, 13};
        for (int i = 0; i < 7; ++i) w.level[doms[i]] = 4;
        check(game_apply_move(&w, MV_STEP(6, 7, 6)) == 0, "L3 ascent with build target MUST be rejected");
        assert_bijection_16bit(&w);
        check(game_apply_move(&w, MV_STEP(6, 7, SAN_NO_BUILD)) == 1, "L2->L3 with SAN_NO_BUILD wins immediately");
        float tv = 0.0f;
        check(w.winner == 1 && w.win_type == 1 && game_is_terminal(&w, &tv) == 1, "L3 ascent triggers instant win");
        check(game_gen_moves(&w, mvs) == 0 && game_apply_move(&w, MV_STEP(18, 17, 18)) == 0, "post-win moves rejected");
    }

    // 4. Trapped player loses immediately & post-trap moves rejected
    {
        GameState tr; game_reset(&tr);
        tr.ply = 10; tr.turn = 1;
        tr.workers[0][0] = 12; tr.workers[0][1] = 24;
        tr.workers[1][0] = 0;  tr.workers[1][1] = 4;
        // Surround Terracotta workers at (0,0)=0 (nbs 1,5,6) and (0,4)=4 (nbs 3,8,9) with L2+ towers/Domes, leaving only 6 at L3 for Azure to Dome!
        tr.level[1] = 4; tr.level[5] = 4; tr.level[6] = 3;
        tr.level[3] = 4; tr.level[8] = 4; tr.level[9] = 4;
        // Azure moves 12->11 and domes 6 -> Terracotta has 0 legal moves -> Azure wins by trap!
        check(game_apply_move(&tr, MV_STEP(12, 11, 6)) == 1, "trapping build applies");
        float tv = 0.0f;
        check(tr.winner == 1 && tr.win_type == 2 && game_is_terminal(&tr, &tv) == 1, "trapped opponent loses immediately");
        check(game_gen_moves(&tr, mvs) == 0, "trapped terminal has 0 legal moves");
    }

    // 5. Regression: solver distinguishes Forced Trap Win (bit16=0) vs Forced Dome Defense (bit16=1)
    {
        GameState fd; game_reset(&fd);
        fd.ply = 10; fd.turn = 1; // Azure to move
        // Terracotta builder at 0 (L2) threatens L3 at 1 (all other tiles around 1 are domes except 6 where Azure stands!)
        fd.workers[1][0] = 0; fd.level[0] = 2; fd.level[1] = 3;
        fd.workers[1][1] = 24; fd.level[24] = 0;
        fd.workers[0][0] = 6; fd.level[6] = 0; // Azure builder 0 can ONLY move 6->5 and dome 1? Wait: 5 is adj to 1!
        fd.workers[0][1] = 20; fd.level[20] = 0;
        // Dome neighbors of 6 except 5 (nbs of 6: 0(occ),1(L3),2,5,7,10,11,12) and dome neighbors of 20 (15,16,21)
        int d_all[] = {2, 7, 10, 11, 12, 15, 16, 21};
        for (int i = 0; i < 8; ++i) fd.level[d_all[i]] = 4;
        // Now Azure can ONLY move 6->5 and build on {1(Dome stops threat!) or 6(leaves threat!)} -> unique safe defense = 6->5+1!
        g_live = fd;
        int32_t raw = wasm_game_try_solver(1);
        check(raw >= 0 && (raw & 0x10000) != 0, "unique Forced Dome Defense MUST set bit 16");
        check((uint32_t)(raw & 0xFFFF) == MV_STEP(6, 5, 1), "Forced Dome Defense picks 6->5+1");
    }

    // 6. wasm_game_hash determinism: reset invariance, setup+step sensitivity, replay parity
    {
        wasm_game_reset();
        const uint32_t* hp = (const uint32_t*)wasm_game_hash();
        uint64_t h0 = ((uint64_t)hp[1] << 32) | hp[0];
        const uint32_t hseq[6] = {
            MV_SETUP(6), MV_SETUP(18), MV_SETUP(8), MV_SETUP(16),
            MV_STEP(6, 7, 6), MV_STEP(18, 17, 18)
        };
        uint64_t hh[7];
        hh[0] = h0;
        for (int i = 0; i < 6; ++i) {
            check(wasm_game_play(hseq[i]) == 1, "santorini hash move");
            hp = (const uint32_t*)wasm_game_hash();
            hh[i + 1] = ((uint64_t)hp[1] << 32) | hp[0];
            check(hh[i + 1] != hh[i], "santorini wasm_game_hash changes on move");
        }
        wasm_game_reset();
        hp = (const uint32_t*)wasm_game_hash();
        check((((uint64_t)hp[1] << 32) | hp[0]) == h0, "santorini post-reset hash equals initial hash");
        for (int i = 0; i < 6; ++i) {
            check(wasm_game_play(hseq[i]) == 1, "santorini replay move");
            hp = (const uint32_t*)wasm_game_hash();
            check((((uint64_t)hp[1] << 32) | hp[0]) == hh[i + 1], "santorini replay produces identical wasm_game_hash");
        }
    }

    printf("PASS [santorini]: 5x5 Santorini setup, [0..0xFFFF] bijection, climb/drop, vacated build, L3 win & trap verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
