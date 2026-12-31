#include "engine/net/bridge_protocols/protocol_adapter.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/net/bridge_protocols/subprocess.h"

namespace bp::bridge {

namespace {

constexpr int64_t kStartupTimeoutMs = 10000;
constexpr int64_t kSyncCmdTimeoutMs = 5000;
constexpr int64_t kStopDrainTimeoutMs = 250;

std::string_view TrimAscii(std::string_view s) {
  while (!s.empty() &&
         std::isspace(static_cast<unsigned char>(s.front())) != 0) {
    s.remove_prefix(1);
  }
  while (!s.empty() &&
         std::isspace(static_cast<unsigned char>(s.back())) != 0) {
    s.remove_suffix(1);
  }
  return s;
}

std::string ToLowerAscii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (char ch : s) {
    out.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  }
  return out;
}

std::string FirstToken(std::string_view s) {
  s = TrimAscii(s);
  size_t i = 0;
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) == 0) {
    ++i;
  }
  return std::string(s.substr(0, i));
}

std::string BasenameOf(std::string_view path) {
  const size_t pos = path.find_last_of("/\\");
  if (pos == std::string_view::npos) return std::string(path);
  return std::string(path.substr(pos + 1));
}

bool IsMoveInLegalList(int32_t move_id, const std::vector<int32_t>& legal) {
  return std::find(legal.begin(), legal.end(), move_id) != legal.end();
}

int64_t RemainingTimeoutMs(
    bool has_deadline,
    std::chrono::steady_clock::time_point deadline) {
  if (!has_deadline) return 0;
  const auto now = std::chrono::steady_clock::now();
  if (now >= deadline) return 1;
  const auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - now)
                        .count();
  return std::max<int64_t>(1, diff);
}

std::string AppendStderrSnippet(std::string base, const Subprocess& proc) {
  const std::string err = proc.RecentStderr();
  if (err.empty()) return base;
  if (err.size() > 300) {
    return base + " (stderr: ..." + err.substr(err.size() - 300) + ")";
  }
  return base + " (stderr: " + err + ")";
}

ThinkResult MakeError(std::string code, std::string msg) {
  ThinkResult r;
  r.ok = false;
  r.resign = false;
  r.error_code = std::move(code);
  r.error_message = std::move(msg);
  return r;
}

nlohmann::json HistoryToJson(const std::vector<MoveRecord>& history) {
  nlohmann::json arr = nlohmann::json::array();
  for (const auto& m : history) {
    arr.push_back({
        {"moveId", m.move_id},
        {"side", m.side},
        {"notation", m.notation},
    });
  }
  return arr;
}

bool JsonExtractInt32(const nlohmann::json& val, int32_t& out) {
  if (val.is_number_unsigned()) {
    const uint64_t u = val.get<uint64_t>();
    if (u > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
      return false;
    }
    out = static_cast<int32_t>(u);
    return true;
  }
  if (val.is_number_integer()) {
    const int64_t s = val.get<int64_t>();
    if (s < std::numeric_limits<int32_t>::min() ||
        s > std::numeric_limits<int32_t>::max()) {
      return false;
    }
    out = static_cast<int32_t>(s);
    return true;
  }
  return false;
}

bool JsonExtractUint64(const nlohmann::json& val, uint64_t& out) {
  if (val.is_number_unsigned()) {
    out = val.get<uint64_t>();
    return true;
  }
  if (val.is_number_integer()) {
    const int64_t s = val.get<int64_t>();
    if (s < 0) return false;
    out = static_cast<uint64_t>(s);
    return true;
  }
  return false;
}

int ResolveBoardSize(const std::string& game_id, int cfg_rows,
                     int default_size) {
  if (cfg_rows > 0) return cfg_rows;
  if (game_id == "go9" || game_id == "hex9") return 9;
  if (game_id == "go13") return 13;
  if (game_id == "go19") return 19;
  if (game_id == "hex11") return 11;
  if (game_id == "othello" || game_id == "chess") return 8;
  if (game_id == "tak" || game_id == "santorini") return 5;
  return default_size;
}

// ============================================================================
// 1. NDJSON Adapter (All 10 Games — BoardPack Bot Protocol v1)
// ============================================================================

class NdjsonAdapter final : public ProtocolAdapter {
 public:
  bool Start(const EngineConfig& cfg, std::string& out_engine_name,
             std::string& out_err) override {
    cfg_ = cfg;
    if (!proc_.Start(cfg.cmd_argv, out_err)) return false;
    out_engine_name = BasenameOf(cfg.cmd_argv[0]);
    if (!SendInit(cfg, out_err)) {
      proc_.Terminate();
      return false;
    }
    return true;
  }

  bool OnNewGame(const EngineConfig& cfg, std::string& out_err) override {
    cfg_ = cfg;
    if (!proc_.IsAlive()) {
      out_err = "NDJSON bot process is not alive";
      return false;
    }
    return SendInit(cfg, out_err);
  }

  bool SyncHistory(const std::vector<MoveRecord>& history,
                   std::string& out_err) override {
    if (!proc_.IsAlive()) {
      out_err = "NDJSON bot process is not alive";
      return false;
    }
    nlohmann::json msg = {
        {"type", "sync"},
        {"moveHistory", HistoryToJson(history)},
    };
    if (!proc_.WriteLine(msg.dump())) {
      out_err = "Failed to write NDJSON sync message";
      return false;
    }
    return true;
  }

