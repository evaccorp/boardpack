#include "engine/net/bridge_protocols/protocol_adapter.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "engine/net/bridge_protocols/subprocess.h"
#include "engine/net/bridge_rules/bridge_rules.h"

namespace {

using namespace bp::bridge;

int g_failures = 0;

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #cond    \
                << "\n";                                                     \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

#define CHECK_EQ(a, b)                                                       \
  do {                                                                       \
    const auto _va = (a);                                                    \
    const auto _vb = (b);                                                    \
    if (!(_va == _vb)) {                                                     \
      std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #a       \
                << " != " #b << "\n";                                        \
      ++g_failures;                                                          \
    }                                                                        \
  } while (0)

std::string GetEnvStr(const char* name) {
#ifdef _WIN32
  char* buf = nullptr;
  size_t len = 0;
  if (_dupenv_s(&buf, &len, name) != 0 || buf == nullptr) return {};
  std::string out(buf);
  std::free(buf);
  return out;
#else
  const char* v = std::getenv(name);
  return v ? std::string(v) : std::string();
#endif
}

std::string ResolveFixturePath(std::string_view filename) {
  namespace fs = std::filesystem;
  const std::string rel =
      "engine/net/bridge_fixtures/" + std::string(filename);
  if (fs::exists(rel)) return fs::absolute(rel).string();

  const std::string srcdir = GetEnvStr("TEST_SRCDIR");
  if (!srcdir.empty()) {
    for (const std::string& cand : {
             srcdir + "/_main/" + rel,
             srcdir + "/boardpack/" + rel,
             srcdir + "/" + rel,
         }) {
      if (fs::exists(cand)) return cand;
    }
  }

  const std::string manifest = GetEnvStr("RUNFILES_MANIFEST_FILE");
  if (!manifest.empty()) {
    std::ifstream in(manifest);
    std::string line;
    const std::string suffix = "/" + rel;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      const size_t sp = line.find(' ');
      if (sp == std::string::npos) continue;
      const std::string key = line.substr(0, sp);
      if (key == rel ||
          (key.size() >= suffix.size() &&
           key.compare(key.size() - suffix.size(), suffix.size(), suffix) ==
               0)) {
        return line.substr(sp + 1);
      }
    }
  }
  return rel;
}

std::vector<std::string> FindPythonPrefix() {
  std::vector<std::vector<std::string>> candidates;
  if (const std::string env_py = GetEnvStr("PYTHON3"); !env_py.empty()) {
    candidates.push_back({env_py});
  }
  if (const std::string env_py = GetEnvStr("PYTHON"); !env_py.empty()) {
    candidates.push_back({env_py});
  }
#ifdef _WIN32
  candidates.push_back({"python"});
  candidates.push_back({"python3"});
  candidates.push_back({"py", "-3"});
#else
  candidates.push_back({"python3"});
  candidates.push_back({"python"});
#endif

  for (const auto& prefix : candidates) {
    std::vector<std::string> argv = prefix;
    argv.push_back("-c");
    argv.push_back("print('PY_OK')");
    Subprocess p;
    std::string err;
    if (!p.Start(argv, err)) continue;
    std::string line;
    if (p.ReadLine(line, 5000) == ReadLineStatus::kOk && line == "PY_OK") {
      p.Terminate(100);
      return prefix;
    }
    p.Terminate(100);
  }
  return {};
}

std::vector<std::string> BuildBotArgv(
    const std::vector<std::string>& py_prefix, std::string_view fixture,
    const std::vector<std::string>& extra_args = {}) {
  std::vector<std::string> argv = py_prefix;
  argv.push_back("-u");
  argv.push_back(ResolveFixturePath(fixture));
  for (const auto& a : extra_args) argv.push_back(a);
  return argv;
}

ThinkRequest MakeRequestFromRules(const GameRulesEngine& rules,
                                  uint64_t req_id, int side,
                                  int64_t clock_ms = 60000,
                                  int64_t opp_clock_ms = 60000,
                                  int64_t inc_ms = 2000) {
  const GameStatus st = rules.Status();
  ThinkRequest req;
  req.req_id = req_id;
  req.match_id = 1;
  req.state_epoch = 0;
  req.ply = st.ply;
  req.turn = st.turn;
  req.side = side;
  req.game_id = rules.meta().game_id;
  req.rows = rules.meta().rows;
  req.cols = rules.meta().cols;
  req.go_rules = rules.go_rules();
  req.move_history = rules.History();
  req.legal_moves = rules.LegalMoves();
  req.state_hash = st.state_hash_hex;
  req.clock_ms = clock_ms;
  req.opp_clock_ms = opp_clock_ms;
  req.inc_ms = inc_ms;
  req.state = rules.ExportWorkerState();
  return req;
}

// ============================================================================
// 1. Pure Protocol Parsing & Round-Trip Move-Translation Tests
// ============================================================================

