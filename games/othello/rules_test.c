#include <stdio.h>
#include <stdlib.h>
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [othello]: %s\n", msg); exit(1); }
}

static uint64_t ref_flips(uint64_t my, uint64_t opp, int sq) {
    if (sq < 0 || sq >= 64) return 0ULL;
    if (((my | opp) >> sq) & 1ULL) return 0ULL;
    static const int dr[8] = {-1,-1,-1, 0,0, 1,1,1};
    static const int dc[8] = {-1, 0, 1,-1,1,-1,0,1};
    int r0 = sq >> 3, c0 = sq & 7;
    uint64_t total = 0ULL;
    for (int d = 0; d < 8; ++d) {
        int r = r0 + dr[d], c = c0 + dc[d];
        uint64_t line = 0ULL;
        while (r >= 0 && r < 8 && c >= 0 && c < 8) {
            uint64_t b = 1ULL << ((r << 3) | c);
            if (opp & b) { line |= b; }
            else if (my & b) { total |= line; break; }
            else break;
            r += dr[d]; c += dc[d];
        }
    }
    return total;
}

static uint64_t ref_legal(uint64_t my, uint64_t opp) {
    uint64_t leg = 0ULL;
    for (int sq = 0; sq < 64; ++sq) {
        if (ref_flips(my, opp, sq) != 0ULL) leg |= (1ULL << sq);
    }
    return leg;
}