  ThinkResult Think(const ThinkRequest& req,
                    std::atomic<bool>& cancel_flag) override {
    if (!proc_.IsAlive()) {
      return MakeError("ENGINE_NOT_STARTED",
                       AppendStderrSnippet("NDJSON engine is not running",
                                           proc_));
    }
    proc_.ClearCancel();

    const int rows = req.rows > 0 ? req.rows : cfg_.rows;
    const int cols = req.cols > 0 ? req.cols : cfg_.cols;
    const std::string& game_id =
        !req.game_id.empty() ? req.game_id : cfg_.game_id;
    const std::string& go_rules =
        !req.go_rules.empty() ? req.go_rules : cfg_.go_rules;

    nlohmann::json msg = {
        {"type", "think"},
        {"reqId", req.req_id},
        {"matchId", req.match_id},
        {"stateEpoch", req.state_epoch},
        {"ply", req.ply},
        {"turn", req.turn},
        {"side", req.side},
        {"gameId", game_id},
        {"rows", rows},
        {"cols", cols},
        {"moveHistory", HistoryToJson(req.move_history)},
        {"legalMoves", req.legal_moves},
        {"stateHash", req.state_hash},
        {"clockMs", req.clock_ms},
        {"opponentClockMs", req.opp_clock_ms},
        {"incMs", req.inc_ms},
        {"goRules", go_rules},
        {"state", req.state.is_null() ? nlohmann::json::object() : req.state},
    };

    if (!proc_.WriteLine(msg.dump())) {
      return MakeError("ENGINE_WRITE_ERROR",
                       AppendStderrSnippet("Failed to send NDJSON think",
                                           proc_));
    }

    const bool has_deadline = (cfg_.move_timeout_ms > 0);
    const auto deadline =
        has_deadline
            ? (std::chrono::steady_clock::now() +
               std::chrono::milliseconds(cfg_.move_timeout_ms))
            : std::chrono::steady_clock::time_point::max();

    std::string latest_info;
    for (;;) {
      if (cancel_flag.load(std::memory_order_acquire)) {
        return MakeError("THINK_CANCELLED", "NDJSON think cancelled");
      }
      if (has_deadline && std::chrono::steady_clock::now() >= deadline) {
        return MakeError("ENGINE_TIMEOUT", "NDJSON engine timed out");
      }

      std::string line;
      const ReadLineStatus st = proc_.ReadLine(
          line, RemainingTimeoutMs(has_deadline, deadline), &cancel_flag);
      if (st == ReadLineStatus::kCancelled) {
        return MakeError("THINK_CANCELLED", "NDJSON think cancelled");
      }
      if (st == ReadLineStatus::kTimeout) {
        return MakeError("ENGINE_TIMEOUT", "NDJSON engine timed out");
      }
      if (st == ReadLineStatus::kEof) {
        return MakeError("ENGINE_CRASHED",
                         AppendStderrSnippet(
                             "NDJSON engine exited unexpectedly during think",
                             proc_));
      }

      const std::string_view trimmed = TrimAscii(line);
      if (trimmed.empty()) continue;

      nlohmann::json obj = nlohmann::json::parse(trimmed, nullptr, false);
      if (obj.is_discarded() || !obj.is_object()) {
        return MakeError("ENGINE_PROTOCOL_ERROR",
                         "NDJSON engine emitted invalid JSON: " +
                             std::string(trimmed.substr(0, 120)));
      }

      const auto type_it = obj.find("type");
      if (type_it == obj.end() || !type_it->is_string()) {
        return MakeError("ENGINE_PROTOCOL_ERROR",
                         "NDJSON response missing string 'type'");
      }
      const std::string type = type_it->get<std::string>();

      if (type == "info" || type == "log") {
        const auto info_it = obj.find("info");
        if (info_it != obj.end() && info_it->is_string()) {
          latest_info = info_it->get<std::string>();
        } else {
          const auto msg_it = obj.find("message");
          if (msg_it != obj.end() && msg_it->is_string()) {
            latest_info = msg_it->get<std::string>();
          }
        }
        continue;
      }

      // Check reqId if present: ignore stale replies from earlier cancelled reqs.
      const auto req_it = obj.find("reqId");
      if (req_it != obj.end() && !req_it->is_null()) {
        uint64_t resp_req = 0;
        if (!JsonExtractUint64(*req_it, resp_req)) {
          return MakeError("ENGINE_PROTOCOL_ERROR",
                           "NDJSON response has non-integer reqId");
        }
        if (resp_req != req.req_id) {
          if (resp_req < req.req_id) continue;  // stale reply from earlier turn
          return MakeError("ENGINE_PROTOCOL_ERROR",
                           "NDJSON response reqId mismatch");
        }
      }

      if (type == "resign") {
        ThinkResult res;
        res.ok = true;
        res.resign = true;
        const auto info_it = obj.find("info");
        if (info_it != obj.end() && info_it->is_string()) {
          res.info = info_it->get<std::string>();
        } else {
          res.info = latest_info;
        }
        return res;
      }

      if (type == "error") {
        std::string err_msg = "NDJSON engine reported error";
        const auto m_it = obj.find("message");
        if (m_it != obj.end() && m_it->is_string()) {
          err_msg = m_it->get<std::string>();
        }
        return MakeError("ENGINE_PROTOCOL_ERROR", err_msg);
      }

      if (type == "move") {
        const auto mv_it = obj.find("moveId");
        int32_t move_id = 0;
        if (mv_it == obj.end() || !JsonExtractInt32(*mv_it, move_id)) {
          return MakeError("ENGINE_PROTOCOL_ERROR",
                           "NDJSON move response missing integer moveId");
        }
        if (!IsMoveInLegalList(move_id, req.legal_moves)) {
          return MakeError("ILLEGAL_MOVE",
                           "NDJSON engine emitted illegal moveId " +
                               std::to_string(move_id));
        }
        ThinkResult res;
        res.ok = true;
        res.resign = false;
        res.move_id = move_id;
        const auto info_it = obj.find("info");
        if (info_it != obj.end() && info_it->is_string()) {
          res.info = info_it->get<std::string>();
        } else {
          res.info = latest_info;
        }
        return res;
      }

      return MakeError("ENGINE_PROTOCOL_ERROR",
                       "NDJSON engine emitted unknown type: " + type);
    }
  }

