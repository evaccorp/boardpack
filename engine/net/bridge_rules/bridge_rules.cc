#include "engine/net/bridge_rules/bridge_rules.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/net/bridge_rules/rules_shims.h"

namespace bp::bridge {
namespace {

constexpr const char* kEmDash = "\xE2\x80\x94";   // —
constexpr const char* kEnDash = "\xE2\x80\x93";   // –
constexpr const char* kTimes = "\xC3\x97";        // ×
constexpr const char* kHalf = "\xC2\xBD";         // ½
constexpr const char* kRightArrow = "\xE2\x86\x92";  // →
constexpr const char* kStar = "\xE2\x98\x85";     // ★

std::string Hex64Lower(uint64_t h) {
  char buf[17];
  const uint32_t hi = static_cast<uint32_t>(h >> 32);
  const uint32_t lo = static_cast<uint32_t>(h & 0xFFFFFFFFULL);
  std::snprintf(buf, sizeof(buf), "%08x%08x", hi, lo);
  return std::string(buf, 16);
}

int ParseGoRuleMode(std::string_view go_rules, int default_mode = 0) {
  if (go_rules.empty()) return default_mode;
  if (go_rules == "japanese" || go_rules == "jp" || go_rules == "1") return 1;
  return 0;
}

std::string FormatGoLead(int32_t diff10) {
  const int32_t abs10 = diff10 >= 0 ? diff10 : -diff10;
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%s+%d.%d", diff10 >= 0 ? "B " : "W ",
                static_cast<int>(abs10 / 10), static_cast<int>(abs10 % 10));
  return std::string(buf);
}

void EnsureTablesInitialized() {
  static std::once_flag once;
  std::call_once(once, []() {
    bp_rule_chess_init_tables();
    bp_rule_go9_init_tables();
    bp_rule_go13_init_tables();
    bp_rule_go19_init_tables();
    bp_rule_hex9_init_tables();
    bp_rule_hex11_init_tables();
    bp_rule_tak_init_tables();
  });
}

// Base helper implementing common history & atomic replay logic.
class BaseGameRulesEngine : public GameRulesEngine {
 public:
  explicit BaseGameRulesEngine(GameMeta meta) : meta_(std::move(meta)) {
    EnsureTablesInitialized();
  }

  const GameMeta& meta() const override { return meta_; }
  const std::vector<MoveRecord>& History() const override { return history_; }

 protected:
  GameMeta meta_;
  std::vector<MoveRecord> history_;
};

// =============================================================================
// 1. Othello (8x8)
// =============================================================================
class OthelloRulesEngine final : public BaseGameRulesEngine {
 public:
  OthelloRulesEngine()
      : BaseGameRulesEngine(GameMeta{"othello", 8, 8, false, false}) {
    bp_rule_othello_reset(&st_);
  }

  std::string go_rules() const override { return ""; }

  void Reset(std::string_view /*go_rules*/) override {
    bp_rule_othello_reset(&st_);
    history_.clear();
  }

  GameStatus Status() const override {
    int term = 0, win = 0, auto_pass = 0, bc = 0, wc = 0;
    bp_rule_othello_status(&st_, &term, &win, &auto_pass, &bc, &wc);
    GameStatus gs;
    gs.terminal = (term != 0);
    gs.winner = win;
    gs.turn = st_.turn;
    gs.ply = st_.hist_ply;
    gs.auto_pass = (auto_pass != 0);
    gs.state_hash_hex = Hex64Lower(bp_rule_othello_hash(&st_));
    gs.score_text = std::to_string(bc) + " " + kEmDash + " " + std::to_string(wc);
    return gs;
  }

  std::vector<int32_t> LegalMoves() const override {
    int32_t buf[64];
    const int n = bp_rule_othello_legal_moves(&st_, buf);
    return std::vector<int32_t>(buf, buf + n);
  }

  bool IsLegalMove(int32_t move_id) const override {
    return bp_rule_othello_is_legal(&st_, move_id) != 0;
  }

  bool ApplyMove(int32_t move_id, std::string* out_notation) override {
    const int side = st_.turn;
    if (!bp_rule_othello_apply(&st_, move_id)) return false;
    std::string note = FormatMove(move_id);
    history_.push_back(MoveRecord{move_id, side, note});
    if (out_notation) *out_notation = std::move(note);
    return true;
  }

  bool ReplayHistory(const std::vector<int32_t>& moves) override {
    BpOthelloState tmp;
    bp_rule_othello_reset(&tmp);
    std::vector<MoveRecord> hist;
    hist.reserve(moves.size());
    for (int32_t mv : moves) {
      const int side = tmp.turn;
      if (!bp_rule_othello_apply(&tmp, mv)) return false;
      hist.push_back(MoveRecord{mv, side, FormatMove(mv)});
    }
    st_ = tmp;
    history_ = std::move(hist);
    return true;
  }

  std::string FormatMove(int32_t move_id) const override {
    if (move_id < 0 || move_id >= 64) return "PASS";
    static constexpr char kFiles[8] = {'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H'};
    std::string s(1, kFiles[move_id & 7]);
    s += std::to_string((move_id >> 3) + 1);
    return s;
  }

