#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// =============================================================================
// 1. Othello (8x8, MarsV4 bitboard rules & wasm_othello_hash)
// =============================================================================
typedef struct {
  uint64_t black;
  uint64_t white;
  int32_t turn;      // 1 = Black, 2 = White
  int32_t hist_ply;  // 0-based history length (increments on -1 forced pass too)
} BpOthelloState;

void bp_rule_othello_reset(BpOthelloState* st);
int bp_rule_othello_status(const BpOthelloState* st, int* out_terminal,
                           int* out_winner, int* out_auto_pass,
                           int* out_black_cnt, int* out_white_cnt);
int bp_rule_othello_legal_moves(const BpOthelloState* st, int32_t* out_moves);
int bp_rule_othello_is_legal(const BpOthelloState* st, int32_t mv);
int bp_rule_othello_apply(BpOthelloState* st, int32_t mv);
uint64_t bp_rule_othello_hash(const BpOthelloState* st);

// =============================================================================
// 2. Chess (8x8, FIDE rules & wasm_game_hash)
// =============================================================================
typedef struct {
  uint64_t pieces[2][6];
  uint64_t occ[2];
  uint64_t occ_all;
  uint8_t mailbox[64];
  uint8_t stm;  // 0 = White, 1 = Black
  uint8_t castling;
  int8_t ep_sq;
  uint8_t halfmove;
  uint16_t ply;
  uint16_t rep_len;
  uint64_t hash;
  uint64_t rep_ring[104];
} BpChessState;

void bp_rule_chess_init_tables(void);
void bp_rule_chess_reset(BpChessState* st);
int bp_rule_chess_status(const BpChessState* st, int* out_terminal,
                         int* out_winner, int* out_in_check,
                         int* out_wk_sq, int* out_bk_sq);
int bp_rule_chess_legal_moves(const BpChessState* st, int32_t* out_moves);
int bp_rule_chess_is_legal(const BpChessState* st, int32_t mv);
int bp_rule_chess_apply(BpChessState* st, int32_t mv);
uint64_t bp_rule_chess_hash(const BpChessState* st);

// =============================================================================
// 3, 4, 5. Go 9x9, 13x13, 19x19 (Chinese 7.5 & Japanese 6.5)
// =============================================================================
typedef struct {
  int32_t live_b;
  int32_t live_w;
  int32_t terr_b;
  int32_t terr_w;
  int32_t cn_b10;
  int32_t cn_w10;
  int32_t jp_b10;
  int32_t jp_w10;
  int32_t active_diff10;
} BpGoScore;

typedef struct {
  uint64_t black[2];
  uint64_t white[2];
  int16_t ko_point;
  uint8_t to_move;
  uint8_t passes;
  uint16_t ply;
  uint16_t cap_b;
  uint16_t cap_w;
  int16_t last_move;
  int32_t rule_mode;  // 0 = Chinese (7.5), 1 = Japanese (6.5)
  int32_t komi10;
} BpGo9State;

void bp_rule_go9_init_tables(void);
void bp_rule_go9_reset(BpGo9State* st, int rule_mode);
int bp_rule_go9_is_terminal(const BpGo9State* st);
void bp_rule_go9_score(const BpGo9State* st, BpGoScore* out_score);
int bp_rule_go9_legal_moves(const BpGo9State* st, int32_t* out_moves);
int bp_rule_go9_is_legal(const BpGo9State* st, int32_t mv);
int bp_rule_go9_apply(BpGo9State* st, int32_t mv);
uint64_t bp_rule_go9_hash(const BpGo9State* st);
void bp_rule_go9_export_board(const BpGo9State* st, int32_t* out_cells81);

typedef struct {
  uint64_t black[3];
  uint64_t white[3];
  int16_t ko_point;
  uint8_t to_move;
  uint8_t passes;
  uint16_t ply;
  uint16_t cap_b;
  uint16_t cap_w;
  int16_t last_move;
  int32_t rule_mode;
  int32_t komi10;
} BpGo13State;

void bp_rule_go13_init_tables(void);
void bp_rule_go13_reset(BpGo13State* st, int rule_mode);
int bp_rule_go13_is_terminal(const BpGo13State* st);
void bp_rule_go13_score(const BpGo13State* st, BpGoScore* out_score);
int bp_rule_go13_legal_moves(const BpGo13State* st, int32_t* out_moves);
int bp_rule_go13_is_legal(const BpGo13State* st, int32_t mv);
int bp_rule_go13_apply(BpGo13State* st, int32_t mv);
uint64_t bp_rule_go13_hash(const BpGo13State* st);
void bp_rule_go13_export_board(const BpGo13State* st, int32_t* out_cells169);

typedef struct {
  uint64_t black[6];
  uint64_t white[6];
  int16_t ko_point;
  uint8_t to_move;
  uint8_t passes;
  uint16_t ply;
  uint16_t cap_b;
  uint16_t cap_w;
  int16_t last_move;
  int32_t rule_mode;
  int32_t komi10;
} BpGo19State;

void bp_rule_go19_init_tables(void);
void bp_rule_go19_reset(BpGo19State* st, int rule_mode);
int bp_rule_go19_is_terminal(const BpGo19State* st);
void bp_rule_go19_score(const BpGo19State* st, BpGoScore* out_score);
int bp_rule_go19_legal_moves(const BpGo19State* st, int32_t* out_moves);
int bp_rule_go19_is_legal(const BpGo19State* st, int32_t mv);
int bp_rule_go19_apply(BpGo19State* st, int32_t mv);
uint64_t bp_rule_go19_hash(const BpGo19State* st);
void bp_rule_go19_export_board(const BpGo19State* st, int32_t* out_cells361);