  void CancelActiveThink() override { proc_.NotifyCancel(); }

  void Quit() override {
    if (proc_.IsAlive()) {
      proc_.WriteLine(R"({"type":"quit"})");
    }
    proc_.Terminate(200);
  }

  bool IsAlive() const override { return proc_.IsAlive(); }

 private:
  bool SendInit(const EngineConfig& cfg, std::string& out_err) {
    int rows = cfg.rows;
    int cols = cfg.cols;
    bool unsigned_moves = false;
    if (auto meta = LookupGameMeta(cfg.game_id); meta.has_value()) {
      if (rows <= 0) rows = meta->rows;
      if (cols <= 0) cols = meta->cols;
      unsigned_moves = meta->unsigned_moves;
    }
    nlohmann::json init_msg = {
        {"type", "init"},
        {"protocolVersion", 1},
        {"gameId", cfg.game_id},
        {"rows", rows},
        {"cols", cols},
        {"side", cfg.side},
        {"unsignedMoves", unsigned_moves},
        {"goRules", cfg.go_rules},
    };
    if (!proc_.WriteLine(init_msg.dump())) {
      out_err = "Failed to send NDJSON init message";
      return false;
    }
    return true;
  }

  EngineConfig cfg_;
  Subprocess proc_;
};

// ============================================================================
// 2. Shared UCI / TEI Base Adapter
// ============================================================================

class UciStyleAdapter : public ProtocolAdapter {
 public:
  bool Start(const EngineConfig& cfg, std::string& out_engine_name,
             std::string& out_err) override {
    if (!ValidateGameId(cfg.game_id, out_err)) return false;
    cfg_ = cfg;
    needs_resync_ = false;
    thinking_.store(false, std::memory_order_release);

    if (!proc_.Start(cfg.cmd_argv, out_err)) return false;

    out_engine_name = BasenameOf(cfg.cmd_argv[0]);
    if (!proc_.WriteLine(InitCommand())) {
      out_err = "Failed to send " + std::string(InitCommand());
      proc_.Terminate();
      return false;
    }

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(kStartupTimeoutMs);
    bool got_ok = false;
    while (!got_ok) {
      std::string line;
      const ReadLineStatus st =
          proc_.ReadLine(line, RemainingTimeoutMs(true, deadline));
      if (st != ReadLineStatus::kOk) {
        out_err = AppendStderrSnippet(
            "Timed out or exited waiting for " + std::string(InitOkToken()),
            proc_);
        proc_.Terminate();
        return false;
      }
      const std::string_view t = TrimAscii(line);
      if (t == InitOkToken()) {
        got_ok = true;
      } else if (t.rfind("id name ", 0) == 0) {
        const std::string_view nm = TrimAscii(t.substr(8));
        if (!nm.empty()) out_engine_name = std::string(nm);
      }
    }

    for (const auto& [k, v] : cfg.uci_options) {
      if (k.empty()) continue;
      if (!proc_.WriteLine("setoption name " + k + " value " + v)) {
        out_err = "Failed to write setoption " + k;
        proc_.Terminate();
        return false;
      }
    }

    if (!WaitReady(kStartupTimeoutMs, out_err)) {
      proc_.Terminate();
      return false;
    }

    if (!OnNewGame(cfg, out_err)) {
      proc_.Terminate();
      return false;
    }
    return true;
  }

  bool OnNewGame(const EngineConfig& cfg, std::string& out_err) override {
    if (!ValidateGameId(cfg.game_id, out_err)) return false;
    cfg_ = cfg;
    if (!proc_.IsAlive()) {
      out_err = "Engine process is not alive";
      return false;
    }
    if (!proc_.WriteLine(NewGameCommand(cfg))) {
      out_err = "Failed to send newgame command";
      return false;
    }
    needs_resync_ = false;
    return WaitReady(kStartupTimeoutMs, out_err);
  }

  bool SyncHistory(const std::vector<MoveRecord>& history,
                   std::string& out_err) override {
    for (const auto& m : history) {
      if (!MoveIdToWire(m.move_id).has_value()) {
        out_err = "History contains unencodable moveId " +
                  std::to_string(m.move_id);
        return false;
      }
    }
    return true;
  }