  nlohmann::json ExportWorkerState() const override {
    int term = 0, win = 0, auto_pass = 0, bc = 0, wc = 0;
    bp_rule_othello_status(&st_, &term, &win, &auto_pass, &bc, &wc);
    const int empty = 64 - bc - wc;
    std::vector<int> board(64, 0);
    for (int i = 0; i < 64; ++i) {
      const uint64_t b = 1ULL << i;
      board[static_cast<size_t>(i)] =
          (st_.black & b) ? 1 : ((st_.white & b) ? 2 : 0);
    }
    return nlohmann::json{
        {"turn", st_.turn},
        {"ply", 60 - empty},
        {"histPly", st_.hist_ply},
        {"empty", empty},
        {"board", std::move(board)},
        {"blackBB", Hex64Lower(st_.black)},
        {"whiteBB", Hex64Lower(st_.white)},
        {"p1Score", bc},
        {"p2Score", wc},
        {"terminal", term != 0},
        {"winner", win},
        {"autoPass", auto_pass != 0},
        {"lastMove", history_.empty() ? nlohmann::json(nullptr)
                                      : nlohmann::json(history_.back().move_id)},
    };
  }

 private:
  BpOthelloState st_{};
};

// =============================================================================
// 2. Chess (8x8)
// =============================================================================
class ChessRulesEngine final : public BaseGameRulesEngine {
 public:
  ChessRulesEngine()
      : BaseGameRulesEngine(GameMeta{"chess", 8, 8, true, false}) {
    bp_rule_chess_reset(&st_);
  }

  std::string go_rules() const override { return ""; }

  void Reset(std::string_view /*go_rules*/) override {
    bp_rule_chess_reset(&st_);
    history_.clear();
  }

  GameStatus Status() const override {
    int term = 0, win = 0, in_chk = 0;
    bp_rule_chess_status(&st_, &term, &win, &in_chk, nullptr, nullptr);
    GameStatus gs;
    gs.terminal = (term != 0);
    gs.winner = win;
    gs.turn = (st_.stm == 0) ? 1 : 2;
    gs.ply = static_cast<int>(st_.ply);
    gs.auto_pass = false;
    gs.state_hash_hex = Hex64Lower(bp_rule_chess_hash(&st_));
    if (gs.terminal) {
      if (win == 1) {
        gs.score_text = std::string("1 ") + kEmDash + " 0";
      } else if (win == 2) {
        gs.score_text = std::string("0 ") + kEmDash + " 1";
      } else {
        gs.score_text = std::string(kHalf) + " " + kEmDash + " " + kHalf;
      }
    }
    return gs;
  }

  std::vector<int32_t> LegalMoves() const override {
    int32_t buf[220];
    const int n = bp_rule_chess_legal_moves(&st_, buf);
    return std::vector<int32_t>(buf, buf + n);
  }

  bool IsLegalMove(int32_t move_id) const override {
    return bp_rule_chess_is_legal(&st_, move_id) != 0;
  }

  bool ApplyMove(int32_t move_id, std::string* out_notation) override {
    const int side = (st_.stm == 0) ? 1 : 2;
    if (!bp_rule_chess_apply(&st_, move_id)) return false;
    std::string note = FormatMove(move_id);
    history_.push_back(MoveRecord{move_id, side, note});
    if (out_notation) *out_notation = std::move(note);
    return true;
  }

  bool ReplayHistory(const std::vector<int32_t>& moves) override {
    BpChessState tmp;
    bp_rule_chess_reset(&tmp);
    std::vector<MoveRecord> hist;
    hist.reserve(moves.size());
    for (int32_t mv : moves) {
      const int side = (tmp.stm == 0) ? 1 : 2;
      if (!bp_rule_chess_apply(&tmp, mv)) return false;
      hist.push_back(MoveRecord{mv, side, FormatMove(mv)});
    }
    st_ = tmp;
    history_ = std::move(hist);
    return true;
  }

  std::string FormatMove(int32_t move_id) const override {
    if (move_id <= 0 || move_id > 0xFFFF) return kEmDash;
    const uint32_t u = static_cast<uint32_t>(move_id);
    const uint32_t fl = (u >> 12) & 15u;
    if (fl == 2u) return "O-O";
    if (fl == 3u) return "O-O-O";
    const auto sq_name = [](uint32_t sq) {
      std::string s(1, static_cast<char>('a' + (sq & 7u)));
      s += std::to_string((sq >> 3) + 1u);
      return s;
    };
    const uint32_t fr = u & 63u;
    const uint32_t to = (u >> 6) & 63u;
    const bool is_cap = (fl & 4u) != 0u;
    const bool is_promo = (fl & 8u) != 0u;
    std::string out = sq_name(fr) + (is_cap ? kTimes : kEnDash) + sq_name(to);
    if (is_promo) {
      static constexpr char kPromo[4] = {'N', 'B', 'R', 'Q'};
      out.push_back('=');
      out.push_back(kPromo[fl & 3u]);
    }
    return out;
  }

  nlohmann::json ExportWorkerState() const override {
    int term = 0, win = 0, in_chk = 0, wk_sq = -1, bk_sq = -1;
    bp_rule_chess_status(&st_, &term, &win, &in_chk, &wk_sq, &bk_sq);
    std::vector<int> mailbox(64, 6);
    for (int i = 0; i < 64; ++i) {
      mailbox[static_cast<size_t>(i)] = static_cast<int>(st_.mailbox[i]);
    }
    return nlohmann::json{
        {"turn", (st_.stm == 0) ? 1 : 2},
        {"ply", static_cast<int>(st_.ply)},
        {"castling", static_cast<int>(st_.castling)},
        {"epSq", static_cast<int>(st_.ep_sq)},
        {"halfmove", static_cast<int>(st_.halfmove)},
        {"inChk", in_chk != 0},
        {"wkSq", wk_sq},
        {"bkSq", bk_sq},
        {"mailbox", std::move(mailbox)},
        {"terminal", term != 0},
        {"winner", win},
        {"autoPass", false},
        {"lastMove", history_.empty() ? nlohmann::json(nullptr)
                                      : nlohmann::json(history_.back().move_id)},
    };
  }

