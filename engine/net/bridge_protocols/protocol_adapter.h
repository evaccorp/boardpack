#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "engine/net/bridge_rules/bridge_rules.h"

namespace bp::bridge {

enum class EngineProtocol {
  kNdjson,
  kUci,
  kGtp,
  kHexGtp,
  kTei,
  kOthelloGtp,
};

// Parses protocol names: "ndjson", "uci", "gtp" (auto-maps to kGtp for go*,
// kHexGtp for hex*, kOthelloGtp for othello), "hex-gtp", "tei", "othello-gtp".
std::optional<EngineProtocol> ParseEngineProtocol(std::string_view name,
                                                  std::string_view game_id);

std::string ProtocolToString(EngineProtocol p);

struct ThinkRequest {
  uint64_t req_id = 0;
  uint64_t match_id = 1;
  uint64_t state_epoch = 0;
  int ply = 0;
  int turn = 1;
  int side = 1;
  std::string game_id;
  int rows = 0;
  int cols = 0;
  std::string go_rules;
  std::vector<MoveRecord> move_history;
  std::vector<int32_t> legal_moves;
  std::string state_hash;
  int64_t clock_ms = 0;
  int64_t opp_clock_ms = 0;
  int64_t inc_ms = 0;
  nlohmann::json state;
};

struct ThinkResult {
  bool ok = false;
  bool resign = false;
  int32_t move_id = 0;
  std::string info;
  std::string error_code;
  std::string error_message;
};

struct EngineConfig {
  EngineProtocol protocol = EngineProtocol::kNdjson;
  std::vector<std::string> cmd_argv;
  std::string game_id;
  int rows = 0;
  int cols = 0;
  int side = 1;
  std::string go_rules = "chinese";
  int64_t move_timeout_ms = 0;
  std::vector<std::pair<std::string, std::string>> uci_options;
};

class ProtocolAdapter {
 public:
  static std::unique_ptr<ProtocolAdapter> Create(EngineProtocol protocol);
  virtual ~ProtocolAdapter() = default;

  virtual bool Start(const EngineConfig& cfg, std::string& out_engine_name,
                     std::string& out_err) = 0;
  virtual bool OnNewGame(const EngineConfig& cfg, std::string& out_err) = 0;
  virtual bool SyncHistory(const std::vector<MoveRecord>& history,
                           std::string& out_err) = 0;
  virtual ThinkResult Think(const ThinkRequest& req,
                            std::atomic<bool>& cancel_flag) = 0;
  virtual void CancelActiveThink() = 0;
  virtual void Quit() = 0;
  virtual bool IsAlive() const = 0;
};

// Pure bidirectional move-translation helpers (strictly validated).

// Chess 8x8 <-> UCI ("e2e4", "e7e8q", "e1g1", ...).
// UciToChessMoveId matches against legal_moves to recover exact BoardPack fl
// flags (double pawn push, castling, capture, en passant, promotions).
std::optional<std::string> ChessMoveIdToUci(int32_t move_id);
std::optional<int32_t> UciToChessMoveId(
    std::string_view uci, const std::vector<int32_t>& legal_moves);

// Go 9x9 / 13x13 / 19x19 <-> GTP ("A1".."T19" skipping 'I', "pass").
// Rank 1 = bottom (row = N - 1), Rank N = top (row = 0), pass = N * N.
std::optional<std::string> GoMoveIdToGtpCoord(int32_t move_id, int board_size);
std::optional<int32_t> GtpCoordToGoMoveId(std::string_view coord,
                                          int board_size);

// Hex 9x9 / 11x11 <-> Hex GTP ("a1".."k11" including 'i', "swap-pieces"/"swap" <-> -2).
// Row 0 = Row 1 North, Col 0 = Col A West -> a1 = (0, 0) = 0.
std::optional<std::string> HexMoveIdToGtp(int32_t move_id, int board_size);
std::optional<int32_t> HexGtpToMoveId(std::string_view coord, int board_size);

// Tak 5x5 <-> TEI / PTN ("a1", "Fa1", "Sa1", "Ca1", "a1+", "2a1+11", "3b2>12", ...).
// Row 0 = Rank 5 top, Col 0 = File a -> sq = row * 5 + col.
std::optional<std::string> TakMoveIdToPtn(int32_t move_id);
std::optional<int32_t> PtnToTakMoveId(std::string_view ptn);

// Othello 8x8 <-> Othello GTP ("a1".."h8", "pass"/"ps" <-> -1).
// Row 0 = Rank 1 top, Col 0 = File a left -> a1 = 0, h8 = 63.
std::optional<std::string> OthelloMoveIdToCoord(int32_t move_id);
std::optional<int32_t> OthelloCoordToMoveId(std::string_view coord);

}  // namespace bp::bridge
