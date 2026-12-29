#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [tak]: %s\n", msg); exit(1); }
}

int main(void) {
    check(wasm_mcts_get_max_legal() == GAME_MAX_LEGAL, "tak max legal export");
    wasm_game_reset();
    uint32_t mvs[GAME_MAX_LEGAL];

    // 1. Opening swap strictness (plies 0 & 1 reject Wall, Cap, pt=3, slides, OOB/upper bits)
    int nm0 = game_gen_moves(&g_live, mvs);
    check(nm0 == 25, "Tak ply 0 opening swap must have 25 flat placements");
    check(wasm_game_play(MV_PLACE(0, PT_WALL)) == 0, "ply 0 rejects Wall");
    check(wasm_game_play(MV_PLACE(0, PT_CAP)) == 0, "ply 0 rejects Cap");
    check(wasm_game_play(MV_PLACE(0, 3)) == 0, "ply 0 rejects pt=3");
    check(wasm_game_play(32u) == 0, "non-canonical mv=32 rejected");
    check(wasm_game_play(0x80000000u) == 0, "non-canonical high-bit mv rejected");
    check(wasm_game_play(MV_PLACE(0, PT_FLAT) | 0x00000100u) == 0, "non-canonical unused bits rejected");
    check(wasm_game_play(MV_SLIDE(0, 1, 1, 1)) == 0, "ply 0 rejects slide");

    check(wasm_game_play(MV_PLACE(1, PT_FLAT)) == 1, "ply 0 swap placement");
    check(g_live.height[1] == 1 && tak_top_col(&g_live, 1) == 1, "ply 0 places opponent (Ebony) flat");
    check(wasm_game_play(MV_PLACE(1, PT_FLAT)) == 0, "ply 1 rejects occupied sq");
    check(wasm_game_play(MV_PLACE(2, PT_FLAT)) == 1, "ply 1 swap placement");
    check(g_live.height[2] == 1 && tak_top_col(&g_live, 2) == 0, "ply 1 places opponent (Ivory) flat");

    // 2. Regression: OOB slide fr=25..31 & trailing dmask garbage MUST be rejected without memory corruption!
    check(wasm_game_play(MV_PLACE(0, PT_WALL)) == 1, "ply 2 Ivory Wall at sq 0");
    {
        GameState snap = g_live;
        for (int bad_fr = 25; bad_fr < 32; ++bad_fr) {
            check(wasm_game_play(MV_SLIDE(bad_fr, 0, 1, 1)) == 0, "OOB slide fr=25..31 MUST be rejected");
        }
        check(wasm_game_play(MV_SLIDE(2, 1, 1, 0xFF9)) == 0, "trailing dmask garbage MUST be rejected");
        check(wasm_game_play(MV_SLIDE(2, 1, 1, 1) | (1u << 25)) == 0, "slide unused upper bit MUST be rejected");
        // Verify GameState completely untouched!
        const uint8_t* a = (const uint8_t*)&snap;
        const uint8_t* b = (const uint8_t*)&g_live;
        for (size_t i = 0; i < sizeof(GameState); ++i) check(a[i] == b[i], "rejected invalid move must not corrupt GameState");
    }

    // 3. Capstone wall flattening vs blocking rules
    {
        GameState s; game_reset(&s); s.ply = 4; s.turn = 0;
        // Ivory capstone atop 2-high stack at c3 (12), Ebony wall at c2 (17), Ebony cap at d3 (13)
        s.stack[12] = 0ULL; s.height[12] = 2; s.top_pt[12] = PT_CAP; // 2 Ivory pieces, Cap on top
        s.stack[17] = 1ULL; s.height[17] = 1; s.top_pt[17] = PT_WALL;
        s.stack[13] = 1ULL; s.height[13] = 1; s.top_pt[13] = PT_CAP;
        // Cannot drop onto Capstone at d3 (dir=1 E)
        check(tak_slide_legal(&s, 12, 1, 1, 1) == 0, "cannot slide onto Capstone");
        // Cannot drop 2 stones at once onto Wall at c2 (dir=2 S, cnt=2, dmask=[2])
        check(tak_slide_legal(&s, 12, 2, 2, 2) == 0, "cannot drop 2 stones onto Wall even with Cap on top");
        // CAN slide solo Capstone (cnt=1, dmask=[1]) onto Wall at c2 -> flattens Wall!
        check(tak_slide_legal(&s, 12, 2, 1, 1) == 1, "solo Capstone MUST flatten Wall");
        GameState s2 = s;
        check(game_apply_move(&s2, MV_SLIDE(12, 2, 1, 1)) == 1, "apply Cap wall crush");
        check(s2.height[17] == 2 && s2.top_pt[17] == PT_CAP && tak_top_col(&s2, 17) == 0, "Cap now tops flattened wall");
    }

    // 4. Regression: High-branching position (>384 legal moves, 474 exact!) MUST NOT truncate!
    {
        GameState hb; game_reset(&hb);
        hb.ply = 40; hb.turn = 0;
        hb.stones[0] = 1; hb.caps[0] = 1; hb.stones[1] = 0; hb.caps[1] = 1;
        // 7 height-5 Ivory stacks on {0,1,3,4,5,6,8} (row 2 & col 2 empty => no road): 7*60 + 18*3 = 474!
        const int sqs[7] = {0, 1, 3, 4, 5, 6, 8};
        for (int i = 0; i < 7; ++i) {
            hb.stack[sqs[i]] = 0ULL;
            hb.height[sqs[i]] = 5;
            hb.top_pt[sqs[i]] = PT_FLAT;
        }
        int nhb = game_gen_moves(&hb, mvs);
        check(nhb == 474, "high-branching 5x5 Tak must generate all 474 moves without truncation");
    }

    // 5. Regression: Stack height > 28 (up to 43) supported cleanly with uint64_t stack!
    {
        GameState tall; game_reset(&tall);
        tall.ply = 40; tall.turn = 0;
        tall.height[12] = 28; tall.stack[12] = (1ULL << 27); tall.top_pt[12] = PT_FLAT; // top bit 27 = Ebony
        tall.height[11] = 1;  tall.stack[11] = 0ULL;         tall.top_pt[11] = PT_FLAT; // Ivory flat at b3
        check(game_apply_move(&tall, MV_SLIDE(11, 1, 1, 1)) == 1, "sliding onto height-28 stack -> height 29 MUST succeed");
        check(tall.height[12] == 29 && tak_top_col(&tall, 12) == 0, "height 29 preserves top color Ivory");
        check(((tall.stack[12] >> 27) & 1ULL) == 1ULL, "buried bit 27 Ebony preserved");
    }

    // 5b. Regression: UI state preserves true 6-bit stack height (>20) + win_road bit 28 + disconnected edge stone excluded!
    {
        GameState ui_t; game_reset(&ui_t); ui_t.ply = 40; ui_t.turn = 0;
        ui_t.height[12] = 29; ui_t.stack[12] = (1ULL << 28); ui_t.top_pt[12] = PT_FLAT;
        // Put Ivory road on col 0 (0,5,10,15,20) plus disconnected starting-edge stone at (0,4)=4
        uint32_t mask = (1u << 0) | (1u << 5) | (1u << 10) | (1u << 15) | (1u << 20) | (1u << 4);
        uint32_t chain = 0u;
        check(tak_check_road(mask, &chain) == 1, "col 0 road detected");
        check((chain & (1u << 4)) == 0u, "disconnected starting-edge stone MUST be excluded from win_chain");
        check(chain == ((1u << 0) | (1u << 5) | (1u << 10) | (1u << 15) | (1u << 20)), "exact connected road returned");
        // Verify game_write_ui_state packs height 29 in bits 22..27 and win_road in bit 28!
        g_live = ui_t;
        g_live.winner = 1; g_live.win_type = 1;
        for (int r = 0; r < 5; ++r) { g_live.height[r * 5] = 1; g_live.stack[r * 5] = 0ULL; g_live.top_pt[r * 5] = PT_FLAT; }
        g_live.height[4] = 1; g_live.stack[4] = 0ULL; g_live.top_pt[4] = PT_FLAT;
        int32_t* out = (int32_t*)wasm_game_get_state();
        uint32_t w12 = (uint32_t)out[16 + 12];
        check(((w12 >> 22) & 63u) == 29u, "UI state MUST preserve true 6-bit height 29 (>20)");
        check((((uint32_t)out[16 + 0] >> 28) & 1u) == 1u, "road square 0 has bit 28 win_road set");
        check((((uint32_t)out[16 + 4] >> 28) & 1u) == 0u, "disconnected edge square 4 has bit 28 win_road clear");
    }

    // 5c. Regression: MCTS root_mar stored on BpMctsNode/BpTtEntry & top-128 prior retention on wide positions
    {
        wasm_mcts_clear_cache();
        GameState m; game_reset(&m); m.ply = 4; m.turn = 0;
        bp_mcts_reset_to_state(&m, 0);
        uint32_t rmvs[GAME_MAX_LEGAL];
        int rnm = game_gen_moves(&m, rmvs);
        float prs[GAME_MAX_LEGAL];
        for (int i = 0; i < rnm; ++i) prs[i] = 1.0f / (float)rnm;
        bp_publish_edges(g_root_id, rmvs, prs, rnm, 0.25f, 0.42f);
        g_batch_mar[0] = -0.99f; // overwrite scratch slot to verify root_mar reads node_mar!
        uintptr_t rp = wasm_mcts_get_result(0);
        float* rf = (float*)rp;
        check(rf[16] > 0.41f && rf[16] < 0.43f, "wasm_mcts_get_result MUST return root node_mar, not g_batch_mar[0]");
    }

    // 6. Double-road awards active mover & post-terminal blocks all moves
    {
        GameState dr; game_reset(&dr); dr.ply = 20; dr.turn = 0; // Ivory to move
        // Ivory flats on col 0 rows 0..3; Ebony flats on col 4 rows 0..3; row 4 col 0 empty; Ebony on (4,4) already
        for (int r = 0; r < 4; ++r) {
            dr.height[r*5 + 0] = 1; dr.stack[r*5 + 0] = 0ULL; dr.top_pt[r*5 + 0] = PT_FLAT;
            dr.height[r*5 + 4] = 1; dr.stack[r*5 + 4] = 1ULL; dr.top_pt[r*5 + 4] = PT_FLAT;
        }
        // Put stack on (4,4) with Ebony buried and Ivory on top: sliding Ivory West to (4,3) wouldn't complete Ivory road;
        // instead put stack on (4,1): Ivory on top of Ebony -> slide to (4,0) completes Ivory road AND uncovers Ebony on (4,1)!
        dr.height[4*5 + 4] = 0; // put Ebony road on col 1 rows 0..3 instead!
        for (int r = 0; r < 4; ++r) {
            dr.height[r*5 + 4] = 0;
            dr.height[r*5 + 1] = 1; dr.stack[r*5 + 1] = 1ULL; dr.top_pt[r*5 + 1] = PT_FLAT;
        }
        dr.height[4*5 + 1] = 2; dr.stack[4*5 + 1] = 1ULL; dr.top_pt[4*5 + 1] = PT_FLAT; // bottom=Ebony(1), top=Ivory(0)
        check(game_apply_move(&dr, MV_SLIDE(21, 3, 1, 1)) == 1, "double-road slide applies");
        check(dr.winner == 1 && dr.win_type == 1, "double road MUST award active mover (Ivory)");
        check(game_gen_moves(&dr, mvs) == 0 && game_apply_move(&dr, MV_PLACE(24, PT_FLAT)) == 0, "terminal blocks moves");
    }

    // 7. wasm_game_hash determinism: reset invariance, move/slide sensitivity, replay parity
    {
        wasm_game_reset();
        const uint32_t* hp = (const uint32_t*)wasm_game_hash();
        uint64_t h0 = ((uint64_t)hp[1] << 32) | hp[0];
        const uint32_t hseq[5] = {
            MV_PLACE(0, PT_FLAT),
            MV_PLACE(24, PT_FLAT),
            MV_PLACE(12, PT_CAP),
            MV_PLACE(13, PT_WALL),
            MV_SLIDE(12, 1, 1, 1)
        };
        uint64_t hh[6];
        hh[0] = h0;
        for (int i = 0; i < 5; ++i) {
            check(wasm_game_play(hseq[i]) == 1, "tak hash move");
            hp = (const uint32_t*)wasm_game_hash();
            hh[i + 1] = ((uint64_t)hp[1] << 32) | hp[0];
            check(hh[i + 1] != hh[i], "tak wasm_game_hash changes on move");
        }
        wasm_game_reset();
        hp = (const uint32_t*)wasm_game_hash();
        check((((uint64_t)hp[1] << 32) | hp[0]) == h0, "tak post-reset hash equals initial hash");
        for (int i = 0; i < 5; ++i) {
            check(wasm_game_play(hseq[i]) == 1, "tak replay move");
            hp = (const uint32_t*)wasm_game_hash();
            check((((uint64_t)hp[1] << 32) | hp[0]) == hh[i + 1], "tak replay produces identical wasm_game_hash");
        }
    }

    printf("PASS [tak]: 5x5 Tak swap, OOB/canonical guards, 474-move high-branching, height>28 & double-road verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