  ThinkResult Think(const ThinkRequest& req,
                    std::atomic<bool>& cancel_flag) override {
    if (!proc_.IsAlive()) {
      return MakeError("ENGINE_NOT_STARTED",
                       AppendStderrSnippet("Engine is not running", proc_));
    }
    proc_.ClearCancel();

    if (needs_resync_) {
      std::string err;
      if (!WaitReady(kSyncCmdTimeoutMs, err)) {
        return MakeError("ENGINE_CRASHED", err);
      }
      needs_resync_ = false;
    }

    std::string pos_cmd = "position startpos";
    if (!req.move_history.empty()) {
      pos_cmd += " moves";
      for (const auto& m : req.move_history) {
        auto wire = MoveIdToWire(m.move_id);
        if (!wire.has_value()) {
          return MakeError("ENGINE_PROTOCOL_ERROR",
                           "Unable to encode history moveId " +
                               std::to_string(m.move_id));
        }
        pos_cmd.push_back(' ');
        pos_cmd += *wire;
      }
    }

    if (!proc_.WriteLine(pos_cmd)) {
      return MakeError("ENGINE_WRITE_ERROR",
                       AppendStderrSnippet("Failed to send position", proc_));
    }

    const std::string go_cmd = BuildGoCommand(req);
    thinking_.store(true, std::memory_order_release);
    if (!proc_.WriteLine(go_cmd)) {
      thinking_.store(false, std::memory_order_release);
      return MakeError("ENGINE_WRITE_ERROR",
                       AppendStderrSnippet("Failed to send go", proc_));
    }

    const bool has_deadline = (cfg_.move_timeout_ms > 0);
    const auto deadline =
        has_deadline
            ? (std::chrono::steady_clock::now() +
               std::chrono::milliseconds(cfg_.move_timeout_ms))
            : std::chrono::steady_clock::time_point::max();

    std::string latest_info;
    for (;;) {
      if (cancel_flag.load(std::memory_order_acquire)) {
        StopAndDrain();
        return MakeError("THINK_CANCELLED", "Engine think cancelled");
      }
      if (has_deadline && std::chrono::steady_clock::now() >= deadline) {
        StopAndDrain();
        return MakeError("ENGINE_TIMEOUT", "Engine timed out waiting for bestmove");
      }

      std::string line;
      const ReadLineStatus st = proc_.ReadLine(
          line, RemainingTimeoutMs(has_deadline, deadline), &cancel_flag);
      if (st == ReadLineStatus::kCancelled) {
        StopAndDrain();
        return MakeError("THINK_CANCELLED", "Engine think cancelled");
      }
      if (st == ReadLineStatus::kTimeout) {
        StopAndDrain();
        return MakeError("ENGINE_TIMEOUT", "Engine timed out waiting for bestmove");
      }
      if (st == ReadLineStatus::kEof) {
        thinking_.store(false, std::memory_order_release);
        return MakeError("ENGINE_CRASHED",
                         AppendStderrSnippet(
                             "Engine exited unexpectedly while thinking",
                             proc_));
      }

      const std::string_view t = TrimAscii(line);
      if (t.empty()) continue;

      if (t.rfind("info ", 0) == 0 || t == "info") {
        latest_info = std::string(t);
        continue;
      }

      if (t.rfind("bestmove", 0) == 0 &&
          (t.size() == 8 ||
           std::isspace(static_cast<unsigned char>(t[8])) != 0)) {
        thinking_.store(false, std::memory_order_release);
        const std::string tok = FirstToken(t.substr(8));
        if (tok.empty() || tok == "(none)" || tok == "0000" || tok == "none") {
          return MakeError("ILLEGAL_MOVE",
                           "Engine emitted empty/null bestmove '" + tok + "'");
        }
        if (ToLowerAscii(tok) == "resign") {
          ThinkResult res;
          res.ok = true;
          res.resign = true;
          res.info = latest_info;
          return res;
        }
        auto parsed = WireToMoveId(tok, req.legal_moves);
        if (!parsed.has_value() ||
            !IsMoveInLegalList(*parsed, req.legal_moves)) {
          return MakeError("ILLEGAL_MOVE",
                           "Engine emitted illegal move '" + tok + "'");
        }
        ThinkResult res;
        res.ok = true;
        res.resign = false;
        res.move_id = *parsed;
        res.info = latest_info;
        return res;
      }
    }
  }

  void CancelActiveThink() override {
    if (thinking_.load(std::memory_order_acquire)) {
      proc_.WriteLine("stop");
    }
    proc_.NotifyCancel();
  }

  void Quit() override {
    if (proc_.IsAlive()) {
      proc_.WriteLine("quit");
    }
    proc_.Terminate(250);
  }

  bool IsAlive() const override { return proc_.IsAlive(); }

 protected:
  virtual bool ValidateGameId(std::string_view game_id,
                              std::string& out_err) const = 0;
  virtual std::string_view InitCommand() const = 0;
  virtual std::string_view InitOkToken() const = 0;
  virtual std::string NewGameCommand(const EngineConfig& cfg) const = 0;
  virtual std::optional<std::string> MoveIdToWire(int32_t move_id) const = 0;
  virtual std::optional<int32_t> WireToMoveId(
      std::string_view wire, const std::vector<int32_t>& legal_moves) const = 0;

  std::string BuildGoCommand(const ThinkRequest& req) const {
    if (req.clock_ms > 0) {
      const int64_t opp =
          req.opp_clock_ms > 0 ? req.opp_clock_ms : req.clock_ms;
      const int64_t wtime = (req.turn == 1) ? req.clock_ms : opp;
      const int64_t btime = (req.turn == 2) ? req.clock_ms : opp;
      const int64_t inc = std::max<int64_t>(0, req.inc_ms);
      return "go wtime " + std::to_string(wtime) + " btime " +
             std::to_string(btime) + " winc " + std::to_string(inc) +
             " binc " + std::to_string(inc);
    }
    int64_t movetime = 2000;
    if (cfg_.move_timeout_ms > 0) {
      movetime = std::max<int64_t>(50, (cfg_.move_timeout_ms * 4) / 5);
    }
    return "go movetime " + std::to_string(movetime);
  }