void TestProtocolParsing() {
  CHECK_EQ(ParseEngineProtocol("ndjson", "chess"), EngineProtocol::kNdjson);
  CHECK_EQ(ParseEngineProtocol("NDJSON", "connect4"), EngineProtocol::kNdjson);
  CHECK_EQ(ParseEngineProtocol("uci", "chess"), EngineProtocol::kUci);
  CHECK_EQ(ParseEngineProtocol("tei", "tak"), EngineProtocol::kTei);
  CHECK_EQ(ParseEngineProtocol("hex-gtp", "hex11"), EngineProtocol::kHexGtp);
  CHECK_EQ(ParseEngineProtocol("othello-gtp", "othello"),
           EngineProtocol::kOthelloGtp);

  // Auto-mapping "gtp" by game_id.
  CHECK_EQ(ParseEngineProtocol("gtp", "go9"), EngineProtocol::kGtp);
  CHECK_EQ(ParseEngineProtocol("gtp", "go13"), EngineProtocol::kGtp);
  CHECK_EQ(ParseEngineProtocol("gtp", "go19"), EngineProtocol::kGtp);
  CHECK_EQ(ParseEngineProtocol("gtp", "hex9"), EngineProtocol::kHexGtp);
  CHECK_EQ(ParseEngineProtocol("gtp", "hex11"), EngineProtocol::kHexGtp);
  CHECK_EQ(ParseEngineProtocol("gtp", "othello"), EngineProtocol::kOthelloGtp);
  CHECK(!ParseEngineProtocol("gtp", "chess").has_value());
  CHECK(!ParseEngineProtocol("unknown", "chess").has_value());

  CHECK_EQ(ProtocolToString(EngineProtocol::kNdjson), "ndjson");
  CHECK_EQ(ProtocolToString(EngineProtocol::kUci), "uci");
  CHECK_EQ(ProtocolToString(EngineProtocol::kGtp), "gtp");
  CHECK_EQ(ProtocolToString(EngineProtocol::kHexGtp), "hex-gtp");
  CHECK_EQ(ProtocolToString(EngineProtocol::kTei), "tei");
  CHECK_EQ(ProtocolToString(EngineProtocol::kOthelloGtp), "othello-gtp");
}

void TestChessUciTranslation() {
  auto rules = CreateGameRules("chess");
  CHECK(rules != nullptr);
  if (!rules) return;

  // Verify every opening legal move round-trips cleanly with exact fl flags.
  const auto opening_legal = rules->LegalMoves();
  CHECK_EQ(opening_legal.size(), 20u);
  for (int32_t mv : opening_legal) {
    auto uci = ChessMoveIdToUci(mv);
    CHECK(uci.has_value());
    if (!uci.has_value()) continue;
    auto back = UciToChessMoveId(*uci, opening_legal);
    CHECK(back.has_value());
    if (back.has_value()) CHECK_EQ(*back, mv);
  }

  // e2e4 must carry exact double-pawn flag fl == 1.
  auto e2e4 = UciToChessMoveId("e2e4", opening_legal);
  CHECK(e2e4.has_value());
  if (e2e4.has_value()) {
    CHECK_EQ((*e2e4 >> 12) & 15, 1);
    CHECK_EQ(*ChessMoveIdToUci(*e2e4), "e2e4");
  }

  // Play a real game sequence covering: double pawn push, capture, castling O-O,
  // en-passant capture, and verify every legal move at each ply round-trips!
  const std::vector<std::string> seq = {
      "e2e4", "d7d5", "e4d5", "c7c5",  // d5x + c7-c5 enables EP d5xc6!
  };
  for (const auto& u : seq) {
    auto legal = rules->LegalMoves();
    auto mv = UciToChessMoveId(u, legal);
    CHECK(mv.has_value());
    if (!mv.has_value()) return;
    CHECK(rules->ApplyMove(*mv));
  }
  {
    const auto legal = rules->LegalMoves();
    auto ep = UciToChessMoveId("d5c6", legal);
    CHECK(ep.has_value());
    if (ep.has_value()) {
      CHECK_EQ((*ep >> 12) & 15, 5);  // MF_EP_CAPTURE == 5
    }
    for (int32_t mv : legal) {
      auto uci = ChessMoveIdToUci(mv);
      CHECK(uci.has_value());
      if (uci.has_value()) {
        auto back = UciToChessMoveId(*uci, legal);
        CHECK(back.has_value());
        if (back.has_value()) CHECK_EQ(*back, mv);
      }
    }
  }

  // Synthetic promotion flags 8..15 (quiet N/B/R/Q + capture N/B/R/Q).
  auto mk = [](int fr, int to, int fl) -> int32_t {
    return (fr & 63) | ((to & 63) << 6) | ((fl & 15) << 12);
  };
  const int e7 = 6 * 8 + 4;
  const int e8 = 7 * 8 + 4;
  const int d8 = 7 * 8 + 3;
  const std::vector<int32_t> promo_legals = {
      mk(e7, e8, 8),  mk(e7, e8, 9),  mk(e7, e8, 10), mk(e7, e8, 11),
      mk(e7, d8, 12), mk(e7, d8, 13), mk(e7, d8, 14), mk(e7, d8, 15),
      mk(4, 6, 2),    mk(4, 2, 3),    // White O-O & O-O-O
  };
  CHECK_EQ(UciToChessMoveId("e7e8n", promo_legals), mk(e7, e8, 8));
  CHECK_EQ(UciToChessMoveId("e7e8b", promo_legals), mk(e7, e8, 9));
  CHECK_EQ(UciToChessMoveId("e7e8r", promo_legals), mk(e7, e8, 10));
  CHECK_EQ(UciToChessMoveId("e7e8q", promo_legals), mk(e7, e8, 11));
  CHECK_EQ(UciToChessMoveId("e7d8n", promo_legals), mk(e7, d8, 12));
  CHECK_EQ(UciToChessMoveId("e7d8b", promo_legals), mk(e7, d8, 13));
  CHECK_EQ(UciToChessMoveId("e7d8r", promo_legals), mk(e7, d8, 14));
  CHECK_EQ(UciToChessMoveId("e7d8Q", promo_legals), mk(e7, d8, 15));
  CHECK_EQ(UciToChessMoveId("e1g1", promo_legals), mk(4, 6, 2));
  CHECK_EQ(UciToChessMoveId("e1c1", promo_legals), mk(4, 2, 3));

  // Reject malformed / illegal UCI moves.
  CHECK(!UciToChessMoveId("e2e5", opening_legal).has_value());
  CHECK(!UciToChessMoveId("0000", opening_legal).has_value());
  CHECK(!UciToChessMoveId("(none)", opening_legal).has_value());
  CHECK(!UciToChessMoveId("e7e8", promo_legals).has_value());
  CHECK(!UciToChessMoveId("e7e8x", promo_legals).has_value());
  CHECK(!ChessMoveIdToUci(0).has_value());
  CHECK(!ChessMoveIdToUci(mk(0, 1, 6)).has_value());
}

