#include "engine/net/bridge_rules/bridge_rules.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

using bp::bridge::CreateGameRules;
using bp::bridge::GameMeta;
using bp::bridge::GameRulesEngine;
using bp::bridge::GameStatus;
using bp::bridge::LookupGameMeta;

#define BP_CHECK(cond)                                                        \
  do {                                                                        \
    if (!(cond)) {                                                            \
      std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
      std::exit(1);                                                           \
    }                                                                         \
  } while (0)

bool IsHex16Lower(const std::string& s) {
  if (s.size() != 16) return false;
  for (char ch : s) {
    if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'))) return false;
  }
  return true;
}

void AssertLegalMovesBijection(const GameRulesEngine& eng,
                               const std::vector<int32_t>& extra_probes = {}) {
  const auto legal = eng.LegalMoves();
  std::unordered_set<int32_t> leg_set(legal.begin(), legal.end());
  BP_CHECK(leg_set.size() == legal.size());
  for (int32_t mv : legal) {
    BP_CHECK(eng.IsLegalMove(mv));
  }
  for (int32_t probe :
       {-999, -3, -2, -1, 0, 64, 81, 121, 169, 361, 65536, 999999}) {
    const bool expected = leg_set.count(probe) > 0;
    BP_CHECK(eng.IsLegalMove(probe) == expected);
  }
  for (int32_t probe : extra_probes) {
    const bool expected = leg_set.count(probe) > 0;
    BP_CHECK(eng.IsLegalMove(probe) == expected);
  }
}

void TestMetadataAndFactory() {
  const std::vector<GameMeta> expected = {
      {"othello", 8, 8, false, false},   {"chess", 8, 8, true, false},
      {"go9", 9, 9, false, true},        {"go13", 13, 13, false, true},
      {"go19", 19, 19, false, true},     {"hex9", 9, 9, false, false},
      {"hex11", 11, 11, false, false},   {"connect4", 6, 7, false, false},
      {"tak", 5, 5, true, false},        {"santorini", 5, 5, true, false},
  };

  BP_CHECK(!LookupGameMeta("unknown").has_value());
  BP_CHECK(!LookupGameMeta("").has_value());
  BP_CHECK(CreateGameRules("unknown") == nullptr);

  for (const auto& exp : expected) {
    auto meta = LookupGameMeta(exp.game_id);
    BP_CHECK(meta.has_value());
    BP_CHECK(meta->game_id == exp.game_id);
    BP_CHECK(meta->rows == exp.rows);
    BP_CHECK(meta->cols == exp.cols);
    BP_CHECK(meta->unsigned_moves == exp.unsigned_moves);
    BP_CHECK(meta->has_go_rules == exp.has_go_rules);

    auto eng = CreateGameRules(exp.game_id);
    BP_CHECK(eng != nullptr);
    BP_CHECK(eng->meta().game_id == exp.game_id);
    BP_CHECK(eng->meta().rows == exp.rows);
    BP_CHECK(eng->meta().cols == exp.cols);
    BP_CHECK(eng->meta().unsigned_moves == exp.unsigned_moves);
    BP_CHECK(eng->meta().has_go_rules == exp.has_go_rules);
    BP_CHECK(eng->go_rules() == (exp.has_go_rules ? "chinese" : ""));

    const GameStatus st = eng->Status();
    BP_CHECK(!st.terminal);
    BP_CHECK(st.winner == 0);
    BP_CHECK(st.turn == 1);
    BP_CHECK(st.ply == 0);
    BP_CHECK(!st.auto_pass);
    BP_CHECK(IsHex16Lower(st.state_hash_hex));
    BP_CHECK(eng->History().empty());
    AssertLegalMovesBijection(*eng);

    const auto ws = eng->ExportWorkerState();
    BP_CHECK(ws.is_object());
    BP_CHECK(ws["turn"] == 1);
    BP_CHECK(ws["terminal"] == false);
    BP_CHECK(ws["winner"] == 0);
  }
  std::printf("  [PASS] Metadata & factory initialization across all 10 games\n");
}