int main(void) {
    // 1. Opening position basics
    uint64_t my  = (1ULL << 28) | (1ULL << 35);
    uint64_t opp = (1ULL << 27) | (1ULL << 36);
    uint64_t leg = legal_moves_bb(my, opp);
    check(__builtin_popcountll(leg) == 4, "opening must have exactly 4 legal moves");
    check((leg & (1ULL << 19)) != 0ULL, "d3 (sq 19) must be legal");
    uint64_t fl = flips_bb(my, opp, 19);
    check(fl == (1ULL << 27), "d3 must flip exactly d4 (sq 27)");

    // 2. Regression: occupied squares (own AND opponent) MUST return 0 flips!
    // Play 1. D3 (19), 2. C3 (18) -> Black {19,28,35}, White {18,27,36}; own disc D3 brackets D4..D5!
    {
        uint64_t b = (1ULL << 19) | (1ULL << 28) | (1ULL << 35);
        uint64_t w = (1ULL << 18) | (1ULL << 27) | (1ULL << 36);
        check(flips_bb(b, w, 19) == 0ULL, "clicking own disc D3 must NOT flip D4");
        uint32_t* out = (uint32_t*)wasm_flips((uint32_t)b, (uint32_t)(b >> 32), (uint32_t)w, (uint32_t)(w >> 32), 19);
        check(out[0] == 0u && out[1] == 0u, "wasm_flips on own disc must return 0");
    }
    // Play 1. D3 (19), 2. C5 (34), 3. F6 (45), 4. C3 (18) -> opponent disc C3 brackets D4..E5!
    {
        uint64_t b = (1ULL << 19) | (1ULL << 28) | (1ULL << 36) | (1ULL << 45);
        uint64_t w = (1ULL << 18) | (1ULL << 27) | (1ULL << 34) | (1ULL << 35);
        check(flips_bb(b, w, 18) == 0ULL, "clicking opponent disc C3 must NOT flip D4");
        check((legal_moves_bb(b, w) & (b | w)) == 0ULL, "legal moves must never overlap occupied squares");
    }

    // 3. Regression: out-of-range sq must return 0 (no mod-64 shift aliasing!)
    check(flips_bb(my, opp, -1) == 0ULL, "sq=-1 rejected");
    check(flips_bb(my, opp, -45) == 0ULL, "sq=-45 rejected");
    check(flips_bb(my, opp, 64) == 0ULL, "sq=64 rejected");
    check(flips_bb(my, opp, 83) == 0ULL, "sq=83 (19+64) must NOT alias D3");
    check(flips_bb(my, opp, 127) == 0ULL, "sq=127 rejected");

    // 4. Wrap-around & 6-disc full-span checks
    {
        uint64_t b = (1ULL << 6), w = (1ULL << 7); // G1, H1 -> must NOT wrap to A2 (8)
        check((legal_moves_bb(b, w) & (1ULL << 8)) == 0ULL, "no H1->A2 wraparound");
        check(flips_bb(b, w, 8) == 0ULL, "no H1->A2 flip wraparound");
        uint64_t b2 = (1ULL << 0), w2 = 0x7EULL; // A1=my, B1..G1=opp -> H1 (7) flips all 6
        check(flips_bb(b2, w2, 7) == w2, "6-disc horizontal span flips all 6");
        uint64_t b3 = (1ULL << 0), w3 = (1ULL<<9)|(1ULL<<18)|(1ULL<<27)|(1ULL<<36)|(1ULL<<45)|(1ULL<<54);
        check(flips_bb(b3, w3, 63) == w3, "6-disc main-diagonal span flips all 6");
    }

    // 5. Terminal vs forced-pass solver + MCTS uninitialized safety
    {
        check(wasm_mcts_get_max_legal() == 36, "othello max legal must be 36");
        int32_t* mr = (int32_t*)wasm_mcts_get_result(0);
        check(mr[0] == -1 && mr[17] == 0, "uninitialized MCTS get_result must be safe");

        // Wipeout terminal: 5 black discs, 0 white discs
        uint64_t b = 0x1FULL, w = 0ULL;
        int32_t* sr = (int32_t*)wasm_solve_endgame((uint32_t)b, 0, (uint32_t)w, 0, 0, 0, 10000);
        check(sr[0] == -2 && sr[2] == 0, "solver on terminal board must return best_move=-2, solved=0");

        // Forced pass: my has 0 moves, opp has 1 move (sq 2: C1 flips B1)
        uint64_t fm = (1ULL << 1), fo = (1ULL << 0);
        int32_t* pr = (int32_t*)wasm_solve_endgame((uint32_t)fm, 0, (uint32_t)fo, 0, 0, 0, 10000);
        check(pr[0] == -1 && pr[2] == 1, "solver on forced pass must return best_move=-1, solved=1");
    }

    // 6. Randomized 40-game exhaustive bijection fuzz: flips_bb(sq) != 0 <=> sq in legal_moves_bb <=> ref_oracle
    uint64_t rng = 0xCAFEBABE12345678ULL;
    for (int g = 0; g < 40; ++g) {
        uint64_t cur = (1ULL << 28) | (1ULL << 35);
        uint64_t oth = (1ULL << 27) | (1ULL << 36);
        for (int step = 0; step < 80; ++step) {
            check((cur & oth) == 0ULL, "bitboards must stay disjoint");
            uint64_t l_swar = legal_moves_bb(cur, oth);
            uint64_t l_ref  = ref_legal(cur, oth);
            check(l_swar == l_ref, "SWAR legal_moves_bb must match reference oracle");
            for (int sq = 0; sq < 64; ++sq) {
                uint64_t f_swar = flips_bb(cur, oth, sq);
                uint64_t f_ref  = ref_flips(cur, oth, sq);
                check(f_swar == f_ref, "SWAR flips_bb must match reference oracle on every square 0..63");
                check((f_swar != 0ULL) == (((l_swar >> sq) & 1ULL) != 0ULL), "flips_bb != 0 iff legal");
            }
            if (l_swar == 0ULL) {
                if (legal_moves_bb(oth, cur) == 0ULL) break;
                uint64_t t = cur; cur = oth; oth = t;
                continue;
            }
            int cnt = __builtin_popcountll(l_swar);
            rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
            int pick = (int)((rng >> 33) % (uint64_t)cnt);
            uint64_t rem = l_swar;
            int sq = 0;
            for (int k = 0; k <= pick; ++k) { sq = ctz64(rem); rem &= rem - 1; }
            uint64_t f = flips_bb(cur, oth, sq);
            uint64_t ncur = cur | (1ULL << sq) | f;
            uint64_t noth = oth & ~f;
            cur = noth; oth = ncur;
        }
    }

    // 7. wasm_othello_hash determinism: reset invariance, move/turn/ply/pass sensitivity, replay parity
    {
        uint64_t b0 = (1ULL << 28) | (1ULL << 35);
        uint64_t w0 = (1ULL << 27) | (1ULL << 36);
        const uint32_t* hp = (const uint32_t*)wasm_othello_hash((uint32_t)b0, (uint32_t)(b0 >> 32), (uint32_t)w0, (uint32_t)(w0 >> 32), 1u, 0u);
        uint64_t h0 = ((uint64_t)hp[1] << 32) | hp[0];
        hp = (const uint32_t*)wasm_othello_hash((uint32_t)b0, (uint32_t)(b0 >> 32), (uint32_t)w0, (uint32_t)(w0 >> 32), 2u, 1u);
        uint64_t h_pass = ((uint64_t)hp[1] << 32) | hp[0];
        check(h_pass != h0, "wasm_othello_hash must distinguish turn/ply on forced pass");

        const int mseq[4] = {19, 18, 26, 20};
        uint64_t hh[5];
        hh[0] = h0;
        uint64_t cb = b0, cw = w0;
        uint32_t cturn = 1u;
        for (int i = 0; i < 4; ++i) {
            uint64_t my_bb = (cturn == 1u) ? cb : cw;
            uint64_t op_bb = (cturn == 1u) ? cw : cb;
            uint64_t fl_m = flips_bb(my_bb, op_bb, mseq[i]);
            check(fl_m != 0ULL, "othello hash move legal");
            my_bb |= (1ULL << mseq[i]) | fl_m;
            op_bb &= ~fl_m;
            if (cturn == 1u) { cb = my_bb; cw = op_bb; } else { cw = my_bb; cb = op_bb; }
            cturn = 3u - cturn;
            hp = (const uint32_t*)wasm_othello_hash((uint32_t)cb, (uint32_t)(cb >> 32), (uint32_t)cw, (uint32_t)(cw >> 32), cturn, (uint32_t)(i + 1));
            hh[i + 1] = ((uint64_t)hp[1] << 32) | hp[0];
            check(hh[i + 1] != hh[i], "wasm_othello_hash must change on every move");
        }
        // Reset & replay parity
        cb = b0; cw = w0; cturn = 1u;
        hp = (const uint32_t*)wasm_othello_hash((uint32_t)cb, (uint32_t)(cb >> 32), (uint32_t)cw, (uint32_t)(cw >> 32), cturn, 0u);
        check((((uint64_t)hp[1] << 32) | hp[0]) == h0, "othello post-reset hash equals initial hash");
        for (int i = 0; i < 4; ++i) {
            uint64_t my_bb = (cturn == 1u) ? cb : cw;
            uint64_t op_bb = (cturn == 1u) ? cw : cb;
            uint64_t fl_m = flips_bb(my_bb, op_bb, mseq[i]);
            my_bb |= (1ULL << mseq[i]) | fl_m;
            op_bb &= ~fl_m;
            if (cturn == 1u) { cb = my_bb; cw = op_bb; } else { cw = my_bb; cb = op_bb; }
            cturn = 3u - cturn;
            hp = (const uint32_t*)wasm_othello_hash((uint32_t)cb, (uint32_t)(cb >> 32), (uint32_t)cw, (uint32_t)(cw >> 32), cturn, (uint32_t)(i + 1));
            check((((uint64_t)hp[1] << 32) | hp[0]) == hh[i + 1], "othello replay produces identical wasm_othello_hash");
        }
    }

    // 8. Read-only Spinor Mind peek & 0-ply priors + subtree reuse invariance
    {
        uint64_t b0 = (1ULL << 28) | (1ULL << 35);
        uint64_t w0 = (1ULL << 27) | (1ULL << 36);
        wasm_mcts_clear_cache();
        check(wasm_mcts_peek_root((uint32_t)b0, (uint32_t)(b0 >> 32), (uint32_t)w0, (uint32_t)(w0 >> 32), 0) == 0,
              "othello peek before search returns 0");

        // Stateless 0-ply eval must NOT mutate tree or ecache
        g_batch_val[0] = 0.18f;
        g_batch_mar[0] = 0.04f;
        for (int i = 0; i < 65; ++i) g_batch_logits[i] = (i == 19) ? 2.0f : 0.0f;
        uintptr_t p0 = wasm_mcts_eval_root_priors((uint32_t)b0, (uint32_t)(b0 >> 32), (uint32_t)w0, (uint32_t)(w0 >> 32));
        check(p0 != 0, "othello eval_root_priors returns non-null");
        const int32_t* r0 = (const int32_t*)p0;
        const float* rf0 = (const float*)p0;
        check(r0[0] == 19 && r0[17] == 4, "othello 0-ply priors picks D3 among 4 legal moves");
        check(rf0[15] > 0.17f && rf0[15] < 0.19f, "othello 0-ply root_q matches g_batch_val[0]");
        check(g_root_id == -1 && g_node_cnt == 0 && g_edge_cnt == 0 && g_total_sims == 0,
              "othello eval_root_priors must NOT mutate tree counters");
        int ec_nonempty = 0;
        for (int i = 0; i < CACHE_SIZE; ++i) if (g_ecache[i].my != 0ULL || g_ecache[i].opp != 0ULL) ec_nonempty++;
        check(ec_nonempty == 0, "othello eval_root_priors must NOT write to g_ecache");

        // Synthetic MCTS search -> depth-1 peek strictly read-only -> depth-1 reuse works
        wasm_mcts_reset_root((uint32_t)b0, (uint32_t)(b0 >> 32), (uint32_t)w0, (uint32_t)(w0 >> 32), 0);
        for (int iter = 0; iter < 10; ++iter) {
            int bn = wasm_mcts_select_batch_slot(0, 1, 10, 1.25f, 1.0f, 0.15f, 1.0f);
            if (bn <= 0) break;
            for (int b = 0; b < bn; ++b) {
                g_batch_val[b] = 0.10f;
                g_batch_mar[b] = 0.02f;
                for (int i = 0; i < 65; ++i) g_batch_logits[b * 65 + i] = (i == 19 || i == 18) ? 3.0f : 0.0f;
            }
            wasm_mcts_expand_backprop_slot(0, bn, 1.0f);
        }
        const int32_t* sr = (const int32_t*)wasm_mcts_get_result(0);
        int mv = sr[0];
        check(mv == 19, "othello synthetic MCTS chooses D3 (sq 19)");
        int saved_root = g_root_id, saved_nodes = g_node_cnt, saved_edges = g_edge_cnt, saved_sims = g_total_sims;
        uint32_t saved_gen = g_mcts_gen;

        uint64_t fl = flips_bb(b0, w0, mv);
        uint64_t c1_my = w0 & ~fl;
        uint64_t c1_opp = b0 | (1ULL << mv) | fl;
        uintptr_t p1 = wasm_mcts_peek_root((uint32_t)c1_my, (uint32_t)(c1_my >> 32), (uint32_t)c1_opp, (uint32_t)(c1_opp >> 32), 0);
        check(p1 != 0, "othello peek at depth-1 child succeeds");
        const int32_t* r1 = (const int32_t*)p1;
        check(r1[5] > 0 && r1[17] == 3, "othello depth-1 child has 3 legal moves and visits");
        check(g_root_id == saved_root && g_node_cnt == saved_nodes && g_edge_cnt == saved_edges &&
              g_total_sims == saved_sims && g_mcts_gen == saved_gen,
              "othello peek must NOT mutate MCTS state");
    }

    printf("PASS [othello]: SWAR bitboard soundness, occupied/OOB rejection, wrap-around, solver, 40-game bijection & read-only MCTS peek verified (MAX_BATCH=%d)\n", MAX_BATCH);
    return 0;
}