void TestGoGtpTranslation() {
  for (int sz : {9, 13, 19}) {
    const int pts = sz * sz;
    for (int mv = 0; mv <= pts; ++mv) {
      auto coord = GoMoveIdToGtpCoord(mv, sz);
      CHECK(coord.has_value());
      if (!coord.has_value()) continue;
      auto back = GtpCoordToGoMoveId(*coord, sz);
      CHECK(back.has_value());
      if (back.has_value()) CHECK_EQ(*back, mv);
    }
    CHECK(!GtpCoordToGoMoveId("I5", sz).has_value());
    CHECK(!GtpCoordToGoMoveId("i1", sz).has_value());
    CHECK(!GtpCoordToGoMoveId("A0", sz).has_value());
    CHECK(!GoMoveIdToGtpCoord(-1, sz).has_value());
    CHECK(!GoMoveIdToGtpCoord(pts + 1, sz).has_value());
  }

  // Exact spot checks: rank N = top (row 0), rank 1 = bottom (row N-1), skips I.
  CHECK_EQ(*GoMoveIdToGtpCoord(0, 9), "A9");
  CHECK_EQ(*GoMoveIdToGtpCoord(8, 9), "J9");
  CHECK_EQ(*GoMoveIdToGtpCoord(72, 9), "A1");
  CHECK_EQ(*GoMoveIdToGtpCoord(80, 9), "J1");
  CHECK_EQ(*GoMoveIdToGtpCoord(81, 9), "pass");
  CHECK_EQ(*GtpCoordToGoMoveId("PASS", 9), 81);
  CHECK_EQ(*GoMoveIdToGtpCoord(18, 19), "T19");
  CHECK_EQ(*GoMoveIdToGtpCoord(342, 19), "A1");
  CHECK_EQ(*GoMoveIdToGtpCoord(360, 19), "T1");
  CHECK_EQ(*GoMoveIdToGtpCoord(361, 19), "pass");
}

void TestHexGtpTranslation() {
  for (int sz : {9, 11}) {
    for (int mv = 0; mv < sz * sz; ++mv) {
      auto coord = HexMoveIdToGtp(mv, sz);
      CHECK(coord.has_value());
      if (!coord.has_value()) continue;
      auto back = HexGtpToMoveId(*coord, sz);
      CHECK(back.has_value());
      if (back.has_value()) CHECK_EQ(*back, mv);
    }
    CHECK_EQ(*HexMoveIdToGtp(-2, sz), "swap-pieces");
    CHECK_EQ(*HexGtpToMoveId("swap-pieces", sz), -2);
    CHECK_EQ(*HexGtpToMoveId("SWAP", sz), -2);
    CHECK(!HexMoveIdToGtp(-1, sz).has_value());
    CHECK(!HexMoveIdToGtp(sz * sz, sz).has_value());
  }

  // Exact geometry: row 0 = Row 1 North, col 0 = Col A West; 'i' IS valid in Hex!
  CHECK_EQ(*HexMoveIdToGtp(0, 9), "a1");
  CHECK_EQ(*HexMoveIdToGtp(8, 9), "i1");
  CHECK_EQ(*HexMoveIdToGtp(80, 9), "i9");
  CHECK_EQ(*HexMoveIdToGtp(120, 11), "k11");
  CHECK_EQ(*HexGtpToMoveId("I1", 9), 8);
  CHECK(!HexGtpToMoveId("j1", 9).has_value());
  CHECK(!HexGtpToMoveId("l1", 11).has_value());
}