void TestOthelloAutoPassAndTerminal() {
  auto eng = CreateGameRules("othello");
  const std::string h0 = eng->Status().state_hash_hex;
  const auto leg0 = eng->LegalMoves();
  // Opening moves for Black: D3(19), C4(26), F5(37), E6(44)
  BP_CHECK((leg0 == std::vector<int32_t>{19, 26, 37, 44}));
  BP_CHECK(!eng->IsLegalMove(-1));
  BP_CHECK(!eng->ApplyMove(-1));

  // Classic 9-ply fastest Othello wipeout where White is left with 0 discs:
  // F5(37), D6(43), C5(34), F4(29), E3(20), F6(45), G5(38), E6(44), E7(52) -> 13-0 Black wipeout!
  const std::vector<int32_t> wipeout = {37, 43, 34, 29, 20, 45, 38, 44, 52};
  std::vector<std::string> hashes = {h0};
  for (size_t i = 0; i < wipeout.size(); ++i) {
    std::string note;
    BP_CHECK(eng->ApplyMove(wipeout[i], &note));
    BP_CHECK(!note.empty());
    hashes.push_back(eng->Status().state_hash_hex);
    BP_CHECK(IsHex16Lower(hashes.back()));
    BP_CHECK(hashes.back() != hashes[hashes.size() - 2]);
  }
  const auto st_end = eng->Status();
  BP_CHECK(st_end.terminal);
  BP_CHECK(st_end.winner == 1);
  BP_CHECK(st_end.ply == 9);
  BP_CHECK(!st_end.auto_pass);
  BP_CHECK(eng->LegalMoves().empty());
  BP_CHECK(!eng->ApplyMove(-1));

  // Replay parity & atomic failure rollback
  auto eng2 = CreateGameRules("othello");
  BP_CHECK(eng2->ReplayHistory(wipeout));
  BP_CHECK(eng2->Status().state_hash_hex == st_end.state_hash_hex);
  BP_CHECK(!eng2->ReplayHistory({19, 999}));
  BP_CHECK(eng2->Status().state_hash_hex == st_end.state_hash_hex);

  // Play randomized games until encountering a real mid-game forced pass (-1)
  uint64_t rng = 0xCAFEBABE12345678ULL;
  bool saw_auto_pass = false;
  for (int g = 0; g < 120 && !saw_auto_pass; ++g) {
    eng->Reset();
    BP_CHECK(eng->Status().state_hash_hex == h0);
    for (int step = 0; step < 80; ++step) {
      const auto st = eng->Status();
      if (st.terminal) break;
      const auto leg = eng->LegalMoves();
      BP_CHECK(!leg.empty());
      if (st.auto_pass) {
        BP_CHECK(leg.size() == 1 && leg[0] == -1);
        BP_CHECK(eng->IsLegalMove(-1));
        const int prev_turn = st.turn;
        const int prev_ply = st.ply;
        const std::string pre_hash = st.state_hash_hex;
        std::string note;
        BP_CHECK(eng->ApplyMove(-1, &note));
        BP_CHECK(note == "PASS");
        const auto post = eng->Status();
        BP_CHECK(post.turn == 3 - prev_turn);
        BP_CHECK(post.ply == prev_ply + 1);
        BP_CHECK(post.state_hash_hex != pre_hash);
        saw_auto_pass = true;
        break;
      }
      rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
      const size_t idx =
          static_cast<size_t>((rng >> 33) % static_cast<uint64_t>(leg.size()));
      BP_CHECK(eng->ApplyMove(leg[idx]));
    }
  }
  BP_CHECK(saw_auto_pass);
  std::printf("  [PASS] Othello rules, 9-ply wipeout, forced -1 autoPass & hash parity\n");
}