 private:
  BpChessState st_{};
};

// =============================================================================
// 3, 4, 5. Go (9x9, 13x13, 19x19)
// =============================================================================
template <typename StateT, int kN>
struct GoOps;

template <>
struct GoOps<BpGo9State, 9> {
  static void Reset(BpGo9State* s, int rm) { bp_rule_go9_reset(s, rm); }
  static int IsTerminal(const BpGo9State* s) { return bp_rule_go9_is_terminal(s); }
  static void Score(const BpGo9State* s, BpGoScore* sc) { bp_rule_go9_score(s, sc); }
  static int Legal(const BpGo9State* s, int32_t* out) { return bp_rule_go9_legal_moves(s, out); }
  static int IsLegal(const BpGo9State* s, int32_t mv) { return bp_rule_go9_is_legal(s, mv); }
  static int Apply(BpGo9State* s, int32_t mv) { return bp_rule_go9_apply(s, mv); }
  static uint64_t Hash(const BpGo9State* s) { return bp_rule_go9_hash(s); }
  static void ExportBoard(const BpGo9State* s, int32_t* out) { bp_rule_go9_export_board(s, out); }
};

template <>
struct GoOps<BpGo13State, 13> {
  static void Reset(BpGo13State* s, int rm) { bp_rule_go13_reset(s, rm); }
  static int IsTerminal(const BpGo13State* s) { return bp_rule_go13_is_terminal(s); }
  static void Score(const BpGo13State* s, BpGoScore* sc) { bp_rule_go13_score(s, sc); }
  static int Legal(const BpGo13State* s, int32_t* out) { return bp_rule_go13_legal_moves(s, out); }
  static int IsLegal(const BpGo13State* s, int32_t mv) { return bp_rule_go13_is_legal(s, mv); }
  static int Apply(BpGo13State* s, int32_t mv) { return bp_rule_go13_apply(s, mv); }
  static uint64_t Hash(const BpGo13State* s) { return bp_rule_go13_hash(s); }
  static void ExportBoard(const BpGo13State* s, int32_t* out) { bp_rule_go13_export_board(s, out); }
};

template <>
struct GoOps<BpGo19State, 19> {
  static void Reset(BpGo19State* s, int rm) { bp_rule_go19_reset(s, rm); }
  static int IsTerminal(const BpGo19State* s) { return bp_rule_go19_is_terminal(s); }
  static void Score(const BpGo19State* s, BpGoScore* sc) { bp_rule_go19_score(s, sc); }
  static int Legal(const BpGo19State* s, int32_t* out) { return bp_rule_go19_legal_moves(s, out); }
  static int IsLegal(const BpGo19State* s, int32_t mv) { return bp_rule_go19_is_legal(s, mv); }
  static int Apply(BpGo19State* s, int32_t mv) { return bp_rule_go19_apply(s, mv); }
  static uint64_t Hash(const BpGo19State* s) { return bp_rule_go19_hash(s); }
  static void ExportBoard(const BpGo19State* s, int32_t* out) { bp_rule_go19_export_board(s, out); }
};

template <typename StateT, int kN>
class GoRulesEngine final : public BaseGameRulesEngine {
 public:
  using Ops = GoOps<StateT, kN>;
  static constexpr int kPts = kN * kN;

  GoRulesEngine(std::string game_id, std::string_view initial_go_rules)
      : BaseGameRulesEngine(GameMeta{std::move(game_id), kN, kN, false, true}),
        rule_mode_(ParseGoRuleMode(initial_go_rules, 0)) {
    Ops::Reset(&st_, rule_mode_);
  }

  std::string go_rules() const override {
    return rule_mode_ == 1 ? "japanese" : "chinese";
  }

  void Reset(std::string_view new_go_rules) override {
    if (!new_go_rules.empty()) {
      rule_mode_ = ParseGoRuleMode(new_go_rules, rule_mode_);
    }
    Ops::Reset(&st_, rule_mode_);
    history_.clear();
  }

  GameStatus Status() const override {
    const bool term = Ops::IsTerminal(&st_) != 0;
    BpGoScore sc{};
    Ops::Score(&st_, &sc);
    GameStatus gs;
    gs.terminal = term;
    gs.winner = !term ? 0 : (sc.active_diff10 > 0 ? 1 : (sc.active_diff10 < 0 ? 2 : 0));
    gs.turn = static_cast<int>(st_.to_move);
    gs.ply = static_cast<int>(st_.ply);
    gs.auto_pass = false;
    gs.state_hash_hex = Hex64Lower(Ops::Hash(&st_));
    gs.score_text = FormatGoLead(sc.active_diff10);
    return gs;
  }

  std::vector<int32_t> LegalMoves() const override {
    int32_t buf[kPts + 2];
    const int n = Ops::Legal(&st_, buf);
    return std::vector<int32_t>(buf, buf + n);
  }

  bool IsLegalMove(int32_t move_id) const override {
    return Ops::IsLegal(&st_, move_id) != 0;
  }

  bool ApplyMove(int32_t move_id, std::string* out_notation) override {
    const int side = static_cast<int>(st_.to_move);
    if (!Ops::Apply(&st_, move_id)) return false;
    std::string note = FormatMove(move_id);
    history_.push_back(MoveRecord{move_id, side, note});
    if (out_notation) *out_notation = std::move(note);
    return true;
  }