void TestTakPtnTranslation() {
  // Exact placement coordinates: row 0 = Rank 5 top, col 0 = File a.
  CHECK_EQ(*PtnToTakMoveId("a5"), 0);
  CHECK_EQ(*PtnToTakMoveId("Fa5"), 0);
  CHECK_EQ(*TakMoveIdToPtn(0), "a5");
  CHECK_EQ(*PtnToTakMoveId("a1"), 20);
  CHECK_EQ(*TakMoveIdToPtn(20), "a1");
  CHECK_EQ(*PtnToTakMoveId("e1"), 24);
  CHECK_EQ(*PtnToTakMoveId("Sa1"), (20 | (1 << 16)));
  CHECK_EQ(*TakMoveIdToPtn(20 | (1 << 16)), "Sa1");
  CHECK_EQ(*PtnToTakMoveId("Ca1"), (20 | (2 << 16)));
  CHECK_EQ(*TakMoveIdToPtn(20 | (2 << 16)), "Ca1");

  // Slide variants and canonical round-trips.
  const auto s1 = PtnToTakMoveId("a1+");
  const auto s1_alt = PtnToTakMoveId("1a1+1");
  CHECK(s1.has_value() && s1_alt.has_value());
  if (s1 && s1_alt) {
    CHECK_EQ(*s1, *s1_alt);
    CHECK_EQ(*TakMoveIdToPtn(*s1), "a1+");
  }

  const auto s2 = PtnToTakMoveId("2a1+11");
  CHECK(s2.has_value());
  if (s2) CHECK_EQ(*TakMoveIdToPtn(*s2), "2a1+11");

  const auto s2_single = PtnToTakMoveId("2a1+");
  const auto s2_explicit = PtnToTakMoveId("2a1+2");
  CHECK(s2_single.has_value() && s2_explicit.has_value());
  if (s2_single && s2_explicit) {
    CHECK_EQ(*s2_single, *s2_explicit);
    CHECK_EQ(*TakMoveIdToPtn(*s2_single), "2a1+");
  }

  const auto s3 = PtnToTakMoveId("3b2>12*");  // optional '*' smash suffix
  CHECK(s3.has_value());
  if (s3) CHECK_EQ(*TakMoveIdToPtn(*s3), "3b2>12");

  // Invalid slides rejected cleanly.
  CHECK(!PtnToTakMoveId("a5+").has_value());       // off-board North
  CHECK(!PtnToTakMoveId("e1>").has_value());       // off-board East
  CHECK(!PtnToTakMoveId("2a4+11").has_value());    // 2 steps North from rank 4
  CHECK(!PtnToTakMoveId("3a1+11").has_value());    // drop sum != count
  CHECK(!PtnToTakMoveId("Xa1").has_value());       // unknown piece prefix

  // Real Tak rules integration: play opening swap + placements + stack moves
  // and verify EVERY legal move round-trips bit-for-bit!
  auto rules = CreateGameRules("tak");
  CHECK(rules != nullptr);
  if (!rules) return;

  const std::vector<std::string> setup = {
      "a1", "e5", "c3", "c2", "c3-",  // builds a 2-stack on c2
      "Sb2", "Cc4",
  };
  for (const auto& ptn : setup) {
    auto mv = PtnToTakMoveId(ptn);
    CHECK(mv.has_value());
    if (!mv) return;
    CHECK(rules->ApplyMove(*mv));
  }
  const auto legal = rules->LegalMoves();
  CHECK(!legal.empty());
  for (int32_t mv : legal) {
    auto ptn = TakMoveIdToPtn(mv);
    CHECK(ptn.has_value());
    if (!ptn) continue;
    auto back = PtnToTakMoveId(*ptn);
    CHECK(back.has_value());
    if (back) CHECK_EQ(*back, mv);
  }
}

void TestOthelloTranslation() {
  for (int mv = 0; mv < 64; ++mv) {
    auto coord = OthelloMoveIdToCoord(mv);
    CHECK(coord.has_value());
    if (!coord) continue;
    auto back = OthelloCoordToMoveId(*coord);
    CHECK(back.has_value());
    if (back) CHECK_EQ(*back, mv);
  }
  CHECK_EQ(*OthelloMoveIdToCoord(0), "a1");
  CHECK_EQ(*OthelloMoveIdToCoord(19), "d3");
  CHECK_EQ(*OthelloMoveIdToCoord(26), "c4");
  CHECK_EQ(*OthelloMoveIdToCoord(37), "f5");
  CHECK_EQ(*OthelloMoveIdToCoord(44), "e6");
  CHECK_EQ(*OthelloMoveIdToCoord(63), "h8");
  CHECK_EQ(*OthelloMoveIdToCoord(-1), "pass");
  CHECK_EQ(*OthelloCoordToMoveId("pass"), -1);
  CHECK_EQ(*OthelloCoordToMoveId("PS"), -1);
  CHECK(!OthelloMoveIdToCoord(-2).has_value());
  CHECK(!OthelloMoveIdToCoord(64).has_value());
  CHECK(!OthelloCoordToMoveId("i1").has_value());
  CHECK(!OthelloCoordToMoveId("a9").has_value());
}

