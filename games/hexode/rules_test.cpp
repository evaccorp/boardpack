// =============================================================================
// BoardPack :: HexODE S7 11x11 Rules, 184-Template H-Search, df-pn & S7 CPU Test
// =============================================================================
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "game.cpp"

#define CHK(cond, msg) do { \
  if (!(cond)) { fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); return 1; } \
} while (0)

static bool IndepBfsWin(const hexm::HexBoard& b, uint8_t who) {
  bool vis[hexm::kHN] = {};
  int stk[hexm::kHN], top = 0;
  bool lr = (who == hexm::kWhite);
  for (int k = 0; k < hexm::kHS; ++k) {
    int sq = lr ? (k * hexm::kHS) : k;
    if (b.cell[sq] == who) { vis[sq] = true; stk[top++] = sq; }
  }
  while (top > 0) {
    int u = stk[--top];
    int r = u / hexm::kHS, c = u % hexm::kHS;
    if ((lr && c == hexm::kHS - 1) || (!lr && r == hexm::kHS - 1)) return true;
    for (int d = 0; d < 6; ++d) {
      int nr = r + hexm::kDR[d], nc = c + hexm::kDC[d];
      if (nr >= 0 && nr < hexm::kHS && nc >= 0 && nc < hexm::kHS) {
        int v = nr * hexm::kHS + nc;
        if (!vis[v] && b.cell[v] == who) { vis[v] = true; stk[top++] = v; }
      }
    }
  }
  return false;
}

