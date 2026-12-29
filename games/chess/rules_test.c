#include <stdio.h>
#include <stdlib.h>
#define TEST_PERFT
#include "game.c"

static void check(int cond, const char* msg) {
    if (!cond) { fprintf(stderr, "FAIL [chess]: %s\n", msg); exit(1); }
}

static void ch_set_fen(GameState* p, const char* fen) {
    chess_init_tables();
    bp_zero(p, sizeof(*p));
    for (int i = 0; i < 64; ++i) p->mailbox[i] = PT_NONE;
    int r = 7, f = 0;
    const char* s = fen;
    while (*s && *s != ' ') {
        if (*s == '/') { --r; f = 0; }
        else if (*s >= '1' && *s <= '8') { f += (*s - '0'); }
        else {
            int col = (*s >= 'A' && *s <= 'Z') ? C_WHITE : C_BLACK;
            char lc = (*s >= 'A' && *s <= 'Z') ? (char)(*s + 32) : *s;
            int pt = (lc=='p')?PT_PAWN:(lc=='n')?PT_KNIGHT:(lc=='b')?PT_BISHOP:(lc=='r')?PT_ROOK:(lc=='q')?PT_QUEEN:PT_KING;
            ch_put(p, col, pt, r * 8 + f);
            ++f;
        }
        ++s;
    }
    if (*s == ' ') ++s;
    p->stm = (*s == 'b') ? C_BLACK : C_WHITE;
    while (*s && *s != ' ') ++s;
    if (*s == ' ') ++s;
    p->castling = 0;
    while (*s && *s != ' ') {
        if (*s == 'K') p->castling |= CR_WK;
        else if (*s == 'Q') p->castling |= CR_WQ;
        else if (*s == 'k') p->castling |= CR_BK;
        else if (*s == 'q') p->castling |= CR_BQ;
        ++s;
    }
    if (*s == ' ') ++s;
    p->ep_sq = -1;
    if (*s && *s != '-') {
        int ef = s[0] - 'a', er = s[1] - '1';
        p->ep_sq = (int8_t)(er * 8 + ef);
    }
    while (*s && *s != ' ') ++s;
    if (*s == ' ') ++s;
    int hm = 0;
    while (*s >= '0' && *s <= '9') { hm = hm * 10 + (*s - '0'); ++s; }
    p->halfmove = (uint8_t)hm;
    if (p->ep_sq >= 0 && !ch_has_legal_ep(p)) p->ep_sq = -1;
    p->hash ^= g_zc[p->castling];
    if (p->stm == C_BLACK) p->hash ^= g_zside;
    if (p->ep_sq >= 0) p->hash ^= g_zep[p->ep_sq & 7];
    p->rep_ring[0] = p->hash;
    p->rep_len = 1;
}

static uint32_t find_move(const GameState* p, int fr, int to, uint32_t promo_fl) {
    uint32_t mvs[GAME_MAX_LEGAL];
    int nm = ch_gen_legal(p, mvs);
    for (int i = 0; i < nm; ++i) {
        if (MV_FROM(mvs[i]) == fr && MV_TO(mvs[i]) == to) {
            if (!MV_IS_PROMO(mvs[i]) || (MV_FL(mvs[i]) & 3u) == (promo_fl & 3u)) return mvs[i];
        }
    }
    return 0;
}