// ============================================================================
// 2. Real Subprocess Runner Tests
// ============================================================================

void TestSubprocessRunner(const std::vector<std::string>& py_prefix) {
  // Echo + stderr capture + clean termination.
  {
    std::vector<std::string> argv = py_prefix;
    argv.push_back("-u");
    argv.push_back("-c");
    argv.push_back(
        "import sys\n"
        "sys.stderr.write('boot_err\\n'); sys.stderr.flush()\n"
        "for l in sys.stdin:\n"
        "  if l.strip() == 'quit': break\n"
        "  sys.stdout.write('echo:' + l); sys.stdout.flush()\n");

    Subprocess proc;
    std::string err;
    CHECK(proc.Start(argv, err));
    CHECK(proc.IsAlive());
    CHECK(proc.WriteLine("hello"));
    std::string line;
    CHECK_EQ(proc.ReadLine(line, 5000), ReadLineStatus::kOk);
    CHECK_EQ(line, "echo:hello");
    CHECK(proc.WriteLine("quit"));
    proc.Terminate(1000);
    CHECK(!proc.IsAlive());
    CHECK(proc.RecentStderr().find("boot_err") != std::string::npos);
  }

  // Timeout + cancellation + force kill without hanging.
  {
    std::vector<std::string> argv = py_prefix;
    argv.push_back("-u");
    argv.push_back("-c");
    argv.push_back("import time; time.sleep(30)");

    Subprocess proc;
    std::string err;
    CHECK(proc.Start(argv, err));

    std::string line;
    CHECK_EQ(proc.ReadLine(line, 80), ReadLineStatus::kTimeout);

    std::atomic<bool> cancel{false};
    std::thread canceller([&]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(60));
      cancel.store(true, std::memory_order_release);
      proc.NotifyCancel();
    });
    const auto t0 = std::chrono::steady_clock::now();
    CHECK_EQ(proc.ReadLine(line, 5000, &cancel), ReadLineStatus::kCancelled);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    canceller.join();
    CHECK(elapsed < 1500);

    const auto kill_t0 = std::chrono::steady_clock::now();
    proc.Terminate(50);
    const auto kill_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - kill_t0)
                             .count();
    CHECK(kill_ms < 2000);
    CHECK(!proc.IsAlive());
  }
}

// ============================================================================
// 3. End-to-End Protocol Adapter Subprocess Tests (All 6 Protocols)
// ============================================================================