 private:
  bool WaitReady(int64_t timeout_ms, std::string& out_err) {
    proc_.ClearCancel();
    if (!proc_.WriteLine("isready")) {
      out_err = "Failed to send isready";
      return false;
    }
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    for (;;) {
      std::string line;
      const ReadLineStatus st =
          proc_.ReadLine(line, RemainingTimeoutMs(true, deadline));
      if (st != ReadLineStatus::kOk) {
        out_err = AppendStderrSnippet("Engine failed waiting for readyok",
                                      proc_);
        return false;
      }
      if (TrimAscii(line) == "readyok") return true;
    }
  }

  void StopAndDrain() {
    thinking_.store(false, std::memory_order_release);
    proc_.WriteLine("stop");
    proc_.ClearCancel();
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(kStopDrainTimeoutMs);
    for (;;) {
      std::string line;
      const ReadLineStatus st =
          proc_.ReadLine(line, RemainingTimeoutMs(true, deadline));
      if (st != ReadLineStatus::kOk) {
        needs_resync_ = true;
        return;
      }
      const std::string_view t = TrimAscii(line);
      if (t.rfind("bestmove", 0) == 0) {
        return;
      }
    }
  }

  EngineConfig cfg_;
  Subprocess proc_;
  std::atomic<bool> thinking_{false};
  bool needs_resync_ = false;
};

class ChessUciAdapter final : public UciStyleAdapter {
 protected:
  bool ValidateGameId(std::string_view game_id,
                      std::string& out_err) const override {
    if (!game_id.empty() && game_id != "chess") {
      out_err = "UCI protocol only supports chess, got '" +
                std::string(game_id) + "'";
      return false;
    }
    return true;
  }
  std::string_view InitCommand() const override { return "uci"; }
  std::string_view InitOkToken() const override { return "uciok"; }
  std::string NewGameCommand(const EngineConfig&) const override {
    return "ucinewgame";
  }
  std::optional<std::string> MoveIdToWire(int32_t move_id) const override {
    return ChessMoveIdToUci(move_id);
  }
  std::optional<int32_t> WireToMoveId(
      std::string_view wire,
      const std::vector<int32_t>& legal_moves) const override {
    return UciToChessMoveId(wire, legal_moves);
  }
};

class TakTeiAdapter final : public UciStyleAdapter {
 protected:
  bool ValidateGameId(std::string_view game_id,
                      std::string& out_err) const override {
    if (!game_id.empty() && game_id != "tak") {
      out_err = "TEI protocol only supports tak, got '" + std::string(game_id) +
                "'";
      return false;
    }
    return true;
  }
  std::string_view InitCommand() const override { return "tei"; }
  std::string_view InitOkToken() const override { return "teiok"; }
  std::string NewGameCommand(const EngineConfig& cfg) const override {
    const int sz = ResolveBoardSize(cfg.game_id, cfg.rows, 5);
    return "teinewgame " + std::to_string(sz);
  }
  std::optional<std::string> MoveIdToWire(int32_t move_id) const override {
    return TakMoveIdToPtn(move_id);
  }
  std::optional<int32_t> WireToMoveId(
      std::string_view wire, const std::vector<int32_t>&) const override {
    return PtnToTakMoveId(wire);
  }
};

// ============================================================================
// 3. Shared GTP v2 Base Adapter (Go, Hex, Othello)
// ============================================================================

struct GtpResponse {
  bool transport_ok = false;
  ReadLineStatus status = ReadLineStatus::kOk;
  bool command_ok = false;  // true for '=', false for '?'
  std::string body;
};

class GtpBaseAdapter : public ProtocolAdapter {
 public:
  bool Start(const EngineConfig& cfg, std::string& out_engine_name,
             std::string& out_err) override {
    if (!ValidateGameId(cfg.game_id, out_err)) return false;
    cfg_ = cfg;
    board_size_ = ResolveBoardSize(cfg.game_id, cfg.rows, DefaultBoardSize());
    synced_history_.clear();
    board_dirty_ = false;
    time_settings_sent_ = false;

    if (!proc_.Start(cfg.cmd_argv, out_err)) return false;

    out_engine_name = BasenameOf(cfg.cmd_argv[0]);
    const GtpResponse name_resp =
        SendGtp("name", kStartupTimeoutMs, nullptr);
    if (!name_resp.transport_ok) {
      out_err = AppendStderrSnippet("GTP engine failed responding to 'name'",
                                    proc_);
      proc_.Terminate();
      return false;
    }
    if (name_resp.command_ok && !TrimAscii(name_resp.body).empty()) {
      out_engine_name = std::string(TrimAscii(name_resp.body));
    }

    if (!OnNewGame(cfg, out_err)) {
      proc_.Terminate();
      return false;
    }
    return true;
  }

  bool OnNewGame(const EngineConfig& cfg, std::string& out_err) override {
    if (!ValidateGameId(cfg.game_id, out_err)) return false;
    cfg_ = cfg;
    board_size_ = ResolveBoardSize(cfg.game_id, cfg.rows, DefaultBoardSize());
    if (!proc_.IsAlive()) {
      out_err = "GTP engine is not alive";
      return false;
    }
    if (!ResetEngineBoard(out_err)) return false;
    synced_history_.clear();
    board_dirty_ = false;
    time_settings_sent_ = false;
    return true;
  }

