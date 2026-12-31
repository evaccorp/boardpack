#include "engine/net/bridge_rules/rules_shims.h"
#include "engine/net/bridge_rules/rules_c_common.h"

#define HEX_N 9
#define HEX_CELLS 81
#define HEX_EDGE_TOP (HEX_CELLS + 0)
#define HEX_EDGE_BOT (HEX_CELLS + 1)
#define HEX_EDGE_LEFT (HEX_CELLS + 2)
#define HEX_EDGE_RIGHT (HEX_CELLS + 3)
#define HEX_EDGE_NONE (HEX_CELLS + 4)
#define HEX_SWAP_MOVE (-2)

static const int kDr[6] = {-1, -1, 0, +1, +1, 0};
static const int kDc[6] = {0, +1, +1, 0, -1, -1};

static uint8_t g_hex_neigh[HEX_CELLS][6];
static uint8_t g_hex_trans[HEX_CELLS];
static uint64_t g_hex_zob[3][HEX_CELLS];
static uint64_t g_hex_zturn;
static int g_hex_inited = 0;

void bp_rule_hex9_init_tables(void) {
  if (g_hex_inited) return;
  for (int r = 0; r < HEX_N; ++r) {
    for (int c = 0; c < HEX_N; ++c) {
      int sq = r * HEX_N + c;
      g_hex_trans[sq] = (uint8_t)(c * HEX_N + r);
      for (int d = 0; d < 6; ++d) {
        int nr = r + kDr[d], nc = c + kDc[d];
        if (nr >= 0 && nr < HEX_N && nc >= 0 && nc < HEX_N)
          g_hex_neigh[sq][d] = (uint8_t)(nr * HEX_N + nc);
        else if (nr < 0 && nc >= 0 && nc < HEX_N)
          g_hex_neigh[sq][d] = HEX_EDGE_TOP;
        else if (nr >= HEX_N && nc >= 0 && nc < HEX_N)
          g_hex_neigh[sq][d] = HEX_EDGE_BOT;
        else if (nc < 0 && nr >= 0 && nr < HEX_N)
          g_hex_neigh[sq][d] = HEX_EDGE_LEFT;
        else if (nc >= HEX_N && nr >= 0 && nr < HEX_N)
          g_hex_neigh[sq][d] = HEX_EDGE_RIGHT;
        else
          g_hex_neigh[sq][d] = HEX_EDGE_NONE;
      }
    }
  }
  uint64_t s = 0x9E3779B97F4A7C15ULL;
  for (int p = 0; p < 3; ++p) {
    for (int sq = 0; sq < HEX_CELLS; ++sq) {
      s += 0x9E3779B97F4A7C15ULL;
      uint64_t z = s;
      z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
      z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
      g_hex_zob[p][sq] = z ^ (z >> 31);
    }
  }
  s += 0x9E3779B97F4A7C15ULL;
  uint64_t z = s;
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  g_hex_zturn = z ^ (z >> 31);
  g_hex_inited = 1;
}

static inline uint8_t hex_find(BpHex9State* s, uint8_t x) {
  while (s->parent[x] != x) {
    s->parent[x] = s->parent[s->parent[x]];
    x = s->parent[x];
  }
  return x;
}

static inline void hex_unite(BpHex9State* s, uint8_t a, uint8_t b) {
  a = hex_find(s, a);
  b = hex_find(s, b);
  if (a != b) s->parent[a] = b;
}

void bp_rule_hex9_reset(BpHex9State* s) {
  bp_rule_hex9_init_tables();
  bp_c_zero(s->board, HEX_CELLS);
  for (int i = 0; i < HEX_CELLS + 4; ++i) s->parent[i] = (uint8_t)i;
  s->hash = 0ULL;
  s->turn = 1;
  s->ply = 0;
  s->stones = 0;
  s->winner = 0;
  s->last_move = -1;
}

int bp_rule_hex9_is_terminal(const BpHex9State* s) {
  return (s->winner != 0 || s->stones >= HEX_CELLS) ? 1 : 0;
}

static int hex9_play_sq(BpHex9State* s, int sq) {
  if ((s->turn != 1 && s->turn != 2) || s->winner != 0 || sq < 0 ||
      sq >= HEX_CELLS || s->board[sq] != 0)
    return 0;
  uint8_t p = s->turn;
  s->board[sq] = p;
  const uint8_t* nb = g_hex_neigh[sq];
  if (p == 1) {
    for (int d = 0; d < 6; ++d) {
      uint8_t u = nb[d];
      if (u < HEX_CELLS) {
        if (s->board[u] == 1) hex_unite(s, (uint8_t)sq, u);
      } else if (u == HEX_EDGE_TOP || u == HEX_EDGE_BOT) {
        hex_unite(s, (uint8_t)sq, u);
      }
    }
    if (hex_find(s, HEX_EDGE_TOP) == hex_find(s, HEX_EDGE_BOT)) s->winner = 1;
  } else {
    for (int d = 0; d < 6; ++d) {
      uint8_t u = nb[d];
      if (u < HEX_CELLS) {
        if (s->board[u] == 2) hex_unite(s, (uint8_t)sq, u);
      } else if (u == HEX_EDGE_LEFT || u == HEX_EDGE_RIGHT) {
        hex_unite(s, (uint8_t)sq, u);
      }
    }
    if (hex_find(s, HEX_EDGE_LEFT) == hex_find(s, HEX_EDGE_RIGHT)) s->winner = 2;
  }
  s->hash ^= g_hex_zob[p][sq] ^ g_hex_zturn;
  s->turn = (uint8_t)(3 - p);
  s->ply++;
  s->stones++;
  s->last_move = (int16_t)sq;
  return 1;
}

static int hex9_swap(BpHex9State* s) {
  if (s->winner != 0 || s->ply != 1 || s->last_move < 0 ||
      s->last_move >= HEX_CELLS)
    return 0;
  int tsq = g_hex_trans[s->last_move];
  bp_rule_hex9_reset(s);
  s->turn = 2;
  s->hash ^= g_hex_zturn;
  hex9_play_sq(s, tsq);
  s->ply = 2;
  return 1;
}

int bp_rule_hex9_legal_moves(const BpHex9State* s, int32_t* out_moves) {
  if (bp_rule_hex9_is_terminal(s)) return 0;
  int n = 0;
  for (int sq = 0; sq < HEX_CELLS; ++sq) {
    if (s->board[sq] == 0) out_moves[n++] = sq;
  }
  if (s->ply == 1 && s->winner == 0) {
    out_moves[n++] = HEX_SWAP_MOVE;
  }
  return n;
}

int bp_rule_hex9_is_legal(const BpHex9State* s, int32_t mv) {
  if (bp_rule_hex9_is_terminal(s)) return 0;
  if (mv == HEX_SWAP_MOVE) {
    return (s->ply == 1 && s->winner == 0 && s->last_move >= 0 &&
            s->last_move < HEX_CELLS)
               ? 1
               : 0;
  }
  if (mv < 0 || mv >= HEX_CELLS) return 0;
  return s->board[mv] == 0 ? 1 : 0;
}

int bp_rule_hex9_apply(BpHex9State* s, int32_t mv) {
  if (bp_rule_hex9_is_terminal(s)) return 0;
  if (mv == HEX_SWAP_MOVE) return hex9_swap(s);
  if (mv < 0 || mv >= HEX_CELLS) return 0;
  return hex9_play_sq(s, (int)mv);
}

uint64_t bp_rule_hex9_hash(const BpHex9State* s) {
  return bp_c_mix64(s->hash ^ ((uint64_t)s->ply * 0x9E3779B97F4A7C15ULL));
}
