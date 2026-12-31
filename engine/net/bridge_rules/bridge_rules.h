#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <nlohmann/json.hpp>

namespace bp::bridge {

struct GameMeta {
  std::string game_id;
  int rows = 0;
  int cols = 0;
  bool unsigned_moves = false;
  bool has_go_rules = false;
};

struct MoveRecord {
  int32_t move_id = 0;
  int side = 1;
  std::string notation;
};

struct GameStatus {
  bool terminal = false;
  int winner = 0; /* 0=draw/ongoing, 1=P1, 2=P2 */
  int turn = 1;   /* 1 or 2 */
  int ply = 0;
  bool auto_pass = false;
  std::string state_hash_hex; /* 16-char lowercase hex matching WASM wasm_game_hash */
  std::string score_text;
};

class GameRulesEngine {
 public:
  virtual ~GameRulesEngine() = default;
  virtual const GameMeta& meta() const = 0;
  virtual std::string go_rules() const = 0;  // "chinese", "japanese", or ""
  virtual void Reset(std::string_view go_rules = "") = 0;
  virtual GameStatus Status() const = 0;
  virtual std::vector<int32_t> LegalMoves() const = 0;
  virtual bool IsLegalMove(int32_t move_id) const = 0;
  virtual bool ApplyMove(int32_t move_id, std::string* out_notation = nullptr) = 0;
  virtual bool ReplayHistory(const std::vector<int32_t>& moves) = 0;
  virtual std::string FormatMove(int32_t move_id) const = 0;
  virtual nlohmann::json ExportWorkerState() const = 0;
  virtual const std::vector<MoveRecord>& History() const = 0;
};

std::optional<GameMeta> LookupGameMeta(std::string_view game_id);
std::unique_ptr<GameRulesEngine> CreateGameRules(
    std::string_view game_id, std::string_view go_rules = "chinese");

}  // namespace bp::bridge