  bool SyncHistory(const std::vector<MoveRecord>& history,
                   std::string& out_err) override {
    if (!proc_.IsAlive()) {
      out_err = "GTP engine is not alive";
      return false;
    }

    bool is_prefix = !board_dirty_ && synced_history_.size() <= history.size();
    if (is_prefix) {
      for (size_t i = 0; i < synced_history_.size(); ++i) {
        if (synced_history_[i].move_id != history[i].move_id ||
            synced_history_[i].side != history[i].side) {
          is_prefix = false;
          break;
        }
      }
    }

    if (!is_prefix) {
      if (!ResetEngineBoard(out_err)) return false;
      synced_history_.clear();
      board_dirty_ = false;
    }

    for (size_t i = synced_history_.size(); i < history.size(); ++i) {
      const auto& m = history[i];
      auto coord = MoveIdToCoord(m.move_id);
      if (!coord.has_value()) {
        board_dirty_ = true;
        out_err = "Cannot encode history moveId " + std::to_string(m.move_id);
        return false;
      }
      const std::string cmd =
          "play " + std::string(ColorForSide(m.side)) + " " + *coord;
      const GtpResponse resp = SendGtp(cmd, kSyncCmdTimeoutMs, nullptr);
      if (!resp.transport_ok || !resp.command_ok) {
        board_dirty_ = true;
        out_err = AppendStderrSnippet(
            "GTP '" + cmd + "' failed: " + resp.body, proc_);
        return false;
      }
      synced_history_.push_back(m);
    }
    return true;
  }

  ThinkResult Think(const ThinkRequest& req,
                    std::atomic<bool>& cancel_flag) override {
    if (!proc_.IsAlive()) {
      return MakeError("ENGINE_NOT_STARTED",
                       AppendStderrSnippet("GTP engine is not running", proc_));
    }
    proc_.ClearCancel();

    // Update board size / game-specific rules if changed dynamically.
    const int req_size =
        req.rows > 0 ? req.rows : ResolveBoardSize(req.game_id, 0, board_size_);
    if (req_size > 0 && req_size != board_size_) {
      EngineConfig next = cfg_;
      next.rows = req_size;
      next.cols = req_size;
      if (!req.go_rules.empty()) next.go_rules = req.go_rules;
      std::string err;
      if (!OnNewGame(next, err)) {
        return MakeError("ENGINE_PROTOCOL_ERROR", err);
      }
    }

    std::string pre_err;
    if (!BeforeSync(req, pre_err)) {
      return MakeError("ENGINE_PROTOCOL_ERROR", pre_err);
    }

    std::string sync_err;
    if (!SyncHistory(req.move_history, sync_err)) {
      return MakeError("ENGINE_PROTOCOL_ERROR", sync_err);
    }

    SendTimeControl(req);

    const std::string cmd =
        "genmove " + std::string(ColorForSide(req.turn));
    const GtpResponse resp = SendGtp(cmd, cfg_.move_timeout_ms, &cancel_flag);
    if (!resp.transport_ok) {
      board_dirty_ = true;
      if (resp.status == ReadLineStatus::kCancelled) {
        return MakeError("THINK_CANCELLED", "GTP genmove cancelled");
      }
      if (resp.status == ReadLineStatus::kTimeout) {
        return MakeError("ENGINE_TIMEOUT", "GTP genmove timed out");
      }
      return MakeError("ENGINE_CRASHED",
                       AppendStderrSnippet(
                           "GTP engine exited unexpectedly during genmove",
                           proc_));
    }
    if (!resp.command_ok) {
      board_dirty_ = true;
      return MakeError("ENGINE_PROTOCOL_ERROR",
                       "GTP genmove returned error: " + resp.body);
    }

    const std::string tok = FirstToken(resp.body);
    if (tok.empty()) {
      board_dirty_ = true;
      return MakeError("ENGINE_PROTOCOL_ERROR", "GTP genmove returned empty");
    }
    if (ToLowerAscii(tok) == "resign") {
      ThinkResult res;
      res.ok = true;
      res.resign = true;
      return res;
    }

    auto mv = CoordToMoveId(tok);
    if (!mv.has_value() || !IsMoveInLegalList(*mv, req.legal_moves)) {
      board_dirty_ = true;
      return MakeError("ILLEGAL_MOVE",
                       "GTP engine emitted illegal move '" + tok + "'");
    }

    // GTP genmove plays the move onto the engine's internal board.
    MoveRecord played;
    played.move_id = *mv;
    played.side = req.turn;
    synced_history_.push_back(std::move(played));

    ThinkResult res;
    res.ok = true;
    res.resign = false;
    res.move_id = *mv;
    return res;
  }

  void CancelActiveThink() override { proc_.NotifyCancel(); }

  void Quit() override {
    if (proc_.IsAlive()) {
      proc_.WriteLine("quit");
    }
    proc_.Terminate(250);
  }

  bool IsAlive() const override { return proc_.IsAlive(); }

 protected:
  virtual bool ValidateGameId(std::string_view game_id,
                              std::string& out_err) const = 0;
  virtual int DefaultBoardSize() const = 0;
  virtual std::string_view ColorForSide(int side) const = 0;
  virtual std::optional<std::string> MoveIdToCoord(int32_t move_id) const = 0;
  virtual std::optional<int32_t> CoordToMoveId(std::string_view coord) const = 0;
  virtual bool ResetEngineBoard(std::string& out_err) = 0;
  virtual bool BeforeSync(const ThinkRequest&, std::string&) { return true; }
  virtual void SendTimeControl(const ThinkRequest&) {}