  bool ReplayHistory(const std::vector<int32_t>& moves) override {
    StateT tmp;
    Ops::Reset(&tmp, rule_mode_);
    std::vector<MoveRecord> hist;
    hist.reserve(moves.size());
    for (int32_t mv : moves) {
      const int side = static_cast<int>(tmp.to_move);
      if (!Ops::Apply(&tmp, mv)) return false;
      hist.push_back(MoveRecord{mv, side, FormatMove(mv)});
    }
    st_ = tmp;
    history_ = std::move(hist);
    return true;
  }

  std::string FormatMove(int32_t move_id) const override {
    if (move_id < 0 || move_id >= kPts) return "PASS";
    static constexpr char kCols[19] = {'A', 'B', 'C', 'D', 'E', 'F', 'G',
                                       'H', 'J', 'K', 'L', 'M', 'N', 'O',
                                       'P', 'Q', 'R', 'S', 'T'};
    const int r = move_id / kN;
    const int c = move_id % kN;
    std::string s(1, kCols[c]);
    s += std::to_string(kN - r);
    return s;
  }

  nlohmann::json ExportWorkerState() const override {
    const bool term = Ops::IsTerminal(&st_) != 0;
    BpGoScore sc{};
    Ops::Score(&st_, &sc);
    std::vector<int32_t> board(static_cast<size_t>(kPts), 0);
    Ops::ExportBoard(&st_, board.data());
    const int win =
        !term ? 0 : (sc.active_diff10 > 0 ? 1 : (sc.active_diff10 < 0 ? 2 : 0));
    return nlohmann::json{
        {"turn", static_cast<int>(st_.to_move)},
        {"passes", static_cast<int>(st_.passes)},
        {"koPt", static_cast<int>(st_.ko_point)},
        {"ply", static_cast<int>(st_.ply)},
        {"capB", static_cast<int>(st_.cap_b)},
        {"capW", static_cast<int>(st_.cap_w)},
        {"scoreB", static_cast<double>(sc.active_diff10) / 10.0},
        {"board", std::move(board)},
        {"ruleMode", st_.rule_mode},
        {"komi10", st_.komi10},
        {"liveB", sc.live_b},
        {"liveW", sc.live_w},
        {"terrB", sc.terr_b},
        {"terrW", sc.terr_w},
        {"deadB", 0},
        {"deadW", 0},
        {"cnB10", sc.cn_b10},
        {"cnW10", sc.cn_w10},
        {"jpB10", sc.jp_b10},
        {"jpW10", sc.jp_w10},
        {"p1Score", static_cast<int>(st_.cap_b)},
        {"p2Score", static_cast<int>(st_.cap_w)},
        {"lastMove", static_cast<int>(st_.last_move)},
        {"terminal", term},
        {"winner", win},
        {"autoPass", false},
    };
  }

 private:
  int rule_mode_ = 0;
  StateT st_{};
};

// =============================================================================
// 6, 7. Hex (9x9 & 11x11)
// =============================================================================
template <typename StateT, int kN>
struct HexOps;

template <>
struct HexOps<BpHex9State, 9> {
  static void Reset(BpHex9State* s) { bp_rule_hex9_reset(s); }
  static int IsTerminal(const BpHex9State* s) { return bp_rule_hex9_is_terminal(s); }
  static int Legal(const BpHex9State* s, int32_t* out) { return bp_rule_hex9_legal_moves(s, out); }
  static int IsLegal(const BpHex9State* s, int32_t mv) { return bp_rule_hex9_is_legal(s, mv); }
  static int Apply(BpHex9State* s, int32_t mv) { return bp_rule_hex9_apply(s, mv); }
  static uint64_t Hash(const BpHex9State* s) { return bp_rule_hex9_hash(s); }
};

template <>
struct HexOps<BpHex11State, 11> {
  static void Reset(BpHex11State* s) { bp_rule_hex11_reset(s); }
  static int IsTerminal(const BpHex11State* s) { return bp_rule_hex11_is_terminal(s); }
  static int Legal(const BpHex11State* s, int32_t* out) { return bp_rule_hex11_legal_moves(s, out); }
  static int IsLegal(const BpHex11State* s, int32_t mv) { return bp_rule_hex11_is_legal(s, mv); }
  static int Apply(BpHex11State* s, int32_t mv) { return bp_rule_hex11_apply(s, mv); }
  static uint64_t Hash(const BpHex11State* s) { return bp_rule_hex11_hash(s); }
};

template <typename StateT, int kN>
class HexRulesEngine final : public BaseGameRulesEngine {
 public:
  using Ops = HexOps<StateT, kN>;
  static constexpr int kCells = kN * kN;

  explicit HexRulesEngine(std::string game_id)
      : BaseGameRulesEngine(GameMeta{std::move(game_id), kN, kN, false, false}) {
    Ops::Reset(&st_);
  }

  std::string go_rules() const override { return ""; }

  void Reset(std::string_view /*go_rules*/) override {
    Ops::Reset(&st_);
    history_.clear();
  }

  GameStatus Status() const override {
    const bool term = Ops::IsTerminal(&st_) != 0;
    int nr = 0, nb = 0;
    for (int i = 0; i < kCells; ++i) {
      if (st_.board[i] == 1) ++nr;
      else if (st_.board[i] == 2) ++nb;
    }
    GameStatus gs;
    gs.terminal = term;
    gs.winner = static_cast<int>(st_.winner);
    gs.turn = static_cast<int>(st_.turn);
    gs.ply = static_cast<int>(st_.ply);
    gs.auto_pass = false;
    gs.state_hash_hex = Hex64Lower(Ops::Hash(&st_));
    gs.score_text =
        std::to_string(nr) + " " + kEmDash + " " + std::to_string(nb);
    return gs;
  }