int main() {
  // 1. 100 random playouts: Union-Find winner == independent BFS winner, no draws
  uint64_t rng = 0x517CC1B727220A95ULL;
  auto next_u32 = [&]() -> uint32_t {
    rng ^= rng >> 12; rng ^= rng << 25; rng ^= rng >> 27;
    return uint32_t((rng * 0x2545F4914F6CDD1DULL) >> 32);
  };
  for (int g = 0; g < 100; ++g) {
    hexm::HexBoard b;
    b.Reset();
    int perm[hexm::kHN];
    for (int i = 0; i < hexm::kHN; ++i) perm[i] = i;
    for (int i = hexm::kHN - 1; i > 0; --i) {
      int j = int(next_u32() % uint32_t(i + 1));
      int t = perm[i]; perm[i] = perm[j]; perm[j] = t;
    }
    for (int k = 0; k < hexm::kHN && b.winner == 0; ++k) {
      CHK(b.Play(perm[k]), "valid play");
      CHK(!b.Play(perm[k]), "occupied play must fail");
    }
    CHK(b.winner == hexm::kBlack || b.winner == hexm::kWhite, "Hex cannot draw");
    CHK(IndepBfsWin(b, b.winner), "winner connects in BFS");
    CHK(!IndepBfsWin(b, uint8_t(3 - b.winner)), "loser does not connect in BFS");
  }

  // 2. 1-ply immediate win detection & illegal move rejection
  {
    hexm::HexBoard b;
    b.Reset();
    for (int r = 0; r < 10; ++r) {
      CHK(b.Play(r * 11 + 5), "black column");
      CHK(b.Play(r * 11 + 0), "white decoy");
    }
    int w1 = b.FindWinningMove();
    CHK(w1 == 10 * 11 + 4, "exact 1-ply winning connection (lowest winning cell (10,4) adjacent to (9,5))");
    CHK(b.Play(w1), "play winning move");
    CHK(b.winner == hexm::kBlack, "black won");
    CHK(!b.Play(1), "play after terminal rejected");
  }

  // 3. 2-bridge VC + 184-template H-Search winning VC proof
  {
    hexm::HexBoard b;
    b.Reset();
    // Black stones on r=1,3,5,7,9 at c=5 (connected by 2-bridges + Row-2 edge templates!)
    int b_sqs[] = {1*11+5, 3*11+4, 5*11+3, 7*11+2, 9*11+1};
    int w_sqs[] = {0*11+0, 0*11+1, 0*11+2, 0*11+10, 10*11+10};
    for (int k = 0; k < 5; ++k) {
      CHK(b.Play(b_sqs[k]), "b bridge");
      CHK(b.Play(w_sqs[k]), "w decoy");
    }
    // Now Black already has a full VC from Top to Bottom via Row-2 templates + 2-bridges!
    hexm::HSearchResult hr;
    hexm::HSearchConfig hcfg;
    hcfg.max_carrier = 22;
    hcfg.max_ops = 32000;
    hexm::AnalyzeHSearch(b, hr, hcfg);
    CHK(hr.status == hexm::kHsMeWin && hr.win_move >= 0 && b.Legal(hr.win_move),
        "184-template H-Search proves Black 2-bridge+edge VC win");
  }

  // 4. MoveCache Negamax df-pn exact solver proof on a 4-ply forced Hex position
  {
    hexm::HexBoard b;
    b.Reset();
    for (int r = 1; r < 9; ++r) {
      CHK(b.Play(r * 11 + 5), "b spine");
      CHK(b.Play(r * 11 + 0), "w flank");
    }
    // Black has r=1..8 at c=5 (touches Top via Row-2 template at (1,5), needs Bottom r=9,10)
    static hexm::DfpnSolverWasm dfpn;
    dfpn.ClearTT();
    hexm::DfpnResult dr = dfpn.Solve(b, 8000);
    CHK(dr.outcome == hexm::kDfpnWin && dr.win_move >= 0 && b.Legal(dr.win_move),
        "MoveCache df-pn proves Black win cleanly");
  }

  // 5. wasm_game_hash determinism: reset invariance, Pie Swap sensitivity & replay parity
  {
    wasm_game_reset();
    const uint32_t* hp = reinterpret_cast<const uint32_t*>(wasm_game_hash());
    uint64_t h0 = (uint64_t(hp[1]) << 32) | hp[0];
    CHK(wasm_game_play(15) == 1, "hexode hash move 1");
    hp = reinterpret_cast<const uint32_t*>(wasm_game_hash());
    uint64_t h1 = (uint64_t(hp[1]) << 32) | hp[0];
    CHK(h1 != h0, "hexode hash changes on ply 1");
    CHK(wasm_game_swap() == 1, "hexode hash swap");
    hp = reinterpret_cast<const uint32_t*>(wasm_game_hash());
    uint64_t h2 = (uint64_t(hp[1]) << 32) | hp[0];
    CHK(h2 != h1 && h2 != h0, "hexode hash changes on Pie Swap");
    CHK(wasm_game_play(60) == 1, "hexode hash move 3");
    hp = reinterpret_cast<const uint32_t*>(wasm_game_hash());
    uint64_t h3 = (uint64_t(hp[1]) << 32) | hp[0];
    CHK(h3 != h2, "hexode hash changes on ply 3");

    wasm_game_reset();
    hp = reinterpret_cast<const uint32_t*>(wasm_game_hash());
    CHK(((uint64_t(hp[1]) << 32) | hp[0]) == h0, "hexode post-reset hash equals initial hash");
    CHK(wasm_game_play(15) == 1, "hexode replay 1");
    hp = reinterpret_cast<const uint32_t*>(wasm_game_hash());
    CHK(((uint64_t(hp[1]) << 32) | hp[0]) == h1, "hexode replay ply 1 hash parity");
    CHK(wasm_game_swap() == 1, "hexode replay swap");
    hp = reinterpret_cast<const uint32_t*>(wasm_game_hash());
    CHK(((uint64_t(hp[1]) << 32) | hp[0]) == h2, "hexode replay swap hash parity");
    CHK(wasm_game_play(60) == 1, "hexode replay 3");
    hp = reinterpret_cast<const uint32_t*>(wasm_game_hash());
    CHK(((uint64_t(hp[1]) << 32) | hp[0]) == h3, "hexode replay ply 3 hash parity");
  }

  // 6. Read-only Spinor Mind peek & 0-ply priors invariance (zero mutation to tree, TT, or warm ring)
  {
    wasm_game_reset();
    wasm_mcts_clear_cache();
    CHK(wasm_game_play(60) == 1, "hexode setup ply 1");
    CHK(wasm_game_peek_mcts(0) == 0, "hexode peek before search returns 0");

    // 0-ply read-only eval must not touch tree, TT, or warm ring
    g_batch_vals[0][0] = 0.30f;
    g_batch_mars[0][0] = 0.10f;
    for (int i = 0; i <= kN; ++i) g_batch_logits[0][i] = (i == 48) ? 2.5f : 0.0f;
    uintptr_t p0 = wasm_game_eval_root_priors();
    CHK(p0 != 0, "hexode eval_root_priors returns non-null");
    const int32_t* r0 = reinterpret_cast<const int32_t*>(p0);
    const float* rf0 = reinterpret_cast<const float*>(p0);
    CHK(r0[17] == 120, "hexode 0-ply priors has 120 legal moves");
    CHK(rf0[15] > 0.29f && rf0[15] < 0.31f, "hexode 0-ply root_q matches g_batch_vals");
    CHK(g_root_id == -1 && g_node_cnt == 0 && g_edge_cnt == 0 && g_slot_owner[0] == -1,
        "hexode eval_root_priors must NOT mutate tree or warm ring");

    // Run synthetic MCTS search on ply 1 and verify depth-1 peek is strictly read-only
    wasm_game_reset_mcts(0);
    for (int iter = 0; iter < 8; ++iter) {
      int bn = wasm_mcts_select_batch_slot(0, 1, 8, 0.8f, 1.0f, 0.4f, 1.0f);
      if (bn <= 0) break;
      for (int b = 0; b < bn; ++b) {
        g_batch_vals[0][b] = 0.20f;
        g_batch_mars[0][b] = 0.05f;
        for (int i = 0; i <= kN; ++i) g_batch_logits[0][b * (kN + 1) + i] = (i == 50) ? 3.5f : 0.0f;
      }
      wasm_mcts_expand_backprop_slot(0, bn, 1.0f);
    }
    const int32_t* sr = reinterpret_cast<const int32_t*>(wasm_mcts_get_result(0));
    int best_mv = sr[0];
    CHK(best_mv >= 0 && best_mv < kN && best_mv != 60, "hexode MCTS chose legal move");
    int saved_root = g_root_id, saved_nodes = g_node_cnt, saved_edges = g_edge_cnt, saved_sims = g_total_sims;
    uint32_t saved_gen = g_mcts_gen;

    CHK(wasm_game_play(best_mv) == 1, "hexode commit AI move");
    uintptr_t p1 = wasm_game_peek_mcts(0);
    CHK(p1 != 0, "hexode peek depth-1 child succeeds");
    const int32_t* r1 = reinterpret_cast<const int32_t*>(p1);
    CHK(r1[5] > 0 && r1[17] == 119, "hexode depth-1 peek returns expanded child stats");
    CHK(g_root_id == saved_root && g_node_cnt == saved_nodes && g_edge_cnt == saved_edges &&
        g_total_sims == saved_sims && g_mcts_gen == saved_gen,
        "hexode peek must NOT mutate MCTS state");
  }

  printf("PASS: hexode_rules_test (100 random playouts, 1-ply, 184-T H-Search, MoveCache df-pn, wasm_game_hash, read-only MCTS peek)\n");
  return 0;
}