int main(void) {
    // 1. MCTS safety before reset & stride export
    check(wasm_mcts_get_max_legal() == GAME_MAX_LEGAL, "chess max legal export");
    {
        int32_t* mr = (int32_t*)wasm_mcts_get_result(0);
        check(mr[0] == -1 && mr[17] == 0, "uninitialized MCTS get_result safe");
    }

    // 2. Classic Perft suites (startpos, Kiwipete, Pos 3 horizontal EP pin, Pos 4 promotions/castling)
    wasm_game_reset();
    check(ch_perft(&g_live, 1) == 20ULL, "startpos perft(1) == 20");
    check(ch_perft(&g_live, 2) == 400ULL, "startpos perft(2) == 400");
    check(ch_perft(&g_live, 3) == 8902ULL, "startpos perft(3) == 8902");

    GameState pos;
    ch_set_fen(&pos, "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1");
    check(ch_perft(&pos, 1) == 48ULL, "Kiwipete perft(1) == 48");
    check(ch_perft(&pos, 2) == 2039ULL, "Kiwipete perft(2) == 2039");
    check(ch_perft(&pos, 3) == 97862ULL, "Kiwipete perft(3) == 97862");

    ch_set_fen(&pos, "8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1");
    check(ch_perft(&pos, 1) == 14ULL, "Pos3 (horiz EP pin) perft(1) == 14");
    check(ch_perft(&pos, 2) == 191ULL, "Pos3 (horiz EP pin) perft(2) == 191");
    check(ch_perft(&pos, 3) == 2812ULL, "Pos3 (horiz EP pin) perft(3) == 2812");
    check(ch_perft(&pos, 4) == 43238ULL, "Pos3 (horiz EP pin) perft(4) == 43238");

    ch_set_fen(&pos, "r3k2r/Pppp1ppp/1b3nbN/nP6/BBP1P3/q4N2/Pp1P2PP/R2Q1RK1 w kq - 0 1");
    check(ch_perft(&pos, 1) == 6ULL, "Pos4 (promos/checks) perft(1) == 6");
    check(ch_perft(&pos, 2) == 264ULL, "Pos4 (promos/checks) perft(2) == 264");
    check(ch_perft(&pos, 3) == 9467ULL, "Pos4 (promos/checks) perft(3) == 9467");

    // 3. Regression: 3-fold repetition immediately rejects further moves & solver!
    wasm_game_reset();
    int seq[][2] = {{6,21},{62,45},{21,6},{45,62},{6,21},{62,45},{21,6},{45,62}};
    for (int i = 0; i < 8; ++i) {
        uint32_t mv = find_move(&g_live, seq[i][0], seq[i][1], 0);
        check(mv != 0 && wasm_game_play(mv) == 1, "3-fold setup move");
    }
    int32_t* st = (int32_t*)wasm_game_get_state();
    check(st[6] == 3 && st[7] == 0, "3-fold repetition must be terminal draw with 0 legal moves");
    check(wasm_game_play(MV_MAKE(12, 28, MF_DOUBLE_PUSH)) == 0, "post-3fold draw move MUST be rejected");
    check(wasm_game_try_solver(2) == 0, "post-3fold solver must return 0");

    // 4. Regression: FIDE Art. 9.2.2(a) pseudo-EP hash after 1. e4 (no legal e.p.)
    wasm_game_reset();
    int ep_seq[][2] = {{12,28},{62,45},{6,21},{45,62},{21,6},{62,45},{6,21},{45,62},{21,6}};
    for (int i = 0; i < 9; ++i) {
        uint32_t mv = find_move(&g_live, ep_seq[i][0], ep_seq[i][1], 0);
        check(mv != 0 && wasm_game_play(mv) == 1, "pseudo-EP repetition move");
    }
    st = (int32_t*)wasm_game_get_state();
    check(st[6] == 3, "1.e4 + 2 knight round-trips must trigger 3-fold draw (no phantom EP hash)");

    // 5. Regression: 8-ply cycle (16-ply span) 3-fold repetition (tests rep_ring > 16)
    ch_set_fen(&g_live, "k7/7p/8/8/8/8/7P/K7 w - - 0 1"); g_live_inited = 1;
    // White: Ka1(0)->b1(1)->b2(9)->a2(8)->a1(0); Black: Ka8(56)->b8(57)->b7(49)->a7(48)->a8(56)
    int cyc[][2] = {{0,1},{56,57},{1,9},{57,49},{9,8},{49,48},{8,0},{48,56}};
    for (int rep = 0; rep < 2; ++rep) {
        for (int i = 0; i < 8; ++i) {
            uint32_t mv = find_move(&g_live, cyc[i][0], cyc[i][1], 0);
            check(mv != 0 && wasm_game_play(mv) == 1, "16-ply cycle move");
        }
    }
    st = (int32_t*)wasm_game_get_state();
    check(st[6] == 3, "16-ply span 3-fold repetition must trigger draw");

    // 6. Regression: Insufficient material (K vs K and K+2B same color vs K) & post-draw rejection
    ch_set_fen(&g_live, "4k3/8/8/8/8/8/8/4K3 w - - 0 1"); g_live_inited = 1;
    st = (int32_t*)wasm_game_get_state();
    check(st[6] == 3 && wasm_game_play(MV_MAKE(4, 12, MF_QUIET)) == 0, "K vs K rejects moves");
    ch_set_fen(&g_live, "4k3/8/8/8/8/8/2B1B3/4K3 w - - 0 1"); g_live_inited = 1; // c2 (dark) + e2 (dark)
    check(ch_is_insuff(&g_live) == 1, "K+2B same square color vs K must be insufficient material");

    // 7. Regression: Checkmate on halfmove == 100 beats 50-move draw in BOTH get_state and game_is_terminal!
    ch_set_fen(&g_live, "7k/5Q2/6K1/8/8/8/8/8 w - - 99 60"); g_live_inited = 1;
    uint32_t mate_mv = find_move(&g_live, 53, 54, 0); // Qf7-g7#
    check(mate_mv != 0 && wasm_game_play(mate_mv) == 1, "Qf7-g7# on halfmove 99->100");
    float tv = 0.0f;
    check(game_is_terminal(&g_live, &tv) == 1 && tv == -1.0f, "mate on halfmove 100 must score win (-1 for mated stm), not draw");
    st = (int32_t*)wasm_game_get_state();
    check(st[6] == 1, "mate on halfmove 100 must report White Wins (status=1)");

    // 8. Regression: ch_find_mate2 must NOT return a move 1 that triggers 50-move draw!
    ch_set_fen(&g_live, "7k/8/5KQ1/8/8/8/8/8 w - - 99 60"); g_live_inited = 1;
    uint32_t smv = wasm_game_try_solver(2);
    if (smv != 0) {
        GameState after = g_live;
        ch_make_move_raw(&after, smv);
        uint32_t r2[GAME_MAX_LEGAL];
        check(ch_gen_legal(&after, r2) == 0 && ch_in_check(&after, after.stm),
              "solver at halfmove 99 may only return immediate mate-in-1, never a draw-triggering mate-in-2");
    }

    uint8_t planes[18 * 64];
    wasm_game_reset();
    game_encode_planes(&g_live, planes);
    int pawns = 0;
    for (int sq = 0; sq < 64; ++sq) pawns += planes[sq];
    check(pawns == 8, "initial white pawn plane must have 8 pawns");

    // 9. wasm_game_hash determinism: reset invariance, move/ply/halfmove sensitivity, replay parity
    {
        wasm_game_reset();
        const uint32_t* hp = (const uint32_t*)wasm_game_hash();
        uint64_t h0 = ((uint64_t)hp[1] << 32) | hp[0];
        uint64_t hist_h[5];
        uint32_t hist_mv[4];
        hist_h[0] = h0;
        int hseq[4][2] = {{6, 21}, {62, 45}, {21, 6}, {45, 62}};
        for (int i = 0; i < 4; ++i) {
            hist_mv[i] = find_move(&g_live, hseq[i][0], hseq[i][1], 0);
            check(hist_mv[i] != 0 && wasm_game_play(hist_mv[i]) == 1, "hash test move");
            hp = (const uint32_t*)wasm_game_hash();
            hist_h[i + 1] = ((uint64_t)hp[1] << 32) | hp[0];
            check(hist_h[i + 1] != hist_h[i], "wasm_game_hash must change on every move");
        }
        check(hist_h[4] != hist_h[0], "repeated board at ply 4 (halfmove=4, rep=2) must differ in wasm_game_hash");
        wasm_game_reset();
        hp = (const uint32_t*)wasm_game_hash();
        check((((uint64_t)hp[1] << 32) | hp[0]) == h0, "post-reset wasm_game_hash must equal initial hash");
        for (int i = 0; i < 4; ++i) {
            check(wasm_game_play(hist_mv[i]) == 1, "replay move");
            hp = (const uint32_t*)wasm_game_hash();
            check((((uint64_t)hp[1] << 32) | hp[0]) == hist_h[i + 1], "replay must produce bit-identical wasm_game_hash");
        }
    }

    printf("PASS [chess]: FIDE perft (startpos/Kiwipete/Pos3/Pos4), draws, 16-ply rep, EP hash & mate-vs-50move verified (BP_MAX_B=%d)\n", BP_MAX_B);
    return 0;
}
