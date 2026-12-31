#include "engine/net/bridge_protocols/protocol_adapter.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>

namespace bp::bridge {

namespace {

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

bool ParsePositiveInt(std::string_view s, int& out) {
  if (s.empty() || s.size() > 3 || s[0] == '0') return false;
  int v = 0;
  for (char ch : s) {
    if (ch < '0' || ch > '9') return false;
    v = v * 10 + (ch - '0');
  }
  out = v;
  return true;
}

constexpr char kGoCols[] = "ABCDEFGHJKLMNOPQRST";  // 19 columns, skipping 'I'
constexpr int kTakN = 5;
constexpr int kTakDr[4] = {-1, 0, 1, 0};  // N, E, S, W
constexpr int kTakDc[4] = {0, 1, 0, -1};
constexpr char kTakDirs[4] = {'+', '>', '-', '<'};

}  // namespace

std::optional<EngineProtocol> ParseEngineProtocol(std::string_view name,
                                                  std::string_view game_id) {
  const std::string p = ToLowerAscii(TrimAscii(name));
  const std::string g = ToLowerAscii(TrimAscii(game_id));

  if (p == "ndjson") return EngineProtocol::kNdjson;
  if (p == "uci") return EngineProtocol::kUci;
  if (p == "tei") return EngineProtocol::kTei;
  if (p == "hex-gtp" || p == "hex_gtp" || p == "hexgtp") {
    return EngineProtocol::kHexGtp;
  }
  if (p == "othello-gtp" || p == "othello_gtp" || p == "othellogtp") {
    return EngineProtocol::kOthelloGtp;
  }
  if (p == "gtp") {
    if (g.rfind("hex", 0) == 0) return EngineProtocol::kHexGtp;
    if (g == "othello") return EngineProtocol::kOthelloGtp;
    if (g.empty() || g.rfind("go", 0) == 0) return EngineProtocol::kGtp;
    return std::nullopt;
  }
  return std::nullopt;
}

std::string ProtocolToString(EngineProtocol p) {
  switch (p) {
    case EngineProtocol::kNdjson:
      return "ndjson";
    case EngineProtocol::kUci:
      return "uci";
    case EngineProtocol::kGtp:
      return "gtp";
    case EngineProtocol::kHexGtp:
      return "hex-gtp";
    case EngineProtocol::kTei:
      return "tei";
    case EngineProtocol::kOthelloGtp:
      return "othello-gtp";
  }
  return "ndjson";
}

// ============================================================================
// Chess 8x8 <-> UCI
// ============================================================================

std::optional<std::string> ChessMoveIdToUci(int32_t move_id) {
  if (move_id <= 0 || move_id > 0xFFFF) return std::nullopt;
  const uint32_t u = static_cast<uint32_t>(move_id);
  const int fr = static_cast<int>(u & 63u);
  const int to = static_cast<int>((u >> 6) & 63u);
  const uint32_t fl = (u >> 12) & 15u;
  if (fr == to) return std::nullopt;
  // Valid flags: 0..5, 8..15 (6 and 7 are unused in BoardPack chess).
  if (fl == 6u || fl == 7u) return std::nullopt;

  std::string out;
  out.reserve(5);
  out.push_back(static_cast<char>('a' + (fr & 7)));
  out.push_back(static_cast<char>('1' + (fr >> 3)));
  out.push_back(static_cast<char>('a' + (to & 7)));
  out.push_back(static_cast<char>('1' + (to >> 3)));
  if ((fl & 8u) != 0u) {
    static constexpr char kPromo[4] = {'n', 'b', 'r', 'q'};
    out.push_back(kPromo[fl & 3u]);
  }
  return out;
}

std::optional<int32_t> UciToChessMoveId(
    std::string_view uci, const std::vector<int32_t>& legal_moves) {
  const std::string s = ToLowerAscii(TrimAscii(uci));
  if (s.size() != 4 && s.size() != 5) return std::nullopt;
  if (s[0] < 'a' || s[0] > 'h' || s[1] < '1' || s[1] > '8' || s[2] < 'a' ||
      s[2] > 'h' || s[3] < '1' || s[3] > '8') {
    return std::nullopt;
  }

  const int fr = ((s[1] - '1') << 3) | (s[0] - 'a');
  const int to = ((s[3] - '1') << 3) | (s[2] - 'a');
  if (fr == to) return std::nullopt;

  int promo_idx = -1;
  if (s.size() == 5) {
    switch (s[4]) {
      case 'n':
        promo_idx = 0;
        break;
      case 'b':
        promo_idx = 1;
        break;
      case 'r':
        promo_idx = 2;
        break;
      case 'q':
        promo_idx = 3;
        break;
      default:
        return std::nullopt;
    }
  }

  for (int32_t mv : legal_moves) {
    if (mv <= 0 || mv > 0xFFFF) continue;
    const uint32_t u = static_cast<uint32_t>(mv);
    const int mfr = static_cast<int>(u & 63u);
    const int mto = static_cast<int>((u >> 6) & 63u);
    const uint32_t fl = (u >> 12) & 15u;
    if (mfr != fr || mto != to) continue;
    const bool is_promo = (fl & 8u) != 0u;
    if (promo_idx < 0) {
      if (!is_promo) return mv;
    } else {
      if (is_promo && static_cast<int>(fl & 3u) == promo_idx) return mv;
    }
  }
  return std::nullopt;
}

// ============================================================================
// Go 9x9 / 13x13 / 19x19 <-> GTP
// ============================================================================

std::optional<std::string> GoMoveIdToGtpCoord(int32_t move_id, int board_size) {
  if (board_size < 1 || board_size > 19) return std::nullopt;
  const int pts = board_size * board_size;
  if (move_id == pts) return std::string("pass");
  if (move_id < 0 || move_id > pts) return std::nullopt;
  const int r = move_id / board_size;
  const int c = move_id % board_size;
  std::string out;
  out.push_back(kGoCols[c]);
  out += std::to_string(board_size - r);
  return out;
}

std::optional<int32_t> GtpCoordToGoMoveId(std::string_view coord,
                                          int board_size) {
  if (board_size < 1 || board_size > 19) return std::nullopt;
  const std::string_view t = TrimAscii(coord);
  if (t.empty()) return std::nullopt;
  const std::string low = ToLowerAscii(t);
  if (low == "pass") return board_size * board_size;
  if (low.size() < 2 || low.size() > 3) return std::nullopt;

  const char col_upper =
      static_cast<char>(std::toupper(static_cast<unsigned char>(low[0])));
  if (col_upper == 'I') return std::nullopt;
  int col = -1;
  for (int i = 0; i < board_size; ++i) {
    if (kGoCols[i] == col_upper) {
      col = i;
      break;
    }
  }
  if (col < 0) return std::nullopt;

  int rank = 0;
  if (!ParsePositiveInt(std::string_view(low).substr(1), rank)) {
    return std::nullopt;
  }
  if (rank < 1 || rank > board_size) return std::nullopt;
  const int row = board_size - rank;
  return row * board_size + col;
}

// ============================================================================
// Hex 9x9 / 11x11 <-> Hex GTP
// ============================================================================

std::optional<std::string> HexMoveIdToGtp(int32_t move_id, int board_size) {
  if (board_size < 1 || board_size > 19) return std::nullopt;
  if (move_id == -2) return std::string("swap-pieces");
  if (move_id < 0 || move_id >= board_size * board_size) return std::nullopt;
  const int r = move_id / board_size;
  const int c = move_id % board_size;
  std::string out;
  out.push_back(static_cast<char>('a' + c));
  out += std::to_string(r + 1);
  return out;
}

std::optional<int32_t> HexGtpToMoveId(std::string_view coord, int board_size) {
  if (board_size < 1 || board_size > 19) return std::nullopt;
  const std::string low = ToLowerAscii(TrimAscii(coord));
  if (low.empty()) return std::nullopt;
  if (low == "swap-pieces" || low == "swap" || low == "swap-sides") return -2;
  if (low.size() < 2 || low.size() > 3) return std::nullopt;

  const int col = low[0] - 'a';
  if (col < 0 || col >= board_size) return std::nullopt;
  int row_1based = 0;
  if (!ParsePositiveInt(std::string_view(low).substr(1), row_1based)) {
    return std::nullopt;
  }
  if (row_1based < 1 || row_1based > board_size) return std::nullopt;
  const int row = row_1based - 1;
  return row * board_size + col;
}

// ============================================================================
// Tak 5x5 <-> TEI / PTN
// ============================================================================

std::optional<std::string> TakMoveIdToPtn(int32_t move_id) {
  if (move_id < 0) return std::nullopt;
  const uint32_t u = static_cast<uint32_t>(move_id);
  const bool is_slide = ((u >> 24) & 1u) != 0u;

  auto sq_name = [](int sq) -> std::string {
    std::string s;
    s.push_back(static_cast<char>('a' + (sq % kTakN)));
    s.push_back(static_cast<char>('0' + (kTakN - (sq / kTakN))));
    return s;
  };

  if (!is_slide) {
    if ((u & ~0x0003001Fu) != 0u) return std::nullopt;
    const int sq = static_cast<int>(u & 31u);
    const uint32_t pt = (u >> 16) & 3u;
    if (sq < 0 || sq >= kTakN * kTakN || pt > 2u) return std::nullopt;
    std::string out;
    if (pt == 1u) out.push_back('S');
    if (pt == 2u) out.push_back('C');
    out += sq_name(sq);
    return out;
  }

  if ((u & ~0x013FFFFFu) != 0u) return std::nullopt;
  const int fr = static_cast<int>(u & 31u);
  const int dir = static_cast<int>((u >> 5) & 3u);
  const int cnt = static_cast<int>((u >> 7) & 7u);
  const uint32_t dmask = (u >> 10) & 0xFFFu;
  if (fr < 0 || fr >= kTakN * kTakN || cnt < 1 || cnt > kTakN) {
    return std::nullopt;
  }

  int drops[4] = {0, 0, 0, 0};
  int steps = 0;
  int rem = cnt;
  int r = fr / kTakN;
  int c = fr % kTakN;
  for (; steps < 4 && rem > 0; ++steps) {
    const int d = static_cast<int>((dmask >> (steps * 3)) & 7u);
    if (d <= 0 || d > rem) return std::nullopt;
    r += kTakDr[dir];
    c += kTakDc[dir];
    if (r < 0 || r >= kTakN || c < 0 || c >= kTakN) return std::nullopt;
    drops[steps] = d;
    rem -= d;
  }
  if (rem != 0) return std::nullopt;
  if (steps < 4 && (dmask >> (steps * 3)) != 0u) return std::nullopt;

  std::string out;
  if (cnt > 1) out.push_back(static_cast<char>('0' + cnt));
  out += sq_name(fr);
  out.push_back(kTakDirs[dir]);
  if (steps > 1) {
    for (int i = 0; i < steps; ++i) {
      out.push_back(static_cast<char>('0' + drops[i]));
    }
  }
  return out;
}

std::optional<int32_t> PtnToTakMoveId(std::string_view ptn) {
  std::string_view s = TrimAscii(ptn);
  if (s.size() < 2) return std::nullopt;

  // Strip optional PTN annotation suffixes ('*' flatten, '\'' / '"' / '?' / '!').
  while (!s.empty() && (s.back() == '*' || s.back() == '\'' || s.back() == '"' ||
                        s.back() == '!' || s.back() == '?')) {
    s.remove_suffix(1);
  }
  if (s.size() < 2) return std::nullopt;

  auto parse_sq = [](char file_ch, char rank_ch) -> int {
    const char f =
        static_cast<char>(std::tolower(static_cast<unsigned char>(file_ch)));
    if (f < 'a' || f >= static_cast<char>('a' + kTakN)) return -1;
    if (rank_ch < '1' || rank_ch > static_cast<char>('0' + kTakN)) return -1;
    const int col = f - 'a';
    const int rank = rank_ch - '0';
    const int row = kTakN - rank;
    return row * kTakN + col;
  };

  // Detect whether this is a slide (contains '+', '-', '>', '<').
  size_t dir_pos = s.find_first_of("+><-");
  if (dir_pos == std::string_view::npos) {
    // Placement: "[F|S|C]<file><rank>"
    uint32_t pt = 0u;
    size_t pos = 0;
    if (s.size() == 3) {
      const char p =
          static_cast<char>(std::toupper(static_cast<unsigned char>(s[0])));
      if (p == 'F') {
        pt = 0u;
      } else if (p == 'S') {
        pt = 1u;
      } else if (p == 'C') {
        pt = 2u;
      } else {
        return std::nullopt;
      }
      pos = 1;
    } else if (s.size() != 2) {
      return std::nullopt;
    }
    const int sq = parse_sq(s[pos], s[pos + 1]);
    if (sq < 0) return std::nullopt;
    const uint32_t mv = (static_cast<uint32_t>(sq) & 31u) | ((pt & 3u) << 16);
    return static_cast<int32_t>(mv);
  }

  // Slide: "[count]<file><rank><dir>[drops][optional F|S|C]"
  if (dir_pos < 2 || dir_pos > 3) return std::nullopt;
  int cnt = 1;
  size_t sq_pos = 0;
  if (dir_pos == 3) {
    if (s[0] < '1' || s[0] > static_cast<char>('0' + kTakN)) {
      return std::nullopt;
    }
    cnt = s[0] - '0';
    sq_pos = 1;
  }

  const int fr = parse_sq(s[sq_pos], s[sq_pos + 1]);
  if (fr < 0) return std::nullopt;

  int dir = -1;
  switch (s[dir_pos]) {
    case '+':
      dir = 0;
      break;
    case '>':
      dir = 1;
      break;
    case '-':
      dir = 2;
      break;
    case '<':
      dir = 3;
      break;
    default:
      return std::nullopt;
  }

  std::string_view tail = s.substr(dir_pos + 1);
  // Some PTN/TEI engines append optional piece type ('F'/'S'/'C') at the end.
  if (!tail.empty()) {
    const char last =
        static_cast<char>(std::toupper(static_cast<unsigned char>(tail.back())));
    if (last == 'F' || last == 'S' || last == 'C') {
      tail.remove_suffix(1);
    }
  }

  int drops[4] = {0, 0, 0, 0};
  int steps = 0;
  if (tail.empty()) {
    drops[0] = cnt;
    steps = 1;
  } else {
    if (tail.size() > 4) return std::nullopt;
    int sum = 0;
    for (char ch : tail) {
      if (ch < '1' || ch > static_cast<char>('0' + kTakN)) return std::nullopt;
      const int d = ch - '0';
      drops[steps++] = d;
      sum += d;
    }
    if (sum != cnt) return std::nullopt;
  }

  // Verify slide stays within 5x5 board bounds.
  int r = fr / kTakN;
  int c = fr % kTakN;
  uint32_t dmask = 0u;
  for (int i = 0; i < steps; ++i) {
    r += kTakDr[dir];
    c += kTakDc[dir];
    if (r < 0 || r >= kTakN || c < 0 || c >= kTakN) return std::nullopt;
    dmask |= (static_cast<uint32_t>(drops[i]) & 7u) << (i * 3);
  }

  const uint32_t mv = (1u << 24) | (static_cast<uint32_t>(fr) & 31u) |
                      ((static_cast<uint32_t>(dir) & 3u) << 5) |
                      ((static_cast<uint32_t>(cnt) & 7u) << 7) |
                      ((dmask & 0xFFFu) << 10);
  return static_cast<int32_t>(mv);
}

// ============================================================================
// Othello 8x8 <-> Othello GTP
// ============================================================================

std::optional<std::string> OthelloMoveIdToCoord(int32_t move_id) {
  if (move_id == -1) return std::string("pass");
  if (move_id < 0 || move_id >= 64) return std::nullopt;
  std::string out;
  out.push_back(static_cast<char>('a' + (move_id & 7)));
  out.push_back(static_cast<char>('1' + (move_id >> 3)));
  return out;
}

std::optional<int32_t> OthelloCoordToMoveId(std::string_view coord) {
  const std::string low = ToLowerAscii(TrimAscii(coord));
  if (low.empty()) return std::nullopt;
  if (low == "pass" || low == "ps") return -1;
  if (low.size() != 2) return std::nullopt;
  if (low[0] < 'a' || low[0] > 'h' || low[1] < '1' || low[1] > '8') {
    return std::nullopt;
  }
  const int col = low[0] - 'a';
  const int row = low[1] - '1';
  return row * 8 + col;
}

}  // namespace bp::bridge