  std::vector<int32_t> LegalMoves() const override {
    int32_t buf[kCells + 2];
    const int n = Ops::Legal(&st_, buf);
    return std::vector<int32_t>(buf, buf + n);
  }

  bool IsLegalMove(int32_t move_id) const override {
    return Ops::IsLegal(&st_, move_id) != 0;
  }

  bool ApplyMove(int32_t move_id, std::string* out_notation) override {
    const int side = static_cast<int>(st_.turn);
    if (!Ops::Apply(&st_, move_id)) return false;
    std::string note = FormatMove(move_id);
    history_.push_back(MoveRecord{move_id, side, note});
    if (out_notation) *out_notation = std::move(note);
    return true;
  }

  bool ReplayHistory(const std::vector<int32_t>& moves) override {
    StateT tmp;
    Ops::Reset(&tmp);
    std::vector<MoveRecord> hist;
    hist.reserve(moves.size());
    for (int32_t mv : moves) {
      const int side = static_cast<int>(tmp.turn);
      if (!Ops::Apply(&tmp, mv)) return false;
      hist.push_back(MoveRecord{mv, side, FormatMove(mv)});
    }
    st_ = tmp;
    history_ = std::move(hist);
    return true;
  }

  std::string FormatMove(int32_t move_id) const override {
    if (move_id == -2) return "SWAP";
    if (move_id < 0 || move_id >= kCells) return kEmDash;
    static constexpr char kCols[11] = {'A', 'B', 'C', 'D', 'E', 'F',
                                       'G', 'H', 'I', 'J', 'K'};
    const int r = move_id / kN;
    const int c = move_id % kN;
    std::string s(1, kCols[c]);
    s += std::to_string(r + 1);
    return s;
  }

  nlohmann::json ExportWorkerState() const override {
    const bool term = Ops::IsTerminal(&st_) != 0;
    std::vector<int> board(static_cast<size_t>(kCells), 0);
    int nr = 0, nb = 0;
    for (int i = 0; i < kCells; ++i) {
      board[static_cast<size_t>(i)] = static_cast<int>(st_.board[i]);
      if (st_.board[i] == 1) ++nr;
      else if (st_.board[i] == 2) ++nb;
    }
    return nlohmann::json{
        {"turn", static_cast<int>(st_.turn)},
        {"ply", static_cast<int>(st_.ply)},
        {"winner", static_cast<int>(st_.winner)},
        {"lastMove", static_cast<int>(st_.last_move)},
        {"swapAvail", !term && st_.ply == 1 && st_.winner == 0},
        {"board", std::move(board)},
        {"p1Score", nr},
        {"p2Score", nb},
        {"terminal", term},
        {"autoPass", false},
    };
  }

 private:
  StateT st_{};
};

// =============================================================================
// 8. Connect Four (6x7)
// =============================================================================
class Connect4RulesEngine final : public BaseGameRulesEngine {
 public:
  Connect4RulesEngine()
      : BaseGameRulesEngine(GameMeta{"connect4", 6, 7, false, false}) {
    bp_rule_connect4_reset(&st_);
  }

  std::string go_rules() const override { return ""; }

  void Reset(std::string_view /*go_rules*/) override {
    bp_rule_connect4_reset(&st_);
    history_.clear();
  }

  GameStatus Status() const override {
    const bool term = bp_rule_connect4_is_terminal(&st_) != 0;
    int32_t cells[42];
    bp_rule_connect4_export_board(&st_, cells);
    int p1 = 0, p2 = 0;
    for (int i = 0; i < 42; ++i) {
      if (cells[i] == 1) ++p1;
      else if (cells[i] == 2) ++p2;
    }
    GameStatus gs;
    gs.terminal = term;
    gs.winner = static_cast<int>(st_.winner);
    gs.turn = static_cast<int>(st_.turn);
    gs.ply = static_cast<int>(st_.ply);
    gs.auto_pass = false;
    gs.state_hash_hex = Hex64Lower(bp_rule_connect4_hash(&st_));
    gs.score_text =
        std::to_string(p1) + " " + kEmDash + " " + std::to_string(p2);
    return gs;
  }

  std::vector<int32_t> LegalMoves() const override {
    int32_t buf[8];
    const int n = bp_rule_connect4_legal_moves(&st_, buf);
    return std::vector<int32_t>(buf, buf + n);
  }

  bool IsLegalMove(int32_t move_id) const override {
    return bp_rule_connect4_is_legal(&st_, move_id) != 0;
  }

  bool ApplyMove(int32_t move_id, std::string* out_notation) override {
    const int side = static_cast<int>(st_.turn);
    if (!bp_rule_connect4_apply(&st_, move_id)) return false;
    std::string note = FormatMove(move_id);
    history_.push_back(MoveRecord{move_id, side, note});
    if (out_notation) *out_notation = std::move(note);
    return true;
  }

  bool ReplayHistory(const std::vector<int32_t>& moves) override {
    BpConnect4State tmp;
    bp_rule_connect4_reset(&tmp);
    std::vector<MoveRecord> hist;
    hist.reserve(moves.size());
    for (int32_t mv : moves) {
      const int side = static_cast<int>(tmp.turn);
      if (!bp_rule_connect4_apply(&tmp, mv)) return false;
      hist.push_back(MoveRecord{mv, side, FormatMove(mv)});
    }
    st_ = tmp;
    history_ = std::move(hist);
    return true;
  }

  std::string FormatMove(int32_t move_id) const override {
    if (move_id < 0 || move_id >= 7) return kEmDash;
    return "Col " + std::to_string(move_id + 1);
  }

