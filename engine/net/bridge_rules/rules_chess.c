#include "engine/net/bridge_rules/rules_shims.h"
#include "engine/net/bridge_rules/rules_c_common.h"

#define PT_PAWN 0
#define PT_KNIGHT 1
#define PT_BISHOP 2
#define PT_ROOK 3
#define PT_QUEEN 4
#define PT_KING 5
#define PT_NONE 6

#define C_WHITE 0
#define C_BLACK 1

#define CR_WK 1u
#define CR_WQ 2u
#define CR_BK 4u
#define CR_BQ 8u

#define MF_QUIET 0u
#define MF_DOUBLE_PUSH 1u
#define MF_OO 2u
#define MF_OOO 3u
#define MF_CAPTURE 4u
#define MF_EP_CAPTURE 5u
#define MF_PROMO_N 8u
#define MF_PROMO_B 9u
#define MF_PROMO_R 10u
#define MF_PROMO_Q 11u
#define MF_CAP_PROMO_N 12u
#define MF_CAP_PROMO_B 13u
#define MF_CAP_PROMO_R 14u
#define MF_CAP_PROMO_Q 15u

#define MV_MAKE(fr, to, fl) \
  ((uint32_t)(((fr) & 63) | (((to) & 63) << 6) | (((fl) & 15) << 12)))
#define MV_FROM(m) ((int)((m) & 63u))
#define MV_TO(m) ((int)(((m) >> 6) & 63u))
#define MV_FL(m) ((uint32_t)(((m) >> 12) & 15u))
#define MV_IS_CAP(m) ((MV_FL(m) & 4u) != 0u)
#define MV_IS_PROMO(m) ((MV_FL(m) & 8u) != 0u)

#define CHESS_MAX_LEGAL 220

static uint64_t g_kn_atk[64], g_kg_atk[64], g_pw_atk[2][64];
static uint8_t g_cr_mask[64];
static uint64_t g_zp[2][6][64], g_zc[16], g_zep[8], g_zside;
static int g_ch_inited = 0;