void TestNdjsonAdapter(const std::vector<std::string>& py_prefix) {
  auto rules = CreateGameRules("connect4");
  CHECK(rules != nullptr);
  if (!rules) return;

  // Normal legal move.
  {
    EngineConfig cfg;
    cfg.protocol = EngineProtocol::kNdjson;
    cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_ndjson_bot.py");
    cfg.game_id = "connect4";
    cfg.rows = 6;
    cfg.cols = 7;
    cfg.move_timeout_ms = 5000;

    auto adapter = ProtocolAdapter::Create(EngineProtocol::kNdjson);
    std::string name, err;
    CHECK(adapter->Start(cfg, name, err));
    CHECK(adapter->IsAlive());

    std::atomic<bool> cancel{false};
    auto req = MakeRequestFromRules(*rules, 1, 1);
    auto res = adapter->Think(req, cancel);
    CHECK(res.ok);
    CHECK(!res.resign);
    CHECK(rules->IsLegalMove(res.move_id));
    CHECK_EQ(res.info, "mock");
    adapter->Quit();
    CHECK(!adapter->IsAlive());
  }

  // STRICT FAILURE: illegal move must NOT fall back to legalMoves[0].
  {
    EngineConfig cfg;
    cfg.protocol = EngineProtocol::kNdjson;
    cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_ndjson_bot.py", {"--illegal"});
    cfg.game_id = "connect4";
    cfg.move_timeout_ms = 5000;

    auto adapter = ProtocolAdapter::Create(EngineProtocol::kNdjson);
    std::string name, err;
    CHECK(adapter->Start(cfg, name, err));
    std::atomic<bool> cancel{false};
    auto res = adapter->Think(MakeRequestFromRules(*rules, 2, 1), cancel);
    CHECK(!res.ok);
    CHECK_EQ(res.error_code, "ILLEGAL_MOVE");
    adapter->Quit();
  }

  // STRICT FAILURE: crash on think.
  {
    EngineConfig cfg;
    cfg.protocol = EngineProtocol::kNdjson;
    cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_ndjson_bot.py", {"--crash"});
    cfg.game_id = "connect4";
    cfg.move_timeout_ms = 5000;

    auto adapter = ProtocolAdapter::Create(EngineProtocol::kNdjson);
    std::string name, err;
    CHECK(adapter->Start(cfg, name, err));
    std::atomic<bool> cancel{false};
    auto res = adapter->Think(MakeRequestFromRules(*rules, 3, 1), cancel);
    CHECK(!res.ok);
    CHECK_EQ(res.error_code, "ENGINE_CRASHED");
    adapter->Quit();
  }

  // STRICT FAILURE: timeout.
  {
    EngineConfig cfg;
    cfg.protocol = EngineProtocol::kNdjson;
    cfg.cmd_argv =
        BuildBotArgv(py_prefix, "mock_ndjson_bot.py", {"--delay-ms", "3000"});
    cfg.game_id = "connect4";
    cfg.move_timeout_ms = 120;

    auto adapter = ProtocolAdapter::Create(EngineProtocol::kNdjson);
    std::string name, err;
    CHECK(adapter->Start(cfg, name, err));
    std::atomic<bool> cancel{false};
    auto res = adapter->Think(MakeRequestFromRules(*rules, 4, 1), cancel);
    CHECK(!res.ok);
    CHECK_EQ(res.error_code, "ENGINE_TIMEOUT");
    adapter->Quit();
  }

  // STRICT FAILURE: cancel mid-think.
  {
    EngineConfig cfg;
    cfg.protocol = EngineProtocol::kNdjson;
    cfg.cmd_argv =
        BuildBotArgv(py_prefix, "mock_ndjson_bot.py", {"--delay-ms", "3000"});
    cfg.game_id = "connect4";
    cfg.move_timeout_ms = 5000;

    auto adapter = ProtocolAdapter::Create(EngineProtocol::kNdjson);
    std::string name, err;
    CHECK(adapter->Start(cfg, name, err));
    std::atomic<bool> cancel{false};
    std::thread canceller([&]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(80));
      cancel.store(true, std::memory_order_release);
      adapter->CancelActiveThink();
    });
    auto res = adapter->Think(MakeRequestFromRules(*rules, 5, 1), cancel);
    canceller.join();
    CHECK(!res.ok);
    CHECK_EQ(res.error_code, "THINK_CANCELLED");
    adapter->Quit();
  }

  // Resign support.
  {
    EngineConfig cfg;
    cfg.protocol = EngineProtocol::kNdjson;
    cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_ndjson_bot.py", {"--resign"});
    cfg.game_id = "connect4";
    cfg.move_timeout_ms = 5000;

    auto adapter = ProtocolAdapter::Create(EngineProtocol::kNdjson);
    std::string name, err;
    CHECK(adapter->Start(cfg, name, err));
    std::atomic<bool> cancel{false};
    auto res = adapter->Think(MakeRequestFromRules(*rules, 6, 1), cancel);
    CHECK(res.ok);
    CHECK(res.resign);
    adapter->Quit();
  }
}

void TestUciAdapter(const std::vector<std::string>& py_prefix) {
  auto rules = CreateGameRules("chess");
  CHECK(rules != nullptr);
  if (!rules) return;

  EngineConfig cfg;
  cfg.protocol = EngineProtocol::kUci;
  cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_uci_bot.py");
  cfg.game_id = "chess";
  cfg.rows = 8;
  cfg.cols = 8;
  cfg.move_timeout_ms = 5000;
  cfg.uci_options = {{"Threads", "1"}};

  auto adapter = ProtocolAdapter::Create(EngineProtocol::kUci);
  std::string name, err;
  CHECK(adapter->Start(cfg, name, err));
  CHECK_EQ(name, "MockUCI");

  std::atomic<bool> cancel{false};
  const std::vector<std::string> expected = {"e2e4", "e7e5", "g1f3", "b8c6",
                                             "f1b5", "a7a6", "e1g1"};
  for (size_t i = 0; i < expected.size(); ++i) {
    auto req = MakeRequestFromRules(*rules, i + 1, rules->Status().turn);
    auto res = adapter->Think(req, cancel);
    CHECK(res.ok);
    if (!res.ok) break;
    CHECK(!res.info.empty());
    auto uci = ChessMoveIdToUci(res.move_id);
    CHECK(uci.has_value());
    if (uci) CHECK_EQ(*uci, expected[i]);
    if (i < 2) {
      // Double pawn pushes must have exact fl == 1.
      CHECK_EQ((res.move_id >> 12) & 15, 1);
    }
    if (i == 6) {
      // Kingside castling e1g1 must have exact fl == 2 (MF_OO).
      CHECK_EQ((res.move_id >> 12) & 15, 2);
    }
    CHECK(rules->ApplyMove(res.move_id));
  }
  adapter->Quit();

  // Strict rejection of illegal UCI move.
  rules->Reset();
  cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_uci_bot.py", {"--move", "e2e5"});
  auto bad = ProtocolAdapter::Create(EngineProtocol::kUci);
  CHECK(bad->Start(cfg, name, err));
  auto bad_res = bad->Think(MakeRequestFromRules(*rules, 99, 1), cancel);
  CHECK(!bad_res.ok);
  CHECK_EQ(bad_res.error_code, "ILLEGAL_MOVE");
  bad->Quit();
}