void TestChessFlagsFoolsMateAndRepetition() {
  auto eng = CreateGameRules("chess");
  const auto leg0 = eng->LegalMoves();
  BP_CHECK(leg0.size() == 20);

  auto make_mv = [](int fr, int to, int fl) -> int32_t {
    return static_cast<int32_t>((fr & 63) | ((to & 63) << 6) | ((fl & 15) << 12));
  };

  // e2e4 (12 -> 28): MUST require fl=1 (double pawn push), fl=0 quiet MUST be rejected!
  BP_CHECK(!eng->IsLegalMove(make_mv(12, 28, 0)));
  BP_CHECK(!eng->ApplyMove(make_mv(12, 28, 0)));
  BP_CHECK(eng->IsLegalMove(make_mv(12, 28, 1)));

  // Fool's Mate: 1. f3 (13->21, fl=0) e5 (52->36, fl=1) 2. g4 (14->30, fl=1) Qh4# (59->31, fl=0)
  BP_CHECK(eng->ApplyMove(make_mv(13, 21, 0)));
  BP_CHECK(eng->ApplyMove(make_mv(52, 36, 1)));
  BP_CHECK(eng->ApplyMove(make_mv(14, 30, 1)));
  BP_CHECK(eng->ApplyMove(make_mv(59, 31, 0)));
  const auto mate_st = eng->Status();
  BP_CHECK(mate_st.terminal);
  BP_CHECK(mate_st.winner == 2);
  BP_CHECK(mate_st.ply == 4);
  BP_CHECK(eng->LegalMoves().empty());
  BP_CHECK(eng->ExportWorkerState()["inChk"] == true);

  // FIDE Art. 9.2.2(a) 1. e4 + 2 knight round-trips -> 3-fold repetition draw!
  eng->Reset();
  const std::vector<int32_t> rep_moves = {
      make_mv(12, 28, 1),  // e2e4 (pseudo-EP square e3 has no legal black capture)
      make_mv(62, 45, 0),  // g8f6
      make_mv(6, 21, 0),   // g1f3
      make_mv(45, 62, 0),  // f6g8
      make_mv(21, 6, 0),   // f3g1
      make_mv(62, 45, 0),  // g8f6
      make_mv(6, 21, 0),   // g1f3
      make_mv(45, 62, 0),  // f6g8
      make_mv(21, 6, 0),   // f3g1 -> 3rd occurrence of position after 1. e4!
  };
  for (int32_t m : rep_moves) BP_CHECK(eng->ApplyMove(m));
  const auto rep_st = eng->Status();
  BP_CHECK(rep_st.terminal);
  BP_CHECK(rep_st.winner == 0);
  BP_CHECK(eng->LegalMoves().empty());
  BP_CHECK(!eng->ApplyMove(make_mv(52, 36, 1)));

  // En-passant flag (MF_EP_CAPTURE == 5) & FIDE legal-EP epSq gating
  eng->Reset();
  BP_CHECK(eng->ApplyMove(make_mv(12, 28, 1)));  // e2e4 (no legal EP -> epSq == -1)
  BP_CHECK(eng->ExportWorkerState()["epSq"] == -1);
  BP_CHECK(eng->ApplyMove(make_mv(48, 40, 0)));  // a7a6
  BP_CHECK(eng->ApplyMove(make_mv(28, 36, 0)));  // e4e5
  BP_CHECK(eng->ApplyMove(make_mv(51, 35, 1)));  // d7d5 (legal EP on d6=43 -> epSq == 43)
  BP_CHECK(eng->ExportWorkerState()["epSq"] == 43);
  BP_CHECK(!eng->IsLegalMove(make_mv(36, 43, 4)));
  BP_CHECK(eng->IsLegalMove(make_mv(36, 43, 5)));
  BP_CHECK(eng->ApplyMove(make_mv(36, 43, 5)));  // exd6 e.p.
  BP_CHECK(eng->ExportWorkerState()["mailbox"][35] == 6);
  BP_CHECK(eng->ExportWorkerState()["mailbox"][43] == 0);

  // Kingside castling flag (MF_OO == 2)
  eng->Reset();
  BP_CHECK(eng->ApplyMove(make_mv(12, 28, 1)));  // e2e4
  BP_CHECK(eng->ApplyMove(make_mv(52, 36, 1)));  // e7e5
  BP_CHECK(eng->ApplyMove(make_mv(6, 21, 0)));   // Nf3
  BP_CHECK(eng->ApplyMove(make_mv(57, 42, 0)));  // Nc6
  BP_CHECK(eng->ApplyMove(make_mv(5, 26, 0)));   // Bc4
  BP_CHECK(eng->ApplyMove(make_mv(62, 45, 0)));  // Nf6
  std::string oo_note;
  BP_CHECK(!eng->IsLegalMove(make_mv(4, 6, 0)));
  BP_CHECK(eng->ApplyMove(make_mv(4, 6, 2), &oo_note));  // O-O
  BP_CHECK(oo_note == "O-O");
  BP_CHECK(eng->ExportWorkerState()["mailbox"][6] == 5);
  BP_CHECK(eng->ExportWorkerState()["mailbox"][5] == 3);
  std::printf("  [PASS] Chess exact uint16 flags, EP, O-O, Fool's Mate & FIDE 9.2.2(a) 3-fold repetition\n");
}

