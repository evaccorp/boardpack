#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [hex11]: %s\n", msg); exit(1); }
}

int main(void) {
    // 1. Fresh module pre-reset safety + MCTS stride
    check(wasm_mcts_get_max_legal() == GAME_MAX_LEGAL, "hex11 max legal export");
    check(wasm_game_play(60) == 1 && g_live.board[60] == 1 && g_live.turn == 2 && g_live.winner == 0,
          "direct wasm_game_play before reset must auto-init live state");

    // 2. Empty board, OOB & occupied rejection
    wasm_game_reset();
    uint32_t mvs[GAME_MAX_LEGAL];
    check(game_gen_moves(&g_live, mvs) == 121, "empty 11x11 Hex must have 121 legal moves");
    check(wasm_game_swap() == 0, "swap rejected on ply 0");
    check(wasm_game_play(-2) == 0 && wasm_game_play(-1) == 0 && wasm_game_play(121) == 0 && wasm_game_play(999) == 0, "OOB rejected");
    check(wasm_game_play(5) == 1, "ply 0 Red plays (0,5)");
    check(wasm_game_play(5) == 0, "occupied square rejected");

    // 3. Pie Rule Swap soundness & Zobrist turn-parity invariant
    check(wasm_game_swap() == 1, "ply 1 swap succeeds");
    check(g_live.board[5] == 0 && g_live.board[55] == 2, "swap transposes (0,5)->(5,0) Blue and frees (0,5)");
    check(g_live.ply == 2 && g_live.stones == 1 && g_live.turn == 1, "post-swap ply=2, stones=1, turn=1");
    check(wasm_game_swap() == 0, "double swap rejected on ply 2");
    check(wasm_game_play(55) == 0, "swapped cell (5,0) is occupied & rejected");
    check(wasm_game_play(5) == 1, "original off-diagonal cell (0,5) is now empty & legal");
    uint64_t h_swap_turn2 = g_live.hash; // Red@5, Blue@55, turn=2

    wasm_game_reset();
    check(wasm_game_play(5) == 1 && wasm_game_play(55) == 1, "normal game Red@5 Blue@55");
    check(g_live.turn == 1 && g_live.hash != h_swap_turn2, "post-swap hash must NOT collide with opposite-turn hash");
    check((g_live.hash ^ g_hex_zturn) == h_swap_turn2, "post-swap hash differs by exact g_hex_zturn");

    // 4. Regression: Post-swap 120-stone non-terminal board (ply==121, stones==120) MUST allow 121st winning move!
    wasm_game_reset();
    check(wasm_game_play(5) == 1 && wasm_game_swap() == 1, "swap (0,5)->(5,0)"); // Blue@55
    int red_sq[60], rc = 0, blue_sq[59], bc = 0;
    for (int r = 0; r < 11; ++r) {
        for (int c = 0; c < 11; ++c) {
            int sq = r * 11 + c;
            if (sq == 60 || sq == 55) continue; // center (5,5) stays open; (5,0) already Blue
            int is_red = (c == 5) || (r < 5 && c < 5) || (r > 5 && c > 5);
            if (is_red) red_sq[rc++] = sq;
            else blue_sq[bc++] = sq;
        }
    }
    check(rc == 60 && bc == 59, "120-stone partition check");
    for (int i = 0; i < 60; ++i) {
        check(wasm_game_play(red_sq[i]) == 1, "fill Red");
        if (i < 59) check(wasm_game_play(blue_sq[i]) == 1, "fill Blue");
    }
    float tv = 0.0f;
    check(g_live.ply == 121 && g_live.stones == 120 && g_live.winner == 0, "120 stones on board, winner==0");
    check(game_is_terminal(&g_live, &tv) == 0, "post-swap 120-stone board MUST NOT be terminal draw");
    int32_t* st = (int32_t*)wasm_game_get_state();
    check(st[7] == 0, "wasm_game_get_state terminal flag must be 0");
    check(game_gen_moves(&g_live, mvs) == 1 && mvs[0] == 60, "only center (5,5) legal");
    check(wasm_game_try_solver(1) == 60, "solver must find winning center move (5,5)");
    check(wasm_game_play(60) == 1 && g_live.winner == 2, "121st stone completes Blue win");
    check(game_is_terminal(&g_live, &tv) == 1 && wasm_game_play(0) == 0, "post-win moves rejected");

    // 5. Straight N-S Red win & post-win rejection
    wasm_game_reset();
    for (int r = 0; r < 11; ++r) {
        check(wasm_game_play(r * 11 + 5) == 1, "Red col 5");
        if (r < 10) check(wasm_game_play(r * 11 + 0) == 1, "Blue col 0");
    }
    check(g_live.winner == 1 && game_is_terminal(&g_live, &tv) == 1, "Red N-S column must win 11x11 Hex");
    check(game_gen_moves(&g_live, mvs) == 0 && wasm_game_play(1) == 0 && wasm_game_try_solver(1) == -1, "terminal blocks all moves");

    // 6. wasm_game_hash determinism: reset invariance (valid even if internal game_hash==0 at ply 0), swap & replay parity
    {
        wasm_game_reset();
        check(game_hash(&g_live) == 0ULL, "hex11 internal ply-0 game_hash is 0ULL");
        const uint32_t* hp = (const uint32_t*)wasm_game_hash();
        uint64_t h0 = ((uint64_t)hp[1] << 32) | hp[0];
        check(wasm_game_play(15) == 1, "hex11 hash move 1");
        hp = (const uint32_t*)wasm_game_hash();
        uint64_t h1 = ((uint64_t)hp[1] << 32) | hp[0];
        check(h1 != h0, "hex11 hash changes on ply 1");
        check(wasm_game_swap() == 1, "hex11 hash swap");
        hp = (const uint32_t*)wasm_game_hash();
        uint64_t h2 = ((uint64_t)hp[1] << 32) | hp[0];
        check(h2 != h1 && h2 != h0, "hex11 hash changes on Pie Swap");
        check(wasm_game_play(60) == 1, "hex11 hash move 3");
        hp = (const uint32_t*)wasm_game_hash();
        uint64_t h3 = ((uint64_t)hp[1] << 32) | hp[0];
        check(h3 != h2, "hex11 hash changes on ply 3");

        wasm_game_reset();
        hp = (const uint32_t*)wasm_game_hash();
        check((((uint64_t)hp[1] << 32) | hp[0]) == h0, "hex11 post-reset hash equals initial hash");
        check(wasm_game_play(15) == 1, "hex11 replay 1");
        hp = (const uint32_t*)wasm_game_hash();
        check((((uint64_t)hp[1] << 32) | hp[0]) == h1, "hex11 replay ply 1 hash parity");
        check(wasm_game_swap() == 1, "hex11 replay swap");
        hp = (const uint32_t*)wasm_game_hash();
        check((((uint64_t)hp[1] << 32) | hp[0]) == h2, "hex11 replay swap hash parity");
        check(wasm_game_play(60) == 1, "hex11 replay 3");
        hp = (const uint32_t*)wasm_game_hash();
        check((((uint64_t)hp[1] << 32) | hp[0]) == h3, "hex11 replay ply 3 hash parity");
    }

    // 7. Read-only Spinor Mind peek & 0-ply priors + depth-1/depth-2 subtree reuse invariance
    {
        wasm_game_reset();
        wasm_mcts_clear_cache();
        check(wasm_game_play(60) == 1, "setup ply 1");
        check(wasm_game_peek_mcts(0) == 0, "peek before any search must return 0");

        // Stateless 0-ply eval must NOT mutate MCTS tree or TT!
        g_batch_val[0] = 0.25f;
        g_batch_mar[0] = 0.12f;
        for (int i = 0; i <= BP_MAX_N; ++i) g_batch_logits[i] = (i == 42) ? 2.0f : 0.0f;
        uintptr_t p0 = wasm_game_eval_root_priors();
        check(p0 != 0, "eval_root_priors returns non-null");
        const int32_t* r0 = (const int32_t*)p0;
        const float* rf0 = (const float*)p0;
        check(r0[17] == 120, "0-ply priors has 120 legal moves");
        check(rf0[15] > 0.24f && rf0[15] < 0.26f, "0-ply root_q matches g_batch_val[0]");
        check(rf0[16] > 0.11f && rf0[16] < 0.13f, "0-ply root_mar matches g_batch_mar[0]");
        check(r0[18 + GAME_MAX_LEGAL + 0] == 0, "0-ply priors have zero visits");
        check(g_root_id == -1 && g_node_cnt == 0 && g_edge_cnt == 0 && g_total_sims == 0,
              "eval_root_priors must NOT mutate tree counters");
        int tt_nonempty = 0;
        for (int i = 0; i < MCTS_TT_SIZE; ++i) if (g_tt[i].hash != 0ULL) tt_nonempty++;
        check(tt_nonempty == 0, "eval_root_priors must NOT write to g_tt");

        // Run a real synthetic MCTS search on ply 1 (12 sims -> builds depth-1 & depth-2 nodes)
        check(wasm_game_reset_mcts(0) == 0, "initial root unexpanded");
        for (int iter = 0; iter < 12; ++iter) {
            int bn = wasm_mcts_select_batch_slot(0, 1, 12, 1.5f, 1.0f, 0.25f, 1.0f);
            if (bn <= 0) break;
            for (int b = 0; b < bn; ++b) {
                g_batch_val[b] = 0.15f;
                g_batch_mar[b] = 0.05f;
                for (int i = 0; i <= BP_MAX_N; ++i) g_batch_logits[b * (BP_MAX_N + 1) + i] = (i == 50) ? 3.5f : 0.0f;
            }
            wasm_mcts_expand_backprop_slot(0, bn, 1.0f);
        }
        const int32_t* sr = (const int32_t*)wasm_mcts_get_result(0);
        int best_mv = sr[0];
        check(best_mv >= 0 && best_mv < HEX_CELLS && best_mv != 60, "MCTS picked legal move");
        int saved_root = g_root_id;
        int saved_nodes = g_node_cnt;
        int saved_edges = g_edge_cnt;
        int saved_sims = g_total_sims;
        uint32_t saved_gen = g_mcts_gen;
        check(saved_nodes >= 3, "MCTS expanded multiple nodes");

        // Commit AI move -> advance g_live by +1 ply -> peek must find depth-1 child READ-ONLY!
        check(wasm_game_play(best_mv) == 1, "commit AI move");
        uintptr_t p1 = wasm_game_peek_mcts(0);
        check(p1 != 0, "peek at depth-1 child must succeed");
        const int32_t* r1 = (const int32_t*)p1;
        check(r1[5] > 0 && r1[17] == 119, "depth-1 peek returns expanded child stats");
        check(g_root_id == saved_root && g_node_cnt == saved_nodes && g_edge_cnt == saved_edges &&
              g_total_sims == saved_sims && g_mcts_gen == saved_gen,
              "peek must NOT mutate g_root_id, g_node_cnt, g_edge_cnt, g_total_sims, or g_mcts_gen");

        // Now advance another +1 ply (human plays top reply) -> reset_mcts(reuse=1) must reuse grandchild!
        int reply_mv = r1[0];
        check(reply_mv >= 0 && reply_mv < HEX_CELLS, "depth-1 child has top reply");
        check(wasm_game_play(reply_mv) == 1, "human plays reply");
        int reused_exp = wasm_game_reset_mcts(1);
        check(g_node_cnt == saved_nodes, "reset_mcts(reuse=1) after +2 plies must reuse subtree without zeroing g_node_cnt");
        (void)reused_exp;
    }

    printf("PASS [hex11]: 11x11 Hex union-find, Pie Swap, Zobrist parity, post-swap 120-stone win & read-only MCTS peek verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