// =============================================================================
// 6, 7. Hex 9x9 & Hex 11x11 (with Pie Rule SWAP = -2 on ply 1)
// =============================================================================
typedef struct {
  uint8_t board[81];
  uint8_t parent[85];
  uint64_t hash;
  uint8_t turn;
  uint8_t ply;
  uint8_t stones;
  uint8_t winner;
  int16_t last_move;
} BpHex9State;

void bp_rule_hex9_init_tables(void);
void bp_rule_hex9_reset(BpHex9State* st);
int bp_rule_hex9_is_terminal(const BpHex9State* st);
int bp_rule_hex9_legal_moves(const BpHex9State* st, int32_t* out_moves);
int bp_rule_hex9_is_legal(const BpHex9State* st, int32_t mv);
int bp_rule_hex9_apply(BpHex9State* st, int32_t mv);
uint64_t bp_rule_hex9_hash(const BpHex9State* st);

typedef struct {
  uint8_t board[121];
  uint8_t parent[125];
  uint8_t turn;
  uint8_t ply;
  uint8_t stones;
  uint8_t winner;
  int16_t last_move;
} BpHex11State;

void bp_rule_hex11_init_tables(void);
void bp_rule_hex11_reset(BpHex11State* st);
int bp_rule_hex11_is_terminal(const BpHex11State* st);
int bp_rule_hex11_legal_moves(const BpHex11State* st, int32_t* out_moves);
int bp_rule_hex11_is_legal(const BpHex11State* st, int32_t mv);
int bp_rule_hex11_apply(BpHex11State* st, int32_t mv);
uint64_t bp_rule_hex11_hash(const BpHex11State* st);

// =============================================================================
// 8. Connect Four (6x7)
// =============================================================================
typedef struct {
  uint64_t bb[2];
  uint8_t height[7];
  uint8_t turn;
  uint8_t winner;
  uint8_t ply;
  int8_t last_sq;
} BpConnect4State;

void bp_rule_connect4_reset(BpConnect4State* st);
int bp_rule_connect4_is_terminal(const BpConnect4State* st);
int bp_rule_connect4_legal_moves(const BpConnect4State* st, int32_t* out_moves);
int bp_rule_connect4_is_legal(const BpConnect4State* st, int32_t mv);
int bp_rule_connect4_apply(BpConnect4State* st, int32_t mv);
uint64_t bp_rule_connect4_hash(const BpConnect4State* st);
void bp_rule_connect4_export_board(const BpConnect4State* st,
                                   int32_t* out_cells42);

// =============================================================================
// 9. Tak (5x5, ply 0-1 opening swap & 25-bit Place/Slide)
// =============================================================================
typedef struct {
  uint64_t stack[25];
  uint8_t height[25];
  uint8_t top_pt[25];
  uint8_t stones[2];
  uint8_t caps[2];
  uint8_t turn;      // 0 = P1 (Ivory), 1 = P2 (Ebony)
  uint8_t winner;    // 0 = ongoing, 1 = P1, 2 = P2, 3 = draw
  uint8_t win_type;  // 0 = none, 1 = road, 2 = flat, 3 = draw
  uint16_t ply;
  int8_t last_fr;
  int8_t last_to;
} BpTakState;

void bp_rule_tak_init_tables(void);
void bp_rule_tak_reset(BpTakState* st);
void bp_rule_tak_count_flats(const BpTakState* st, int* out_f0, int* out_f1);
int bp_rule_tak_under_threat(const BpTakState* st);
int bp_rule_tak_legal_moves(const BpTakState* st, int32_t* out_moves);
int bp_rule_tak_is_legal(const BpTakState* st, int32_t mv);
int bp_rule_tak_apply(BpTakState* st, int32_t mv);
uint64_t bp_rule_tak_hash(const BpTakState* st);

// =============================================================================
// 10. Santorini (5x5, ply 0-3 setup & 16-bit Move+Build)
// =============================================================================
typedef struct {
  uint8_t level[25];
  int8_t workers[2][2];
  uint8_t turn;      // 1 = Azure (P1), 2 = Terracotta (P2)
  uint8_t winner;    // 0 = none, 1 = P1, 2 = P2
  uint8_t win_type;  // 0 = none, 1 = L3 ascent, 2 = opponent trapped
  uint8_t pad;
  uint16_t ply;
  int8_t last_from;
  int8_t last_to;
  int8_t last_bld;
  int8_t pad2;
} BpSantoriniState;

void bp_rule_santorini_reset(BpSantoriniState* st);
int bp_rule_santorini_status(const BpSantoriniState* st, int* out_terminal,
                             int* out_winner, int* out_win_type,
                             uint32_t* out_threat_mask);
int bp_rule_santorini_legal_moves(const BpSantoriniState* st,
                                  int32_t* out_moves);
int bp_rule_santorini_is_legal(const BpSantoriniState* st, int32_t mv);
int bp_rule_santorini_apply(BpSantoriniState* st, int32_t mv);
uint64_t bp_rule_santorini_hash(const BpSantoriniState* st);

#ifdef __cplusplus
}
#endif