void TestGoAllSizesRulesetsKoAndPass() {
  for (const auto& [gid, n] :
       std::vector<std::pair<std::string, int>>{{"go9", 9}, {"go13", 13}, {"go19", 19}}) {
    const int pts = n * n;
    auto cn = CreateGameRules(gid, "chinese");
    auto jp = CreateGameRules(gid, "japanese");
    BP_CHECK(cn->go_rules() == "chinese");
    BP_CHECK(jp->go_rules() == "japanese");
    BP_CHECK(cn->Status().state_hash_hex != jp->Status().state_hash_hex);
    BP_CHECK(static_cast<int>(cn->LegalMoves().size()) == pts + 1);
    BP_CHECK(cn->LegalMoves().back() == pts);
    BP_CHECK(cn->FormatMove(pts) == "PASS");
    BP_CHECK(cn->FormatMove(0) == "A" + std::to_string(n));
    // Column index 8 skips 'I' -> 'J'!
    BP_CHECK(cn->FormatMove(8) == "J" + std::to_string(n));

    // Empty reset("") preserves active japanese rules!
    const std::string jp_h0 = jp->Status().state_hash_hex;
    BP_CHECK(jp->ApplyMove(0));
    jp->Reset();
    BP_CHECK(jp->go_rules() == "japanese");
    BP_CHECK(jp->Status().state_hash_hex == jp_h0);

    // Chinese 7.5 vs Japanese 6.5 scoring + double pass terminal
    BP_CHECK(cn->ApplyMove(pts));
    BP_CHECK(!cn->Status().terminal);
    BP_CHECK(cn->ExportWorkerState()["passes"] == 1);
    BP_CHECK(cn->ApplyMove(pts));
    BP_CHECK(cn->Status().terminal);
    BP_CHECK(cn->Status().winner == 2);  // White wins by Komi on empty board
    BP_CHECK(cn->Status().score_text == "W +7.5");
    BP_CHECK(cn->LegalMoves().empty());

    BP_CHECK(jp->ApplyMove(pts));
    BP_CHECK(jp->ApplyMove(pts));
    BP_CHECK(jp->Status().terminal);
    BP_CHECK(jp->Status().winner == 2);
    BP_CHECK(jp->Status().score_text == "W +6.5");
  }

  // Simple Ko & corner suicide check on go9
  auto g9 = CreateGameRules("go9", "chinese");
  // Corner suicide at (0,0)=0 when W occupies (0,1)=1 and (1,0)=9
  BP_CHECK(g9->ApplyMove(40));
  BP_CHECK(g9->ApplyMove(1));
  BP_CHECK(g9->ApplyMove(41));
  BP_CHECK(g9->ApplyMove(9));
  BP_CHECK(!g9->IsLegalMove(0));
  BP_CHECK(!g9->ApplyMove(0));

  // Simple Ko setup from games/go9/rules_test.c
  g9->Reset();
  const int b_ko[3] = {11, 19, 29};
  const int w_ko[4] = {12, 22, 30, 20};
  for (int i = 0; i < 3; ++i) {
    BP_CHECK(g9->ApplyMove(b_ko[i]));
    BP_CHECK(g9->ApplyMove(w_ko[i]));
  }
  BP_CHECK(g9->ApplyMove(80));
  BP_CHECK(g9->ApplyMove(w_ko[3]));
  BP_CHECK(g9->ApplyMove(21));  // Black captures 20 creating Ko at 20
  BP_CHECK(!g9->IsLegalMove(20));
  BP_CHECK(!g9->ApplyMove(20));
  BP_CHECK(g9->ApplyMove(81));  // White passes -> clears Ko
  BP_CHECK(g9->IsLegalMove(20));
  std::printf("  [PASS] Go 9x9/13x13/19x19 Chinese 7.5 vs Japanese 6.5, Ko, suicide & pass\n");
}