  nlohmann::json ExportWorkerState() const override {
    const bool term = bp_rule_connect4_is_terminal(&st_) != 0;
    std::vector<int32_t> board(42, 0);
    bp_rule_connect4_export_board(&st_, board.data());
    std::vector<int> heights(7, 0);
    for (int c = 0; c < 7; ++c) {
      heights[static_cast<size_t>(c)] = static_cast<int>(st_.height[c]);
    }
    int p1 = 0, p2 = 0;
    for (int32_t v : board) {
      if (v == 1) ++p1;
      else if (v == 2) ++p2;
    }
    return nlohmann::json{
        {"turn", static_cast<int>(st_.turn)},
        {"ply", static_cast<int>(st_.ply)},
        {"winner", static_cast<int>(st_.winner)},
        {"lastSq", static_cast<int>(st_.last_sq)},
        {"lastMove", history_.empty() ? nlohmann::json(nullptr)
                                      : nlohmann::json(history_.back().move_id)},
        {"heights", std::move(heights)},
        {"board", std::move(board)},
        {"p1Score", p1},
        {"p2Score", p2},
        {"terminal", term},
        {"autoPass", false},
    };
  }

 private:
  BpConnect4State st_{};
};

// =============================================================================
// 9. Tak (5x5)
// =============================================================================
class TakRulesEngine final : public BaseGameRulesEngine {
 public:
  TakRulesEngine() : BaseGameRulesEngine(GameMeta{"tak", 5, 5, true, false}) {
    bp_rule_tak_reset(&st_);
  }

  std::string go_rules() const override { return ""; }

  void Reset(std::string_view /*go_rules*/) override {
    bp_rule_tak_reset(&st_);
    history_.clear();
  }

  GameStatus Status() const override {
    int f0 = 0, f1 = 0;
    bp_rule_tak_count_flats(&st_, &f0, &f1);
    GameStatus gs;
    gs.terminal = (st_.winner != 0);
    gs.winner = (st_.winner == 1 || st_.winner == 2)
                    ? static_cast<int>(st_.winner)
                    : 0;
    gs.turn = static_cast<int>(st_.turn) + 1;
    gs.ply = static_cast<int>(st_.ply);
    gs.auto_pass = false;
    gs.state_hash_hex = Hex64Lower(bp_rule_tak_hash(&st_));
    gs.score_text = std::to_string(f0) + " " + kEmDash + " " +
                    std::to_string(f1) + " Flats";
    return gs;
  }

  std::vector<int32_t> LegalMoves() const override {
    int32_t buf[640];
    const int n = bp_rule_tak_legal_moves(&st_, buf);
    return std::vector<int32_t>(buf, buf + n);
  }

  bool IsLegalMove(int32_t move_id) const override {
    return bp_rule_tak_is_legal(&st_, move_id) != 0;
  }

  bool ApplyMove(int32_t move_id, std::string* out_notation) override {
    const int side = static_cast<int>(st_.turn) + 1;
    if (!bp_rule_tak_apply(&st_, move_id)) return false;
    std::string note = FormatMove(move_id);
    history_.push_back(MoveRecord{move_id, side, note});
    if (out_notation) *out_notation = std::move(note);
    return true;
  }

  bool ReplayHistory(const std::vector<int32_t>& moves) override {
    BpTakState tmp;
    bp_rule_tak_reset(&tmp);
    std::vector<MoveRecord> hist;
    hist.reserve(moves.size());
    for (int32_t mv : moves) {
      const int side = static_cast<int>(tmp.turn) + 1;
      if (!bp_rule_tak_apply(&tmp, mv)) return false;
      hist.push_back(MoveRecord{mv, side, FormatMove(mv)});
    }
    st_ = tmp;
    history_ = std::move(hist);
    return true;
  }

  std::string FormatMove(int32_t move_id) const override {
    if (move_id < 0) return kEmDash;
    const uint32_t u = static_cast<uint32_t>(move_id);
    const auto sq_name = [](uint32_t sq) {
      std::string s(1, static_cast<char>('a' + (sq % 5u)));
      s += std::to_string(5u - (sq / 5u));
      return s;
    };
    if (((u >> 24) & 1u) == 0u) {
      if ((u & ~0x0003001Fu) != 0u) return kEmDash;
      const uint32_t sq = u & 31u;
      const uint32_t pt = (u >> 16) & 3u;
      if (sq >= 25u || pt > 2u) return kEmDash;
      std::string out;
      if (pt == 1u) out.push_back('S');
      else if (pt == 2u) out.push_back('C');
      out += sq_name(sq);
      return out;
    }
    if ((u & ~0x013FFFFFu) != 0u) return kEmDash;
    const uint32_t fr = u & 31u;
    const uint32_t dir = (u >> 5) & 3u;
    const uint32_t cnt = (u >> 7) & 7u;
    const uint32_t dm = (u >> 10) & 0xFFFu;
    if (fr >= 25u || cnt < 1u || cnt > 5u) return kEmDash;
    static constexpr int kDr[4] = {-1, 0, 1, 0};
    static constexpr int kDc[4] = {0, 1, 0, -1};
    int r = static_cast<int>(fr / 5u);
    int c = static_cast<int>(fr % 5u);
    int rem = static_cast<int>(cnt);
    int steps = 0;
    std::string d_str;
    for (int i = 0; i < 4 && rem > 0; ++i) {
      const int d = static_cast<int>((dm >> (i * 3)) & 7u);
      if (d <= 0 || d > rem) return kEmDash;
      r += kDr[dir];
      c += kDc[dir];
      if (r < 0 || r >= 5 || c < 0 || c >= 5) return kEmDash;
      d_str.push_back(static_cast<char>('0' + d));
      rem -= d;
      ++steps;
    }
    if (rem != 0) return kEmDash;
    if (steps < 4 && (dm >> (steps * 3)) != 0u) return kEmDash;
    static constexpr char kDirs[4] = {'+', '>', '-', '<'};
    std::string out;
    if (cnt > 1u) out += std::to_string(cnt);
    out += sq_name(fr);
    out.push_back(kDirs[dir]);
    if (steps > 1) out += d_str;
    return out;
  }