void TestGoGtpAdapter(const std::vector<std::string>& py_prefix) {
  auto rules = CreateGameRules("go9", "japanese");
  CHECK(rules != nullptr);
  if (!rules) return;

  EngineConfig cfg;
  cfg.protocol = EngineProtocol::kGtp;
  cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_gtp_bot.py");
  cfg.game_id = "go9";
  cfg.rows = 9;
  cfg.cols = 9;
  cfg.go_rules = "japanese";
  cfg.move_timeout_ms = 5000;

  auto adapter = ProtocolAdapter::Create(EngineProtocol::kGtp);
  std::string name, err;
  CHECK(adapter->Start(cfg, name, err));
  CHECK_EQ(name, "MockGTP");

  std::atomic<bool> cancel{false};
  for (int ply = 0; ply < 4; ++ply) {
    auto req = MakeRequestFromRules(*rules, static_cast<uint64_t>(ply + 1),
                                    rules->Status().turn);
    auto res = adapter->Think(req, cancel);
    CHECK(res.ok);
    if (!res.ok) break;
    CHECK(rules->ApplyMove(res.move_id));
  }

  // Test takeback / desync recovery (rewind history to 1 move -> forces clear_board + replay).
  std::vector<int32_t> short_hist = {rules->History()[0].move_id};
  CHECK(rules->ReplayHistory(short_hist));
  auto res_after_tb =
      adapter->Think(MakeRequestFromRules(*rules, 10, rules->Status().turn),
                     cancel);
  CHECK(res_after_tb.ok);
  CHECK(rules->IsLegalMove(res_after_tb.move_id));
  adapter->Quit();

  // Pass support (--pass-after 0 -> returns pass = 81).
  rules->Reset("chinese");
  cfg.go_rules = "chinese";
  cfg.cmd_argv =
      BuildBotArgv(py_prefix, "mock_gtp_bot.py", {"--pass-after", "0"});
  auto pass_bot = ProtocolAdapter::Create(EngineProtocol::kGtp);
  CHECK(pass_bot->Start(cfg, name, err));
  auto pass_res = pass_bot->Think(MakeRequestFromRules(*rules, 1, 1), cancel);
  CHECK(pass_res.ok);
  CHECK_EQ(pass_res.move_id, 81);
  pass_bot->Quit();

  // Illegal move (already occupied vertex) strictly rejected.
  rules->Reset("chinese");
  auto c3 = GtpCoordToGoMoveId("C3", 9);
  CHECK(c3.has_value());
  CHECK(rules->ApplyMove(*c3));
  cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_gtp_bot.py", {"--move", "C3"});
  auto bad = ProtocolAdapter::Create(EngineProtocol::kGtp);
  CHECK(bad->Start(cfg, name, err));
  auto bad_res = bad->Think(MakeRequestFromRules(*rules, 2, 2), cancel);
  CHECK(!bad_res.ok);
  CHECK_EQ(bad_res.error_code, "ILLEGAL_MOVE");
  bad->Quit();
}

void TestHexGtpAdapter(const std::vector<std::string>& py_prefix) {
  auto rules = CreateGameRules("hex11");
  CHECK(rules != nullptr);
  if (!rules) return;

  EngineConfig cfg;
  cfg.protocol = EngineProtocol::kHexGtp;
  cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_hex_gtp_bot.py", {"--swap"});
  cfg.game_id = "hex11";
  cfg.rows = 11;
  cfg.cols = 11;
  cfg.move_timeout_ms = 5000;

  auto adapter = ProtocolAdapter::Create(EngineProtocol::kHexGtp);
  std::string name, err;
  CHECK(adapter->Start(cfg, name, err));
  CHECK_EQ(name, "MockHexGTP");

  std::atomic<bool> cancel{false};
  // Ply 0: normal stone placement.
  auto r0 = adapter->Think(MakeRequestFromRules(*rules, 1, 1), cancel);
  CHECK(r0.ok);
  CHECK(rules->ApplyMove(r0.move_id));

  // Ply 1: --swap emits swap-pieces -> move_id == -2!
  auto r1 = adapter->Think(MakeRequestFromRules(*rules, 2, 2), cancel);
  CHECK(r1.ok);
  CHECK_EQ(r1.move_id, -2);
  CHECK(rules->ApplyMove(r1.move_id));

  // Ply 2: normal move after pie swap.
  auto r2 = adapter->Think(MakeRequestFromRules(*rules, 3, 1), cancel);
  CHECK(r2.ok);
  CHECK(r2.move_id >= 0);
  CHECK(rules->ApplyMove(r2.move_id));
  adapter->Quit();

  // Strict rejection: swap-pieces on ply 0 is illegal!
  rules->Reset();
  cfg.cmd_argv =
      BuildBotArgv(py_prefix, "mock_hex_gtp_bot.py", {"--move", "swap-pieces"});
  auto bad = ProtocolAdapter::Create(EngineProtocol::kHexGtp);
  CHECK(bad->Start(cfg, name, err));
  auto bad_res = bad->Think(MakeRequestFromRules(*rules, 1, 1), cancel);
  CHECK(!bad_res.ok);
  CHECK_EQ(bad_res.error_code, "ILLEGAL_MOVE");
  bad->Quit();
}