static inline uint64_t ch_sm64(uint64_t* s) {
  uint64_t z = (*s += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

void bp_rule_chess_init_tables(void) {
  if (g_ch_inited) return;
  static const int kdr[8] = {-2, -2, -1, -1, 1, 1, 2, 2};
  static const int kdc[8] = {-1, 1, -2, 2, -2, 2, -1, 1};
  static const int gdr[8] = {-1, -1, -1, 0, 0, 1, 1, 1};
  static const int gdc[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
  for (int sq = 0; sq < 64; ++sq) {
    int r = sq >> 3, f = sq & 7;
    uint64_t ka = 0, ga = 0, pw = 0, pb = 0;
    for (int k = 0; k < 8; ++k) {
      int nr = r + kdr[k], nf = f + kdc[k];
      if (nr >= 0 && nr < 8 && nf >= 0 && nf < 8)
        ka |= 1ULL << ((nr << 3) | nf);
      nr = r + gdr[k];
      nf = f + gdc[k];
      if (nr >= 0 && nr < 8 && nf >= 0 && nf < 8)
        ga |= 1ULL << ((nr << 3) | nf);
    }
    if (r < 7) {
      if (f > 0) pw |= 1ULL << (((r + 1) << 3) | (f - 1));
      if (f < 7) pw |= 1ULL << (((r + 1) << 3) | (f + 1));
    }
    if (r > 0) {
      if (f > 0) pb |= 1ULL << (((r - 1) << 3) | (f - 1));
      if (f < 7) pb |= 1ULL << (((r - 1) << 3) | (f + 1));
    }
    g_kn_atk[sq] = ka;
    g_kg_atk[sq] = ga;
    g_pw_atk[C_WHITE][sq] = pw;
    g_pw_atk[C_BLACK][sq] = pb;
    g_cr_mask[sq] = 0x0Fu;
  }
  g_cr_mask[0] &= (uint8_t)~CR_WQ;
  g_cr_mask[4] &= (uint8_t)~(CR_WK | CR_WQ);
  g_cr_mask[7] &= (uint8_t)~CR_WK;
  g_cr_mask[56] &= (uint8_t)~CR_BQ;
  g_cr_mask[60] &= (uint8_t)~(CR_BK | CR_BQ);
  g_cr_mask[63] &= (uint8_t)~CR_BK;

  uint64_t seed = 0x123456789ABCDEF0ULL;
  for (int c = 0; c < 2; ++c)
    for (int pt = 0; pt < 6; ++pt)
      for (int sq = 0; sq < 64; ++sq) g_zp[c][pt][sq] = ch_sm64(&seed);
  for (int i = 0; i < 16; ++i) g_zc[i] = ch_sm64(&seed);
  for (int i = 0; i < 8; ++i) g_zep[i] = ch_sm64(&seed);
  g_zside = ch_sm64(&seed);
  g_ch_inited = 1;
}

static inline uint64_t rook_atk(int sq, uint64_t occ) {
  uint64_t a = 0;
  int r0 = sq >> 3, f0 = sq & 7;
  for (int r = r0 + 1; r < 8; ++r) {
    uint64_t b = 1ULL << ((r << 3) | f0);
    a |= b;
    if (occ & b) break;
  }
  for (int r = r0 - 1; r >= 0; --r) {
    uint64_t b = 1ULL << ((r << 3) | f0);
    a |= b;
    if (occ & b) break;
  }
  for (int f = f0 + 1; f < 8; ++f) {
    uint64_t b = 1ULL << ((r0 << 3) | f);
    a |= b;
    if (occ & b) break;
  }
  for (int f = f0 - 1; f >= 0; --f) {
    uint64_t b = 1ULL << ((r0 << 3) | f);
    a |= b;
    if (occ & b) break;
  }
  return a;
}

static inline uint64_t bishop_atk(int sq, uint64_t occ) {
  uint64_t a = 0;
  int r0 = sq >> 3, f0 = sq & 7;
  for (int r = r0 + 1, f = f0 + 1; r < 8 && f < 8; ++r, ++f) {
    uint64_t b = 1ULL << ((r << 3) | f);
    a |= b;
    if (occ & b) break;
  }
  for (int r = r0 + 1, f = f0 - 1; r < 8 && f >= 0; ++r, --f) {
    uint64_t b = 1ULL << ((r << 3) | f);
    a |= b;
    if (occ & b) break;
  }
  for (int r = r0 - 1, f = f0 + 1; r >= 0 && f < 8; --r, ++f) {
    uint64_t b = 1ULL << ((r << 3) | f);
    a |= b;
    if (occ & b) break;
  }
  for (int r = r0 - 1, f = f0 - 1; r >= 0 && f >= 0; --r, --f) {
    uint64_t b = 1ULL << ((r << 3) | f);
    a |= b;
    if (occ & b) break;
  }
  return a;
}

static inline uint8_t pack_pc(int c, int pt) {
  return (uint8_t)((c << 3) | pt);
}
static inline int unpack_pt(uint8_t m) {
  return (m == PT_NONE) ? PT_NONE : (int)(m & 7u);
}

static inline void ch_put(BpChessState* p, int c, int pt, int sq) {
  uint64_t b = 1ULL << sq;
  p->pieces[c][pt] |= b;
  p->occ[c] |= b;
  p->occ_all |= b;
  p->mailbox[sq] = pack_pc(c, pt);
  p->hash ^= g_zp[c][pt][sq];
}
static inline void ch_rem(BpChessState* p, int c, int pt, int sq) {
  uint64_t b = 1ULL << sq;
  p->pieces[c][pt] ^= b;
  p->occ[c] ^= b;
  p->occ_all ^= b;
  p->mailbox[sq] = PT_NONE;
  p->hash ^= g_zp[c][pt][sq];
}

void bp_rule_chess_reset(BpChessState* p) {
  bp_rule_chess_init_tables();
  bp_c_zero(p, sizeof(*p));
  for (int i = 0; i < 64; ++i) p->mailbox[i] = PT_NONE;
  static const int back[8] = {PT_ROOK,  PT_KNIGHT, PT_BISHOP, PT_QUEEN,
                              PT_KING,  PT_BISHOP, PT_KNIGHT, PT_ROOK};
  for (int f = 0; f < 8; ++f) {
    ch_put(p, C_WHITE, back[f], f);
    ch_put(p, C_WHITE, PT_PAWN, 8 + f);
    ch_put(p, C_BLACK, PT_PAWN, 48 + f);
    ch_put(p, C_BLACK, back[f], 56 + f);
  }
  p->stm = C_WHITE;
  p->castling = CR_WK | CR_WQ | CR_BK | CR_BQ;
  p->ep_sq = -1;
  p->halfmove = 0;
  p->ply = 0;
  p->hash ^= g_zc[p->castling];
  p->rep_ring[0] = p->hash;
  p->rep_len = 1;
}

static inline int ch_is_attacked(const BpChessState* p, int sq, int by) {
  if (g_pw_atk[by ^ 1][sq] & p->pieces[by][PT_PAWN]) return 1;
  if (g_kn_atk[sq] & p->pieces[by][PT_KNIGHT]) return 1;
  if (g_kg_atk[sq] & p->pieces[by][PT_KING]) return 1;
  uint64_t rq = p->pieces[by][PT_ROOK] | p->pieces[by][PT_QUEEN];
  if (rq && (rook_atk(sq, p->occ_all) & rq)) return 1;
  uint64_t bq = p->pieces[by][PT_BISHOP] | p->pieces[by][PT_QUEEN];
  if (bq && (bishop_atk(sq, p->occ_all) & bq)) return 1;
  return 0;
}

static inline int ch_in_check(const BpChessState* p, int side) {
  uint64_t kbb = p->pieces[side][PT_KING];
  if (!kbb) return 0;
  return ch_is_attacked(p, bp_c_ctz64(kbb), side ^ 1);
}

static int ch_leaves_in_check(const BpChessState* p, uint32_t mv) {
  int fr = MV_FROM(mv), to = MV_TO(mv);
  uint32_t fl = MV_FL(mv);
  int us = p->stm, them = us ^ 1;
  int pt = unpack_pt(p->mailbox[fr]);
  uint64_t opp_p = p->pieces[them][PT_PAWN];
  uint64_t opp_n = p->pieces[them][PT_KNIGHT];
  uint64_t opp_b = p->pieces[them][PT_BISHOP];
  uint64_t opp_r = p->pieces[them][PT_ROOK];
  uint64_t opp_q = p->pieces[them][PT_QUEEN];
  uint64_t opp_k = p->pieces[them][PT_KING];
  uint64_t occ = (p->occ_all ^ (1ULL << fr)) | (1ULL << to);

  if (fl == MF_EP_CAPTURE) {
    int cap_sq = (us == C_WHITE) ? (to - 8) : (to + 8);
    uint64_t cb = 1ULL << cap_sq;
    opp_p ^= cb;
    occ ^= cb;
  } else if (MV_IS_CAP(mv)) {
    uint64_t tb = ~(1ULL << to);
    opp_p &= tb;
    opp_n &= tb;
    opp_b &= tb;
    opp_r &= tb;
    opp_q &= tb;
    opp_k &= tb;
  }
  if (fl == MF_OO) {
    if (us == C_WHITE)
      occ = (occ ^ (1ULL << 7)) | (1ULL << 5);
    else
      occ = (occ ^ (1ULL << 63)) | (1ULL << 61);
  } else if (fl == MF_OOO) {
    if (us == C_WHITE)
      occ = (occ ^ (1ULL << 0)) | (1ULL << 3);
    else
      occ = (occ ^ (1ULL << 56)) | (1ULL << 59);
  }

  uint64_t my_k = p->pieces[us][PT_KING];
  int ksq = (pt == PT_KING) ? to : (my_k ? bp_c_ctz64(my_k) : -1);
  if (ksq < 0) return 0;
  if (g_pw_atk[us][ksq] & opp_p) return 1;
  if (g_kn_atk[ksq] & opp_n) return 1;
  if (g_kg_atk[ksq] & opp_k) return 1;
  if ((opp_r | opp_q) && (rook_atk(ksq, occ) & (opp_r | opp_q))) return 1;
  if ((opp_b | opp_q) && (bishop_atk(ksq, occ) & (opp_b | opp_q))) return 1;
  return 0;
}

static int ch_has_legal_ep(const BpChessState* p) {
  if (p->ep_sq < 0) return 0;
  int us = p->stm, them = us ^ 1;
  uint64_t atk = g_pw_atk[them][p->ep_sq] & p->pieces[us][PT_PAWN];
  while (atk) {
    int fr = bp_c_ctz64(atk);
    atk &= atk - 1;
    if (!ch_leaves_in_check(p, MV_MAKE(fr, p->ep_sq, MF_EP_CAPTURE))) return 1;
  }
  return 0;
}

static void ch_make_move_raw(BpChessState* p, uint32_t mv) {
  int fr = MV_FROM(mv), to = MV_TO(mv);
  uint32_t fl = MV_FL(mv);
  int us = p->stm, them = us ^ 1;
  int pt = unpack_pt(p->mailbox[fr]);

  if (p->ep_sq >= 0) p->hash ^= g_zep[p->ep_sq & 7];
  p->hash ^= g_zc[p->castling];

  int irrev = (pt == PT_PAWN) || MV_IS_CAP(mv);
  ch_rem(p, us, pt, fr);

  if (fl == MF_EP_CAPTURE) {
    int cap_sq = (us == C_WHITE) ? (to - 8) : (to + 8);
    ch_rem(p, them, PT_PAWN, cap_sq);
  } else if (MV_IS_CAP(mv)) {
    int vpt = unpack_pt(p->mailbox[to]);
    if (vpt != PT_NONE) ch_rem(p, them, vpt, to);
  }

  if (MV_IS_PROMO(mv)) {
    static const int kP[4] = {PT_KNIGHT, PT_BISHOP, PT_ROOK, PT_QUEEN};
    ch_put(p, us, kP[fl & 3u], to);
  } else {
    ch_put(p, us, pt, to);
  }

  if (fl == MF_OO) {
    if (us == C_WHITE) {
      ch_rem(p, us, PT_ROOK, 7);
      ch_put(p, us, PT_ROOK, 5);
    } else {
      ch_rem(p, us, PT_ROOK, 63);
      ch_put(p, us, PT_ROOK, 61);
    }
  } else if (fl == MF_OOO) {
    if (us == C_WHITE) {
      ch_rem(p, us, PT_ROOK, 0);
      ch_put(p, us, PT_ROOK, 3);
    } else {
      ch_rem(p, us, PT_ROOK, 56);
      ch_put(p, us, PT_ROOK, 59);
    }
  }

  p->castling &= g_cr_mask[fr] & g_cr_mask[to];
  p->ep_sq = (fl == MF_DOUBLE_PUSH) ? (int8_t)((fr + to) >> 1) : -1;
  p->halfmove = irrev ? 0 : (uint8_t)(p->halfmove + 1);
  p->ply++;
  p->stm = (uint8_t)them;
  if (p->ep_sq >= 0 && !ch_has_legal_ep(p)) p->ep_sq = -1;
  p->hash ^= g_zc[p->castling] ^ g_zside;
  if (p->ep_sq >= 0) p->hash ^= g_zep[p->ep_sq & 7];

  if (irrev) {
    p->rep_len = 1;
    p->rep_ring[0] = p->hash;
  } else if (p->rep_len < 104) {
    p->rep_ring[p->rep_len++] = p->hash;
  } else {
    for (int i = 0; i < 103; ++i) p->rep_ring[i] = p->rep_ring[i + 1];
    p->rep_ring[103] = p->hash;
  }
}

static int ch_gen_legal(const BpChessState* p, uint32_t* out) {
  uint32_t pseudo[256];
  int np = 0;
  int us = p->stm, them = us ^ 1;
  uint64_t own = p->occ[us], opp = p->occ[them], occ = p->occ_all, emp = ~occ;

  uint64_t pawns = p->pieces[us][PT_PAWN];
  if (us == C_WHITE) {
    uint64_t s1 = (pawns << 8) & emp;
    uint64_t s2 = ((s1 & 0x0000000000FF0000ULL) << 8) & emp;
    uint64_t pr = s1 & 0xFF00000000000000ULL;
    uint64_t npr = s1 & ~0xFF00000000000000ULL;
    while (npr) {
      int to = bp_c_ctz64(npr);
      npr &= npr - 1;
      pseudo[np++] = MV_MAKE(to - 8, to, MF_QUIET);
    }
    while (s2) {
      int to = bp_c_ctz64(s2);
      s2 &= s2 - 1;
      pseudo[np++] = MV_MAKE(to - 16, to, MF_DOUBLE_PUSH);
    }
    while (pr) {
      int to = bp_c_ctz64(pr);
      pr &= pr - 1;
      pseudo[np++] = MV_MAKE(to - 8, to, MF_PROMO_Q);
      pseudo[np++] = MV_MAKE(to - 8, to, MF_PROMO_R);
      pseudo[np++] = MV_MAKE(to - 8, to, MF_PROMO_B);
      pseudo[np++] = MV_MAKE(to - 8, to, MF_PROMO_N);
    }
    uint64_t cl = ((pawns & ~0x0101010101010101ULL) << 7) & opp;
    uint64_t cr = ((pawns & ~0x8080808080808080ULL) << 9) & opp;
    while (cl) {
      int to = bp_c_ctz64(cl);
      cl &= cl - 1;
      if (to >= 56) {
        pseudo[np++] = MV_MAKE(to - 7, to, MF_CAP_PROMO_Q);
        pseudo[np++] = MV_MAKE(to - 7, to, MF_CAP_PROMO_R);
        pseudo[np++] = MV_MAKE(to - 7, to, MF_CAP_PROMO_B);
        pseudo[np++] = MV_MAKE(to - 7, to, MF_CAP_PROMO_N);
      } else {
        pseudo[np++] = MV_MAKE(to - 7, to, MF_CAPTURE);
      }
    }
    while (cr) {
      int to = bp_c_ctz64(cr);
      cr &= cr - 1;
      if (to >= 56) {
        pseudo[np++] = MV_MAKE(to - 9, to, MF_CAP_PROMO_Q);
        pseudo[np++] = MV_MAKE(to - 9, to, MF_CAP_PROMO_R);
        pseudo[np++] = MV_MAKE(to - 9, to, MF_CAP_PROMO_B);
        pseudo[np++] = MV_MAKE(to - 9, to, MF_CAP_PROMO_N);
      } else {
        pseudo[np++] = MV_MAKE(to - 9, to, MF_CAPTURE);
      }
    }
  } else {
    uint64_t s1 = (pawns >> 8) & emp;
    uint64_t s2 = ((s1 & 0x0000FF0000000000ULL) >> 8) & emp;
    uint64_t pr = s1 & 0x00000000000000FFULL;
    uint64_t npr = s1 & ~0x00000000000000FFULL;
    while (npr) {
      int to = bp_c_ctz64(npr);
      npr &= npr - 1;
      pseudo[np++] = MV_MAKE(to + 8, to, MF_QUIET);
    }
    while (s2) {
      int to = bp_c_ctz64(s2);
      s2 &= s2 - 1;
      pseudo[np++] = MV_MAKE(to + 16, to, MF_DOUBLE_PUSH);
    }
    while (pr) {
      int to = bp_c_ctz64(pr);
      pr &= pr - 1;
      pseudo[np++] = MV_MAKE(to + 8, to, MF_PROMO_Q);
      pseudo[np++] = MV_MAKE(to + 8, to, MF_PROMO_R);
      pseudo[np++] = MV_MAKE(to + 8, to, MF_PROMO_B);
      pseudo[np++] = MV_MAKE(to + 8, to, MF_PROMO_N);
    }
    uint64_t cl = ((pawns & ~0x0101010101010101ULL) >> 9) & opp;
    uint64_t cr = ((pawns & ~0x8080808080808080ULL) >> 7) & opp;
    while (cl) {
      int to = bp_c_ctz64(cl);
      cl &= cl - 1;
      if (to < 8) {
        pseudo[np++] = MV_MAKE(to + 9, to, MF_CAP_PROMO_Q);
        pseudo[np++] = MV_MAKE(to + 9, to, MF_CAP_PROMO_R);
        pseudo[np++] = MV_MAKE(to + 9, to, MF_CAP_PROMO_B);
        pseudo[np++] = MV_MAKE(to + 9, to, MF_CAP_PROMO_N);
      } else {
        pseudo[np++] = MV_MAKE(to + 9, to, MF_CAPTURE);
      }
    }
    while (cr) {
      int to = bp_c_ctz64(cr);
      cr &= cr - 1;
      if (to < 8) {
        pseudo[np++] = MV_MAKE(to + 7, to, MF_CAP_PROMO_Q);
        pseudo[np++] = MV_MAKE(to + 7, to, MF_CAP_PROMO_R);
        pseudo[np++] = MV_MAKE(to + 7, to, MF_CAP_PROMO_B);
        pseudo[np++] = MV_MAKE(to + 7, to, MF_CAP_PROMO_N);
      } else {
        pseudo[np++] = MV_MAKE(to + 7, to, MF_CAPTURE);
      }
    }
  }
  if (p->ep_sq >= 0) {
    uint64_t ep_atk = g_pw_atk[them][p->ep_sq] & pawns;
    while (ep_atk) {
      int fr = bp_c_ctz64(ep_atk);
      ep_atk &= ep_atk - 1;
      pseudo[np++] = MV_MAKE(fr, p->ep_sq, MF_EP_CAPTURE);
    }
  }

  uint64_t bb = p->pieces[us][PT_KNIGHT];
  while (bb) {
    int fr = bp_c_ctz64(bb);
    bb &= bb - 1;
    uint64_t a = g_kn_atk[fr] & ~own;
    while (a) {
      int to = bp_c_ctz64(a);
      a &= a - 1;
      pseudo[np++] =
          MV_MAKE(fr, to, (opp & (1ULL << to)) ? MF_CAPTURE : MF_QUIET);
    }
  }
  bb = p->pieces[us][PT_BISHOP] | p->pieces[us][PT_QUEEN];
  while (bb) {
    int fr = bp_c_ctz64(bb);
    bb &= bb - 1;
    uint64_t a = bishop_atk(fr, occ) & ~own;
    while (a) {
      int to = bp_c_ctz64(a);
      a &= a - 1;
      pseudo[np++] =
          MV_MAKE(fr, to, (opp & (1ULL << to)) ? MF_CAPTURE : MF_QUIET);
    }
  }
  bb = p->pieces[us][PT_ROOK] | p->pieces[us][PT_QUEEN];
  while (bb) {
    int fr = bp_c_ctz64(bb);
    bb &= bb - 1;
    uint64_t a = rook_atk(fr, occ) & ~own;
    while (a) {
      int to = bp_c_ctz64(a);
      a &= a - 1;
      pseudo[np++] =
          MV_MAKE(fr, to, (opp & (1ULL << to)) ? MF_CAPTURE : MF_QUIET);
    }
  }
  if (p->pieces[us][PT_KING]) {
    int ksq = bp_c_ctz64(p->pieces[us][PT_KING]);
    uint64_t a = g_kg_atk[ksq] & ~own;
    while (a) {
      int to = bp_c_ctz64(a);
      a &= a - 1;
      pseudo[np++] =
          MV_MAKE(ksq, to, (opp & (1ULL << to)) ? MF_CAPTURE : MF_QUIET);
    }
    if (us == C_WHITE && ksq == 4 && !ch_is_attacked(p, 4, C_BLACK)) {
      if ((p->castling & CR_WK) && !(occ & 0x60ULL) &&
          !ch_is_attacked(p, 5, C_BLACK) && !ch_is_attacked(p, 6, C_BLACK))
        pseudo[np++] = MV_MAKE(4, 6, MF_OO);
      if ((p->castling & CR_WQ) && !(occ & 0x0EULL) &&
          !ch_is_attacked(p, 3, C_BLACK) && !ch_is_attacked(p, 2, C_BLACK))
        pseudo[np++] = MV_MAKE(4, 2, MF_OOO);
    } else if (us == C_BLACK && ksq == 60 && !ch_is_attacked(p, 60, C_WHITE)) {
      if ((p->castling & CR_BK) && !(occ & (0x60ULL << 56)) &&
          !ch_is_attacked(p, 61, C_WHITE) && !ch_is_attacked(p, 62, C_WHITE))
        pseudo[np++] = MV_MAKE(60, 62, MF_OO);
      if ((p->castling & CR_BQ) && !(occ & (0x0EULL << 56)) &&
          !ch_is_attacked(p, 59, C_WHITE) && !ch_is_attacked(p, 58, C_WHITE))
        pseudo[np++] = MV_MAKE(60, 58, MF_OOO);
    }
  }

  int nl = 0;
  for (int i = 0; i < np && nl < CHESS_MAX_LEGAL; ++i) {
    if (!ch_leaves_in_check(p, pseudo[i])) out[nl++] = pseudo[i];
  }
  return nl;
}

static int ch_is_insuff(const BpChessState* p) {
  if (p->pieces[0][PT_PAWN] | p->pieces[1][PT_PAWN] | p->pieces[0][PT_ROOK] |
      p->pieces[1][PT_ROOK] | p->pieces[0][PT_QUEEN] | p->pieces[1][PT_QUEEN])
    return 0;
  int wn = bp_c_popcnt64(p->pieces[0][PT_KNIGHT]);
  int bn = bp_c_popcnt64(p->pieces[1][PT_KNIGHT]);
  int wb = bp_c_popcnt64(p->pieces[0][PT_BISHOP]);
  int bb = bp_c_popcnt64(p->pieces[1][PT_BISHOP]);
  int tot = wn + bn + wb + bb;
  if (tot <= 1) return 1;
  if (wn == 0 && bn == 0) {
    uint64_t ab = p->pieces[0][PT_BISHOP] | p->pieces[1][PT_BISHOP];
    if (!(ab & 0x55AA55AA55AA55AAULL) || !(ab & 0xAA55AA55AA55AA55ULL))
      return 1;
  }
  return 0;
}

static int ch_rep_count(const BpChessState* p) {
  int c = 0;
  for (int i = 0; i < (int)p->rep_len; ++i)
    if (p->rep_ring[i] == p->hash) ++c;
  return c;
}

static inline int ch_is_draw_state(const BpChessState* p) {
  return p->halfmove >= 100 || ch_is_insuff(p) || ch_rep_count(p) >= 3;
}

int bp_rule_chess_status(const BpChessState* p, int* out_terminal,
                         int* out_winner, int* out_in_check,
                         int* out_wk_sq, int* out_bk_sq) {
  uint32_t mvs[CHESS_MAX_LEGAL];
  const int nm = ch_gen_legal(p, mvs);
  const int in_chk = ch_in_check(p, p->stm);
  int status = 0;  // 0=ongoing, 1=White wins, 2=Black wins, 3=draw
  if (nm == 0) {
    status = in_chk ? (p->stm == C_WHITE ? 2 : 1) : 3;
  } else if (ch_is_draw_state(p)) {
    status = 3;
  }
  const int term = (status != 0) ? 1 : 0;
  const int win = (status == 1) ? 1 : ((status == 2) ? 2 : 0);
  if (out_terminal) *out_terminal = term;
  if (out_winner) *out_winner = win;
  if (out_in_check) *out_in_check = in_chk;
  if (out_wk_sq)
    *out_wk_sq = p->pieces[C_WHITE][PT_KING]
                     ? bp_c_ctz64(p->pieces[C_WHITE][PT_KING])
                     : -1;
  if (out_bk_sq)
    *out_bk_sq = p->pieces[C_BLACK][PT_KING]
                     ? bp_c_ctz64(p->pieces[C_BLACK][PT_KING])
                     : -1;
  return term;
}

int bp_rule_chess_legal_moves(const BpChessState* p, int32_t* out_moves) {
  if (ch_is_draw_state(p)) return 0;
  uint32_t mvs[CHESS_MAX_LEGAL];
  const int nm = ch_gen_legal(p, mvs);
  for (int i = 0; i < nm; ++i) out_moves[i] = (int32_t)mvs[i];
  return nm;
}

int bp_rule_chess_is_legal(const BpChessState* p, int32_t mv) {
  if (mv <= 0 || mv > 0xFFFF || ch_is_draw_state(p)) return 0;
  uint32_t mvs[CHESS_MAX_LEGAL];
  const int nm = ch_gen_legal(p, mvs);
  const uint32_t u = (uint32_t)mv;
  for (int i = 0; i < nm; ++i) {
    if (mvs[i] == u) return 1;
  }
  return 0;
}

int bp_rule_chess_apply(BpChessState* p, int32_t mv) {
  if (mv <= 0 || mv > 0xFFFF || ch_is_draw_state(p)) return 0;
  uint32_t mvs[CHESS_MAX_LEGAL];
  const int nm = ch_gen_legal(p, mvs);
  const uint32_t u = (uint32_t)mv;
  for (int i = 0; i < nm; ++i) {
    if (mvs[i] == u) {
      ch_make_move_raw(p, u);
      return 1;
    }
  }
  return 0;
}

uint64_t bp_rule_chess_hash(const BpChessState* p) {
  uint64_t rep = (uint64_t)(ch_rep_count(p) & 0xFF);
  uint64_t meta =
      ((uint64_t)p->ply << 16) | ((uint64_t)p->halfmove << 8) | rep;
  return bp_c_mix64(p->hash ^ bp_c_mix64(meta));
}