  nlohmann::json ExportWorkerState() const override {
    int f0 = 0, f1 = 0;
    bp_rule_tak_count_flats(&st_, &f0, &f1);
    const bool term = (st_.winner != 0);
    const int win =
        (st_.winner == 1 || st_.winner == 2) ? static_cast<int>(st_.winner) : 0;
    std::vector<int> heights(25, 0);
    nlohmann::json cells = nlohmann::json::array();
    for (int sq = 0; sq < 25; ++sq) {
      const int h = static_cast<int>(st_.height[sq]);
      heights[static_cast<size_t>(sq)] = h;
      const int show_h = std::min(h, 20);
      const uint64_t bits =
          (h > 20) ? (st_.stack[sq] >> (h - 20)) : st_.stack[sq];
      std::vector<int> layers;
      layers.reserve(static_cast<size_t>(show_h));
      for (int i = 0; i < show_h; ++i) {
        layers.push_back(static_cast<int>((bits >> i) & 1ULL));
      }
      const int top_col = layers.empty() ? -1 : layers.back();
      cells.push_back(nlohmann::json{
          {"h", h},
          {"topPt", static_cast<int>(st_.top_pt[sq])},
          {"topCol", top_col},
          {"layers", std::move(layers)},
      });
    }
    return nlohmann::json{
        {"turn", static_cast<int>(st_.turn) + 1},
        {"ply", static_cast<int>(st_.ply)},
        {"winner", win},
        {"winType", static_cast<int>(st_.win_type)},
        {"terminal", term},
        {"autoPass", false},
        {"stones", nlohmann::json::array({static_cast<int>(st_.stones[0]),
                                          static_cast<int>(st_.stones[1])})},
        {"caps", nlohmann::json::array({static_cast<int>(st_.caps[0]),
                                        static_cast<int>(st_.caps[1])})},
        {"flats", nlohmann::json::array({f0, f1})},
        {"p1Score", f0},
        {"p2Score", f1},
        {"lastFr", static_cast<int>(st_.last_fr)},
        {"lastTo", static_cast<int>(st_.last_to)},
        {"lastMove", history_.empty() ? nlohmann::json(nullptr)
                                      : nlohmann::json(history_.back().move_id)},
        {"underTak", bp_rule_tak_under_threat(&st_) != 0},
        {"heights", std::move(heights)},
        {"cells", std::move(cells)},
    };
  }

 private:
  BpTakState st_{};
};

// =============================================================================
// 10. Santorini (5x5)
// =============================================================================
class SantoriniRulesEngine final : public BaseGameRulesEngine {
 public:
  SantoriniRulesEngine()
      : BaseGameRulesEngine(GameMeta{"santorini", 5, 5, true, false}) {
    bp_rule_santorini_reset(&st_);
  }

  std::string go_rules() const override { return ""; }

  void Reset(std::string_view /*go_rules*/) override {
    bp_rule_santorini_reset(&st_);
    history_.clear();
  }

  GameStatus Status() const override {
    int term = 0, win = 0, wt = 0;
    uint32_t thr = 0u;
    bp_rule_santorini_status(&st_, &term, &win, &wt, &thr);
    int max_h[2] = {0, 0};
    for (int p = 0; p < 2; ++p) {
      for (int w = 0; w < 2; ++w) {
        const int sq = st_.workers[p][w];
        if (sq >= 0 && static_cast<int>(st_.level[sq]) > max_h[p]) {
          max_h[p] = static_cast<int>(st_.level[sq]);
        }
      }
    }
    GameStatus gs;
    gs.terminal = (term != 0);
    gs.winner = win;
    gs.turn = static_cast<int>(st_.turn);
    gs.ply = static_cast<int>(st_.ply);
    gs.auto_pass = false;
    gs.state_hash_hex = Hex64Lower(bp_rule_santorini_hash(&st_));
    gs.score_text = "L" + std::to_string(max_h[0]) + " " + kEmDash + " L" +
                    std::to_string(max_h[1]);
    return gs;
  }

  std::vector<int32_t> LegalMoves() const override {
    int term = 0;
    bp_rule_santorini_status(&st_, &term, nullptr, nullptr, nullptr);
    if (term) return {};
    int32_t buf[160];
    const int n = bp_rule_santorini_legal_moves(&st_, buf);
    return std::vector<int32_t>(buf, buf + n);
  }

  bool IsLegalMove(int32_t move_id) const override {
    return bp_rule_santorini_is_legal(&st_, move_id) != 0;
  }

  bool ApplyMove(int32_t move_id, std::string* out_notation) override {
    const int side = static_cast<int>(st_.turn);
    if (!bp_rule_santorini_apply(&st_, move_id)) return false;
    std::string note = FormatMove(move_id);
    history_.push_back(MoveRecord{move_id, side, note});
    if (out_notation) *out_notation = std::move(note);
    return true;
  }