  GtpResponse SendGtp(std::string_view cmd, int64_t timeout_ms,
                      const std::atomic<bool>* cancel_flag) {
    GtpResponse out;
    if (!proc_.WriteLine(cmd)) {
      out.transport_ok = false;
      out.status = ReadLineStatus::kEof;
      out.body = "write failed";
      return out;
    }

    const bool has_deadline = (timeout_ms > 0);
    const auto deadline =
        has_deadline
            ? (std::chrono::steady_clock::now() +
               std::chrono::milliseconds(timeout_ms))
            : std::chrono::steady_clock::time_point::max();

    bool saw_header = false;
    for (;;) {
      if (cancel_flag != nullptr &&
          cancel_flag->load(std::memory_order_acquire)) {
        out.transport_ok = false;
        out.status = ReadLineStatus::kCancelled;
        return out;
      }
      if (has_deadline && std::chrono::steady_clock::now() >= deadline) {
        out.transport_ok = false;
        out.status = ReadLineStatus::kTimeout;
        return out;
      }

      std::string line;
      const ReadLineStatus st = proc_.ReadLine(
          line, RemainingTimeoutMs(has_deadline, deadline), cancel_flag);
      if (st != ReadLineStatus::kOk) {
        out.transport_ok = false;
        out.status = st;
        return out;
      }

      if (!saw_header) {
        const std::string_view t = TrimAscii(line);
        if (t.empty()) continue;
        if (t[0] != '=' && t[0] != '?') {
          // Ignore unexpected non-GTP banner/log lines before '=' / '?'.
          continue;
        }
        saw_header = true;
        out.command_ok = (t[0] == '=');
        size_t pos = 1;
        while (pos < t.size() &&
               std::isdigit(static_cast<unsigned char>(t[pos])) != 0) {
          ++pos;
        }
        if (pos < t.size() &&
            std::isspace(static_cast<unsigned char>(t[pos])) != 0) {
          ++pos;
        }
        out.body = std::string(t.substr(pos));
        continue;
      }

      // GTP responses terminate on the first empty line.
      if (TrimAscii(line).empty()) {
        out.transport_ok = true;
        out.status = ReadLineStatus::kOk;
        return out;
      }
      if (!out.body.empty()) out.body.push_back('\n');
      out.body += line;
    }
  }

  EngineConfig cfg_;
  Subprocess proc_;
  int board_size_ = 9;
  std::vector<MoveRecord> synced_history_;
  bool board_dirty_ = false;
  bool time_settings_sent_ = false;
};

// ============================================================================
// 4. Go 9x9 / 13x13 / 19x19 GTP Adapter
// ============================================================================

class GoGtpAdapter final : public GtpBaseAdapter {
 protected:
  bool ValidateGameId(std::string_view game_id,
                      std::string& out_err) const override {
    if (!game_id.empty() && game_id != "go9" && game_id != "go13" &&
        game_id != "go19") {
      out_err = "Go GTP only supports go9/go13/go19, got '" +
                std::string(game_id) + "'";
      return false;
    }
    return true;
  }

  int DefaultBoardSize() const override { return 9; }

  std::string_view ColorForSide(int side) const override {
    return side == 1 ? "B" : "W";
  }

  std::optional<std::string> MoveIdToCoord(int32_t move_id) const override {
    return GoMoveIdToGtpCoord(move_id, board_size_);
  }

  std::optional<int32_t> CoordToMoveId(std::string_view coord) const override {
    return GtpCoordToGoMoveId(coord, board_size_);
  }

  bool ResetEngineBoard(std::string& out_err) override {
    const GtpResponse bs = SendGtp(
        "boardsize " + std::to_string(board_size_), kStartupTimeoutMs, nullptr);
    if (!bs.transport_ok || !bs.command_ok) {
      out_err = "Go GTP 'boardsize' failed: " + bs.body;
      return false;
    }
    const GtpResponse cb = SendGtp("clear_board", kStartupTimeoutMs, nullptr);
    if (!cb.transport_ok || !cb.command_ok) {
      out_err = "Go GTP 'clear_board' failed: " + cb.body;
      return false;
    }
    active_go_rules_ = cfg_.go_rules.empty() ? "chinese" : cfg_.go_rules;
    return ApplyRulesAndKomi(active_go_rules_, out_err);
  }

  bool BeforeSync(const ThinkRequest& req, std::string& out_err) override {
    if (!req.go_rules.empty() && req.go_rules != active_go_rules_) {
      active_go_rules_ = req.go_rules;
      return ApplyRulesAndKomi(active_go_rules_, out_err);
    }
    return true;
  }

  void SendTimeControl(const ThinkRequest& req) override {
    if (req.clock_ms <= 0) return;
    const int64_t my_sec = std::max<int64_t>(1, req.clock_ms / 1000);
    const int64_t opp_sec = std::max<int64_t>(
        1, (req.opp_clock_ms > 0 ? req.opp_clock_ms : req.clock_ms) / 1000);
    const int64_t inc_sec = std::max<int64_t>(0, req.inc_ms / 1000);

    if (!time_settings_sent_) {
      const std::string ts =
          inc_sec > 0
              ? ("time_settings " + std::to_string(my_sec) + " " +
                 std::to_string(inc_sec) + " 1")
              : ("time_settings " + std::to_string(my_sec) + " 0 0");
      (void)SendGtp(ts, kSyncCmdTimeoutMs, nullptr);
      time_settings_sent_ = true;
    }
    const int64_t b_sec = (req.turn == 1) ? my_sec : opp_sec;
    const int64_t w_sec = (req.turn == 2) ? my_sec : opp_sec;
    (void)SendGtp("time_left B " + std::to_string(b_sec) + " 0",
                  kSyncCmdTimeoutMs, nullptr);
    (void)SendGtp("time_left W " + std::to_string(w_sec) + " 0",
                  kSyncCmdTimeoutMs, nullptr);
  }