void TestHex9AndHex11PieSwapAndWin() {
  for (const auto& [gid, n] :
       std::vector<std::pair<std::string, int>>{{"hex9", 9}, {"hex11", 11}}) {
    auto eng = CreateGameRules(gid);
    const std::string h0 = eng->Status().state_hash_hex;
    BP_CHECK(!eng->IsLegalMove(-2));  // Swap illegal at ply 0
    BP_CHECK(!eng->ApplyMove(-2));

    // P1 plays (0, 4) -> sq = 4
    BP_CHECK(eng->ApplyMove(4));
    BP_CHECK(eng->Status().ply == 1);
    BP_CHECK(eng->Status().turn == 2);
    BP_CHECK(eng->IsLegalMove(-2));
    const auto leg1 = eng->LegalMoves();
    BP_CHECK(std::find(leg1.begin(), leg1.end(), -2) != leg1.end());

    // P2 plays Pie Swap (-2): transposes (0, 4) -> (4, 0) = 4 * n, turn returns to P1 at ply 2!
    std::string note;
    BP_CHECK(eng->ApplyMove(-2, &note));
    BP_CHECK(note == "SWAP");
    const auto st2 = eng->Status();
    BP_CHECK(st2.ply == 2);
    BP_CHECK(st2.turn == 1);
    BP_CHECK(!eng->IsLegalMove(-2));        // Double swap forbidden
    BP_CHECK(!eng->IsLegalMove(4 * n));     // Transposed square now occupied by Blue
    BP_CHECK(eng->IsLegalMove(4));          // Original square (0, 4) is now free!
    BP_CHECK(eng->History()[1].side == 2);  // P2 played SWAP

    // Replay with -2 produces identical hash
    auto eng2 = CreateGameRules(gid);
    BP_CHECK(eng2->ReplayHistory({4, -2}));
    BP_CHECK(eng2->Status().state_hash_hex == st2.state_hash_hex);

    // Straight N-S Red connection win
    eng->Reset();
    BP_CHECK(eng->Status().state_hash_hex == h0);
    for (int r = 0; r < n; ++r) {
      BP_CHECK(eng->ApplyMove(r * n + 2));
      if (r + 1 < n) BP_CHECK(eng->ApplyMove(r * n + 0));
    }
    BP_CHECK(eng->Status().terminal);
    BP_CHECK(eng->Status().winner == 1);
    BP_CHECK(eng->LegalMoves().empty());
  }
  std::printf("  [PASS] Hex 9x9 & 11x11 Pie Swap (-2), transposition & win detection\n");
}

void TestConnect4WinAndFullBoardDraw() {
  auto eng = CreateGameRules("connect4");
  BP_CHECK((eng->LegalMoves() == std::vector<int32_t>{0, 1, 2, 3, 4, 5, 6}));
  BP_CHECK(eng->FormatMove(3) == "Col 4");

  // Vertical 4-in-a-row win in col 3
  for (int i = 0; i < 3; ++i) {
    BP_CHECK(eng->ApplyMove(3));
    BP_CHECK(eng->ApplyMove(2));
  }
  BP_CHECK(eng->ApplyMove(3));
  BP_CHECK(eng->Status().terminal);
  BP_CHECK(eng->Status().winner == 1);
  BP_CHECK(eng->LegalMoves().empty());
  BP_CHECK(eng->ExportWorkerState()["heights"][3] == 4);

  // Full 42-ply draw sequence from games/connect4/rules_test.c
  const std::vector<int32_t> draw_seq = {
      0, 1, 0, 1, 0, 1, 1, 0, 1, 0, 1, 0, 2, 3, 2, 3, 2, 3, 3, 2, 3,
      2, 3, 2, 4, 5, 4, 5, 4, 5, 5, 4, 5, 4, 5, 4, 6, 6, 6, 6, 6, 6};
  BP_CHECK(eng->ReplayHistory(draw_seq));
  BP_CHECK(eng->Status().terminal);
  BP_CHECK(eng->Status().winner == 0);
  BP_CHECK(eng->Status().ply == 42);
  BP_CHECK(eng->LegalMoves().empty());
  std::printf("  [PASS] Connect4 win, heights export & 42-ply draw\n");
}