  bool ReplayHistory(const std::vector<int32_t>& moves) override {
    BpSantoriniState tmp;
    bp_rule_santorini_reset(&tmp);
    std::vector<MoveRecord> hist;
    hist.reserve(moves.size());
    for (int32_t mv : moves) {
      const int side = static_cast<int>(tmp.turn);
      if (!bp_rule_santorini_apply(&tmp, mv)) return false;
      hist.push_back(MoveRecord{mv, side, FormatMove(mv)});
    }
    st_ = tmp;
    history_ = std::move(hist);
    return true;
  }

  std::string FormatMove(int32_t move_id) const override {
    if (move_id < 0 || move_id > 0xFFFF) return kEmDash;
    const uint32_t u = static_cast<uint32_t>(move_id);
    const auto sq_name = [](uint32_t sq) {
      std::string s(1, static_cast<char>('a' + (sq % 5u)));
      s += std::to_string(5u - (sq / 5u));
      return s;
    };
    if (((u >> 15) & 1u) == 0u) {
      if ((u & ~31u) != 0u || (u & 31u) >= 25u) return kEmDash;
      return "@" + sq_name(u & 31u);
    }
    const uint32_t fr = u & 31u;
    const uint32_t to = (u >> 5) & 31u;
    const uint32_t bld = (u >> 10) & 31u;
    if (fr >= 25u || to >= 25u || (bld >= 25u && bld != 31u)) return kEmDash;
    if (bld == 31u) {
      return sq_name(fr) + kRightArrow + sq_name(to) + kStar;
    }
    return sq_name(fr) + kRightArrow + sq_name(to) + "+" + sq_name(bld);
  }

  nlohmann::json ExportWorkerState() const override {
    int term = 0, win = 0, wt = 0;
    uint32_t thr = 0u;
    bp_rule_santorini_status(&st_, &term, &win, &wt, &thr);
    int max_h[2] = {0, 0};
    for (int p = 0; p < 2; ++p) {
      for (int w = 0; w < 2; ++w) {
        const int sq = st_.workers[p][w];
        if (sq >= 0 && static_cast<int>(st_.level[sq]) > max_h[p]) {
          max_h[p] = static_cast<int>(st_.level[sq]);
        }
      }
    }
    int domes = 0;
    std::vector<int> levels(25, 0);
    for (int i = 0; i < 25; ++i) {
      levels[static_cast<size_t>(i)] = static_cast<int>(st_.level[i]);
      if (st_.level[i] == 4) ++domes;
    }
    return nlohmann::json{
        {"turn", static_cast<int>(st_.turn)},
        {"ply", static_cast<int>(st_.ply)},
        {"winner", win},
        {"winType", wt},
        {"terminal", term != 0},
        {"autoPass", false},
        {"lastFr", static_cast<int>(st_.last_from)},
        {"lastTo", static_cast<int>(st_.last_to)},
        {"lastBld", static_cast<int>(st_.last_bld)},
        {"lastMove", history_.empty() ? nlohmann::json(nullptr)
                                      : nlohmann::json(history_.back().move_id)},
        {"workers", nlohmann::json::array({static_cast<int>(st_.workers[0][0]),
                                           static_cast<int>(st_.workers[0][1]),
                                           static_cast<int>(st_.workers[1][0]),
                                           static_cast<int>(st_.workers[1][1])})},
        {"maxH1", max_h[0]},
        {"maxH2", max_h[1]},
        {"domes", domes},
        {"threatMask", thr},
        {"levels", std::move(levels)},
    };
  }

 private:
  BpSantoriniState st_{};
};

}  // namespace

std::optional<GameMeta> LookupGameMeta(std::string_view game_id) {
  if (game_id == "othello") return GameMeta{"othello", 8, 8, false, false};
  if (game_id == "chess") return GameMeta{"chess", 8, 8, true, false};
  if (game_id == "go9") return GameMeta{"go9", 9, 9, false, true};
  if (game_id == "go13") return GameMeta{"go13", 13, 13, false, true};
  if (game_id == "go19") return GameMeta{"go19", 19, 19, false, true};
  if (game_id == "hex9") return GameMeta{"hex9", 9, 9, false, false};
  if (game_id == "hex11") return GameMeta{"hex11", 11, 11, false, false};
  if (game_id == "connect4") return GameMeta{"connect4", 6, 7, false, false};
  if (game_id == "tak") return GameMeta{"tak", 5, 5, true, false};
  if (game_id == "santorini") return GameMeta{"santorini", 5, 5, true, false};
  return std::nullopt;
}

std::unique_ptr<GameRulesEngine> CreateGameRules(std::string_view game_id,
                                                 std::string_view go_rules) {
  if (game_id == "othello") return std::make_unique<OthelloRulesEngine>();
  if (game_id == "chess") return std::make_unique<ChessRulesEngine>();
  if (game_id == "go9") {
    return std::make_unique<GoRulesEngine<BpGo9State, 9>>("go9", go_rules);
  }
  if (game_id == "go13") {
    return std::make_unique<GoRulesEngine<BpGo13State, 13>>("go13", go_rules);
  }
  if (game_id == "go19") {
    return std::make_unique<GoRulesEngine<BpGo19State, 19>>("go19", go_rules);
  }
  if (game_id == "hex9") return std::make_unique<HexRulesEngine<BpHex9State, 9>>("hex9");
  if (game_id == "hex11") return std::make_unique<HexRulesEngine<BpHex11State, 11>>("hex11");
  if (game_id == "connect4") return std::make_unique<Connect4RulesEngine>();
  if (game_id == "tak") return std::make_unique<TakRulesEngine>();
  if (game_id == "santorini") return std::make_unique<SantoriniRulesEngine>();
  return nullptr;
}

}  // namespace bp::bridge