void TestTakTeiAdapter(const std::vector<std::string>& py_prefix) {
  auto rules = CreateGameRules("tak");
  CHECK(rules != nullptr);
  if (!rules) return;

  EngineConfig cfg;
  cfg.protocol = EngineProtocol::kTei;
  cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_tei_bot.py");
  cfg.game_id = "tak";
  cfg.rows = 5;
  cfg.cols = 5;
  cfg.move_timeout_ms = 5000;

  auto adapter = ProtocolAdapter::Create(EngineProtocol::kTei);
  std::string name, err;
  CHECK(adapter->Start(cfg, name, err));
  CHECK_EQ(name, "MockTEI");

  std::atomic<bool> cancel{false};
  for (int ply = 0; ply < 4; ++ply) {
    auto req = MakeRequestFromRules(*rules, static_cast<uint64_t>(ply + 1),
                                    rules->Status().turn);
    auto res = adapter->Think(req, cancel);
    CHECK(res.ok);
    if (!res.ok) break;
    CHECK(rules->ApplyMove(res.move_id));
  }
  adapter->Quit();

  // Strict rejection: Capstone placement on ply 0 (opening swap allows flat only).
  rules->Reset();
  cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_tei_bot.py", {"--move", "Ca1"});
  auto bad = ProtocolAdapter::Create(EngineProtocol::kTei);
  CHECK(bad->Start(cfg, name, err));
  auto bad_res = bad->Think(MakeRequestFromRules(*rules, 1, 1), cancel);
  CHECK(!bad_res.ok);
  CHECK_EQ(bad_res.error_code, "ILLEGAL_MOVE");
  bad->Quit();
}

void TestOthelloGtpAdapter(const std::vector<std::string>& py_prefix) {
  auto rules = CreateGameRules("othello");
  CHECK(rules != nullptr);
  if (!rules) return;

  EngineConfig cfg;
  cfg.protocol = EngineProtocol::kOthelloGtp;
  cfg.cmd_argv = BuildBotArgv(py_prefix, "mock_othello_gtp_bot.py");
  cfg.game_id = "othello";
  cfg.rows = 8;
  cfg.cols = 8;
  cfg.move_timeout_ms = 5000;

  auto adapter = ProtocolAdapter::Create(EngineProtocol::kOthelloGtp);
  std::string name, err;
  CHECK(adapter->Start(cfg, name, err));
  CHECK_EQ(name, "MockOthelloGTP");

  std::atomic<bool> cancel{false};
  for (int ply = 0; ply < 6; ++ply) {
    auto req = MakeRequestFromRules(*rules, static_cast<uint64_t>(ply + 1),
                                    rules->Status().turn);
    auto res = adapter->Think(req, cancel);
    CHECK(res.ok);
    if (!res.ok) break;
    CHECK(rules->ApplyMove(res.move_id));
  }
  adapter->Quit();

  // Strict rejection: illegal corner a1 on ply 0.
  rules->Reset();
  cfg.cmd_argv =
      BuildBotArgv(py_prefix, "mock_othello_gtp_bot.py", {"--move", "a1"});
  auto bad = ProtocolAdapter::Create(EngineProtocol::kOthelloGtp);
  CHECK(bad->Start(cfg, name, err));
  auto bad_res = bad->Think(MakeRequestFromRules(*rules, 1, 1), cancel);
  CHECK(!bad_res.ok);
  CHECK_EQ(bad_res.error_code, "ILLEGAL_MOVE");
  bad->Quit();

  // Strict rejection: pass on ply 0 when legal moves exist.
  cfg.cmd_argv =
      BuildBotArgv(py_prefix, "mock_othello_gtp_bot.py", {"--move", "pass"});
  auto bad_pass = ProtocolAdapter::Create(EngineProtocol::kOthelloGtp);
  CHECK(bad_pass->Start(cfg, name, err));
  auto bad_pass_res =
      bad_pass->Think(MakeRequestFromRules(*rules, 2, 1), cancel);
  CHECK(!bad_pass_res.ok);
  CHECK_EQ(bad_pass_res.error_code, "ILLEGAL_MOVE");
  bad_pass->Quit();
}

}  // namespace

int main() {
  TestProtocolParsing();
  TestChessUciTranslation();
  TestGoGtpTranslation();
  TestHexGtpTranslation();
  TestTakPtnTranslation();
  TestOthelloTranslation();

  const auto py_prefix = FindPythonPrefix();
  CHECK(!py_prefix.empty());
  if (!py_prefix.empty()) {
    TestSubprocessRunner(py_prefix);
    TestNdjsonAdapter(py_prefix);
    TestUciAdapter(py_prefix);
    TestGoGtpAdapter(py_prefix);
    TestHexGtpAdapter(py_prefix);
    TestTakTeiAdapter(py_prefix);
    TestOthelloGtpAdapter(py_prefix);
  } else {
    std::cerr << "[FAIL] Python 3 executable not found in PATH\n";
  }

  if (g_failures == 0) {
    std::cout << "ALL protocol_adapters_test checks PASSED!\n";
    return 0;
  }
  std::cerr << g_failures << " check(s) FAILED.\n";
  return 1;
}