void TestTakOpeningSwapSlidesAndRoadWin() {
  auto eng = CreateGameRules("tak");
  auto place = [](int sq, int pt) -> int32_t {
    return static_cast<int32_t>((sq & 31) | ((pt & 3) << 16));
  };
  auto slide = [](int fr, int dir, int cnt, int dmask) -> int32_t {
    return static_cast<int32_t>((1 << 24) | (fr & 31) | ((dir & 3) << 5) |
                                ((cnt & 7) << 7) | ((dmask & 0xFFF) << 10));
  };

  // Ply 0 & 1 opening swap rejects Walls (pt=1), Capstones (pt=2), and Slides!
  BP_CHECK(eng->LegalMoves().size() == 25);
  BP_CHECK(!eng->IsLegalMove(place(0, 1)));
  BP_CHECK(!eng->IsLegalMove(place(0, 2)));
  BP_CHECK(!eng->IsLegalMove(slide(0, 1, 1, 1)));

  // Opening swap: P1 places Ebony at e1(24), P2 places Ivory at a5(0)
  BP_CHECK(eng->ApplyMove(place(24, 0)));
  BP_CHECK(eng->ApplyMove(place(0, 0)));
  auto ws2 = eng->ExportWorkerState();
  BP_CHECK(ws2["cells"][24]["topCol"] == 1);  // Ebony placed by P1
  BP_CHECK(ws2["cells"][0]["topCol"] == 0);   // Ivory placed by P2

  // P1 builds N-S road down col 0: a5(0) already Ivory! Place a4(5), a3(10), a2(15), Cap a1(20)
  BP_CHECK(eng->ApplyMove(place(5, 0)));   // Ivory a4
  BP_CHECK(eng->ApplyMove(place(4, 1)));   // Ebony Se5
  BP_CHECK(eng->FormatMove(place(4, 1)) == "Se5");
  BP_CHECK(eng->ApplyMove(place(10, 0)));  // Ivory a3
  BP_CHECK(eng->ApplyMove(place(9, 0)));   // Ebony e4
  BP_CHECK(eng->ApplyMove(place(15, 0)));  // Ivory a2
  BP_CHECK(eng->ApplyMove(place(14, 0)));  // Ebony e3
  std::string cap_note;
  BP_CHECK(eng->ApplyMove(place(20, 2), &cap_note));  // Ivory Ca1 completes N-S road!
  BP_CHECK(cap_note == "Ca1");
  BP_CHECK(eng->Status().terminal);
  BP_CHECK(eng->Status().winner == 1);
  BP_CHECK(eng->LegalMoves().empty());
  BP_CHECK(eng->FormatMove(slide(12, 1, 3, 1 | (2 << 3))) == "3c3>12");
  std::printf("  [PASS] Tak opening swap, PTN formatting, Capstone road win & bit guards\n");
}