 private:
  bool ApplyRulesAndKomi(const std::string& rules, std::string& out_err) {
    const bool is_jp = (ToLowerAscii(rules) == "japanese");
    const std::string komi = is_jp ? "6.5" : "7.5";
    const GtpResponse kr =
        SendGtp("komi " + komi, kStartupTimeoutMs, nullptr);
    if (!kr.transport_ok || !kr.command_ok) {
      out_err = "Go GTP 'komi " + komi + "' failed: " + kr.body;
      return false;
    }
    // Best-effort kgs-rules (ignore '?' unknown command cleanly).
    const GtpResponse rr = SendGtp(
        std::string("kgs-rules ") + (is_jp ? "japanese" : "chinese"),
        kSyncCmdTimeoutMs, nullptr);
    if (!rr.transport_ok) {
      out_err = "Go GTP engine exited on kgs-rules";
      return false;
    }
    return true;
  }

  std::string active_go_rules_ = "chinese";
};

// ============================================================================
// 5. Hex 9x9 / 11x11 GTP Adapter
// ============================================================================

class HexGtpAdapter final : public GtpBaseAdapter {
 protected:
  bool ValidateGameId(std::string_view game_id,
                      std::string& out_err) const override {
    if (!game_id.empty() && game_id != "hex9" && game_id != "hex11") {
      out_err = "Hex GTP only supports hex9/hex11, got '" +
                std::string(game_id) + "'";
      return false;
    }
    return true;
  }

  int DefaultBoardSize() const override { return 11; }

  std::string_view ColorForSide(int side) const override {
    return side == 1 ? "black" : "white";
  }

  std::optional<std::string> MoveIdToCoord(int32_t move_id) const override {
    return HexMoveIdToGtp(move_id, board_size_);
  }

  std::optional<int32_t> CoordToMoveId(std::string_view coord) const override {
    return HexGtpToMoveId(coord, board_size_);
  }

  bool ResetEngineBoard(std::string& out_err) override {
    const GtpResponse bs = SendGtp(
        "boardsize " + std::to_string(board_size_), kStartupTimeoutMs, nullptr);
    if (!bs.transport_ok || !bs.command_ok) {
      out_err = "Hex GTP 'boardsize' failed: " + bs.body;
      return false;
    }
    const GtpResponse cb = SendGtp("clear_board", kStartupTimeoutMs, nullptr);
    if (!cb.transport_ok || !cb.command_ok) {
      out_err = "Hex GTP 'clear_board' failed: " + cb.body;
      return false;
    }
    return true;
  }
};

// ============================================================================
// 6. Othello 8x8 GTP / Edax-compatible Adapter
// ============================================================================

class OthelloGtpAdapter final : public GtpBaseAdapter {
 protected:
  bool ValidateGameId(std::string_view game_id,
                      std::string& out_err) const override {
    if (!game_id.empty() && game_id != "othello") {
      out_err = "Othello GTP only supports othello, got '" +
                std::string(game_id) + "'";
      return false;
    }
    return true;
  }

  int DefaultBoardSize() const override { return 8; }

  std::string_view ColorForSide(int side) const override {
    return side == 1 ? "black" : "white";
  }

  std::optional<std::string> MoveIdToCoord(int32_t move_id) const override {
    return OthelloMoveIdToCoord(move_id);
  }

  std::optional<int32_t> CoordToMoveId(std::string_view coord) const override {
    return OthelloCoordToMoveId(coord);
  }

  bool ResetEngineBoard(std::string& out_err) override {
    // Best-effort boardsize 8 (ignore '?' if Edax/wrapper doesn't implement it).
    const GtpResponse bs = SendGtp("boardsize 8", kStartupTimeoutMs, nullptr);
    if (!bs.transport_ok) {
      out_err = "Othello GTP engine exited on boardsize 8";
      return false;
    }
    const GtpResponse cb = SendGtp("clear_board", kStartupTimeoutMs, nullptr);
    if (!cb.transport_ok || !cb.command_ok) {
      out_err = "Othello GTP 'clear_board' failed: " + cb.body;
      return false;
    }
    return true;
  }
};

}  // namespace

std::unique_ptr<ProtocolAdapter> ProtocolAdapter::Create(
    EngineProtocol protocol) {
  switch (protocol) {
    case EngineProtocol::kNdjson:
      return std::make_unique<NdjsonAdapter>();
    case EngineProtocol::kUci:
      return std::make_unique<ChessUciAdapter>();
    case EngineProtocol::kGtp:
      return std::make_unique<GoGtpAdapter>();
    case EngineProtocol::kHexGtp:
      return std::make_unique<HexGtpAdapter>();
    case EngineProtocol::kTei:
      return std::make_unique<TakTeiAdapter>();
    case EngineProtocol::kOthelloGtp:
      return std::make_unique<OthelloGtpAdapter>();
  }
  return nullptr;
}

}  // namespace bp::bridge