void TestSantoriniSetupStepAndL3Win() {
  auto eng = CreateGameRules("santorini");
  auto step = [](int fr, int to, int bld) -> int32_t {
    return static_cast<int32_t>(0x8000 | (fr & 31) | ((to & 31) << 5) |
                                ((bld & 31) << 10));
  };

  // Setup plies 0..3
  BP_CHECK(eng->LegalMoves().size() == 25);
  BP_CHECK(!eng->IsLegalMove(step(0, 1, 0)));
  BP_CHECK(eng->ApplyMove(6));   // P1 @b4
  BP_CHECK(eng->ApplyMove(18));  // P2 @d2
  BP_CHECK(eng->ApplyMove(8));   // P1 @d4
  BP_CHECK(eng->ApplyMove(16));  // P2 @b2
  BP_CHECK(eng->FormatMove(6) == "@b4");
  AssertLegalMovesBijection(*eng, {step(6, 7, 31), step(6, 7, 6) | 0x10000});

  // Build tower on c4(7) to L3 and ascend for instant win (`bld == 31`)!
  // Ply 4 (P1): 6(b4)->11(b3) +7(c4 -> L1)
  BP_CHECK(eng->ApplyMove(step(6, 11, 7)));
  // Ply 5 (P2): 18(d2)->23(d1) +24(e1 -> L1)
  BP_CHECK(eng->ApplyMove(step(18, 23, 24)));
  // Ply 6 (P1): 11(b3)->6(b4) +7(c4 -> L2), also build b4 up via 8(d4)
  BP_CHECK(eng->ApplyMove(step(11, 6, 7)));
  // Ply 7 (P2): 23(d1)->18(d2) +24(e1 -> L2)
  BP_CHECK(eng->ApplyMove(step(23, 18, 24)));
  // Ply 8 (P1): 8(d4)->13(d3) +12(c3 -> L1)
  BP_CHECK(eng->ApplyMove(step(8, 13, 12)));
  // Ply 9 (P2): 18(d2)->23(d1) +24(e1 -> L3)
  BP_CHECK(eng->ApplyMove(step(18, 23, 24)));
  // Ply 10 (P1): 6(b4)->12(c3, L1) +7(c4 -> L3)!
  BP_CHECK(eng->ApplyMove(step(6, 12, 7)));
  // Ply 11 (P2): 16(b2)->21(b1) +20(a1 -> L1)
  BP_CHECK(eng->ApplyMove(step(16, 21, 20)));
  // Ply 12 (P1): 13(d3)->8(d4) +12? No, 12 is occupied; build 7? 7 is L3 -> Dome! Instead build 3(d5 -> L1), wait: we need P1 at L2 to step to L3(7)!
  // Let's climb P1 from c3(12, L1) -> b4(6, L0)? Wait: build b4(6) to L2 first!
  // Ply 12 (P1): 12(c3, L1)->11(b3, L0) +6(b4 -> L1)
  BP_CHECK(eng->ApplyMove(step(12, 11, 6)));
  // Ply 13 (P2): 21(b1)->16(b2) +20(a1 -> L2)
  BP_CHECK(eng->ApplyMove(step(21, 16, 20)));
  // Ply 14 (P1): 11(b3, L0)->6(b4, L1) +12(c3 -> L2)
  BP_CHECK(eng->ApplyMove(step(11, 6, 12)));
  // Ply 15 (P2): 16(b2)->21(b1) +20(a1 -> L3)
  BP_CHECK(eng->ApplyMove(step(16, 21, 20)));
  // Ply 16 (P1): 6(b4, L1)->12(c3, L2)! +6(b4 -> L2)
  BP_CHECK(eng->ApplyMove(step(6, 12, 6)));
  // Ply 17 (P2): 21(b1)->16(b2) +22(c1 -> L1)
  BP_CHECK(eng->ApplyMove(step(21, 16, 22)));

  // Now P1 is on c3(12) at L2, adjacent to c4(7) at L3!
  // Stepping to L3 with a normal build target MUST be rejected; `bld == 31` MUST win!
  BP_CHECK(!eng->IsLegalMove(step(12, 7, 12)));
  BP_CHECK(eng->IsLegalMove(step(12, 7, 31)));
  std::string win_note;
  BP_CHECK(eng->ApplyMove(step(12, 7, 31), &win_note));
  BP_CHECK(win_note.find("c3") != std::string::npos &&
           win_note.find("c4") != std::string::npos);
  BP_CHECK(eng->Status().terminal);
  BP_CHECK(eng->Status().winner == 1);
  BP_CHECK(eng->LegalMoves().empty());
  std::printf("  [PASS] Santorini setup, climb rules & bld==31 L3 ascent victory\n");
}

}  // namespace

int main() {
  std::printf("Running //engine/net/bridge_rules:bridge_rules_test...\n");
  TestMetadataAndFactory();
  TestOthelloAutoPassAndTerminal();
  TestChessFlagsFoolsMateAndRepetition();
  TestGoAllSizesRulesetsKoAndPass();
  TestHex9AndHex11PieSwapAndWin();
  TestConnect4WinAndFullBoardDraw();
  TestTakOpeningSwapSlidesAndRoadWin();
  TestSantoriniSetupStepAndL3Win();
  std::printf("ALL BRIDGE_RULES TESTS PASSED!\n");
  return 0;
}
