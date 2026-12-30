// =============================================================================
// Mars v4 — Zero-Import Freestanding WASM Engine (H4 spec_id=4, 32,666 params)
// Includes:
//   1. Exact 64-bit SWAR Othello bitboard + Layer-0 Hopf PDE
//   2. Exact D4 geometry + 11 Lowdin-orthonormalized analytical PDE operators
//   3. Exact pre-packed GPU texture buffers for WebGL2 hybrid evaluation
//   4. Exact FP32/SIMD128 CPU MarsV4 neural evaluator (parity & fallback)
//   5. Exact single-tree PUCT MCTS (c_puct=1.25, fpu=0.15, VL, eval cache, reuse)
//   6. Exact Alpha-Beta Endgame Solver (Eval1..Eval4, StabilityCutoff, TT, WDL)
// =============================================================================

#include <stdint.h>
#include <stddef.h>
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif

#ifdef __wasm__
#define WASM_EXPORT __attribute__((visibility("default")))
#else
#define WASM_EXPORT
#endif

// -----------------------------------------------------------------------------
// Architecture Constants (Exact Match to MarsV4 H4 spec_id = 4)
// -----------------------------------------------------------------------------
#define H_HEADS      24
#define D_DIM        72
#define K1_TICKS     3
#define K2_TICKS     6
#define KTOT_TICKS   9
#define KM_TICKS     4
#define STAGES       2
#define ANA_OPS      11
#define GAUGE_LINKS  3
#define ORBITS       10
#define DED_TILES    3
#define HOPF_FEATS   18
#define QUAD_DIM     3
#define PHASE_DIM    13
#define POL_PH_DIM   12
#define POL_SKIP     5
#define NUM_REGS     15
#define REG_TYPES    5
#define MACRO_ORBS   44
#define VC_NODES     17
#define VC_CHANS     7
#define VC_COR_SLOTS 6
#define NUM_SLOTS    17
#define R_E          11
#define R_O          2
#define R_AX         16
#define D_HID        48
#define R_AX_M       12
#define D_HID_M      32
#define MNORM_GRP    4
#define MNORM_DIM    16
#define VAL_FEAT     664  // 9 * 72 + 16
#define R_V          4
#define R_M          2
#define POL_HID      16
#define R_PB         32
#define R_PFG        2
#define TOTAL_PARAMS 32666
#ifndef MAX_BATCH
#define MAX_BATCH    64
#endif
#define U_MAX_S2     1.25f

// MCTS & Solver Capacities (compact ~42 MB total WASM memory)
#define MAX_NODES    131072
#define MAX_EDGES    1048576
#define CACHE_SIZE   32768
#define CACHE_MASK   (CACHE_SIZE - 1)
#define MAX_DEPTH    96
#define TT_BUCKETS   131072
#define TT_MASK      (TT_BUCKETS - 1)

// -----------------------------------------------------------------------------
// Freestanding Memory & Math Helpers (ZERO external imports!)
// -----------------------------------------------------------------------------
static inline void zero_bytes(void* dst, size_t n) {
    uint8_t* p = (uint8_t*)dst;
    for (size_t i = 0; i < n; ++i) p[i] = 0;
}

static inline void copy_bytes(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
}

static inline double m_fabs(double x) { return x < 0.0 ? -x : x; }
static inline float  m_fabsf(float x) { return x < 0.0f ? -x : x; }
static inline double m_sqrt(double x) { return __builtin_sqrt(x); }
static inline float  m_sqrtf(float x) { return __builtin_sqrtf(x); }

// Accurate IEEE-754 double exp(x) (~1e-14 rel err)
static double m_expd(double x) {
    if (x > 700.0) return 1e304;
    if (x < -700.0) return 0.0;
    const double inv_ln2 = 1.44269504088896340736;
    const double ln2_hi  = 0.69314718036912381649;
    const double ln2_lo  = 1.90821492927058770002e-10;
    double kf = x * inv_ln2;
    int64_t k = (int64_t)(kf >= 0.0 ? (kf + 0.5) : (kf - 0.5));
    double r = (x - (double)k * ln2_hi) - (double)k * ln2_lo;
    // Degree-9 Horner Taylor on |r| <= 0.347
    double p = 1.0 / 362880.0;
    p = p * r + 1.0 / 40320.0;
    p = p * r + 1.0 / 5040.0;
    p = p * r + 1.0 / 720.0;
    p = p * r + 1.0 / 120.0;
    p = p * r + 1.0 / 24.0;
    p = p * r + 1.0 / 6.0;
    p = p * r + 0.5;
    p = p * r + 1.0;
    p = p * r + 1.0;
    union { double d; uint64_t u; } sc;
    sc.u = (uint64_t)(k + 1023) << 52;
    return p * sc.d;
}

// Fast accurate float expf(x) (< 1 ULP on [-80, 80])
static inline float m_expf(float x) {
    if (x > 88.0f) return 1e38f;
    if (x < -88.0f) return 0.0f;
    const float inv_ln2 = 1.44269504088896341f;
    const float ln2_hi  = 0.693145751953125f;
    const float ln2_lo  = 1.428606765330187e-6f;
    float kf = x * inv_ln2;
    int32_t k = (int32_t)(kf >= 0.0f ? (kf + 0.5f) : (kf - 0.5f));
    float r = (x - (float)k * ln2_hi) - (float)k * ln2_lo;
    float p = 1.3888889e-3f;
    p = p * r + 8.3333333e-3f;
    p = p * r + 4.1666668e-2f;
    p = p * r + 1.6666667e-1f;
    p = p * r + 0.5f;
    p = p * r + 1.0f;
    p = p * r + 1.0f;
    union { float f; uint32_t u; } sc;
    sc.u = (uint32_t)(k + 127) << 23;
    return p * sc.f;
}

static double m_logd(double x) {
    union { double d; uint64_t u; } v;
    v.d = x;
    int64_t e = (int64_t)((v.u >> 52) & 0x7FFULL) - 1023;
    v.u = (v.u & 0x000FFFFFFFFFFFFFULL) | (1023ULL << 52);
    double m = v.d;
    if (m > 1.4142135623730951) { m *= 0.5; e += 1; }
    double t = (m - 1.0) / (m + 1.0);
    double t2 = t * t;
    double s = t * (2.0 + t2 * (2.0/3.0 + t2 * (2.0/5.0 + t2 * (2.0/7.0 + t2 * (2.0/9.0 + t2 * (2.0/11.0))))));
    return s + (double)e * 0.69314718055994530942;
}

static inline float m_log1pf(float x) {
    return (float)m_logd(1.0 + (double)x);
}

static inline float m_sigf(float x) {
    return 1.0f / (1.0f + m_expf(-x));
}

static inline float m_spf(float x) {
    return (x > 20.0f) ? x : m_log1pf(m_expf(x));
}

static inline float m_tanhf(float x) {
    if (x > 10.0f) return 1.0f;
    if (x < -10.0f) return -1.0f;
    if (x >= 0.0f) {
        float e = m_expf(-2.0f * x);
        return (1.0f - e) / (1.0f + e);
    } else {
        float e = m_expf(2.0f * x);
        return (e - 1.0f) / (e + 1.0f);
    }
}

static void m_sincosd(double x, double* out_s, double* out_c) {
    const double pi  = 3.14159265358979323846;
    const double hpi = 1.57079632679489661923;
    // Reduce to [-pi/2, pi/2] via quadrant q
    double qf = x / hpi;
    int64_t q = (int64_t)(qf >= 0.0 ? (qf + 0.5) : (qf - 0.5));
    double r = x - (double)q * hpi;
    double r2 = r * r;
    double s = r * (1.0 - r2 * (1.0/6.0 - r2 * (1.0/120.0 - r2 * (1.0/5040.0 - r2 * (1.0/362880.0 - r2/39916800.0)))));
    double c = 1.0 - r2 * (0.5 - r2 * (1.0/24.0 - r2 * (1.0/720.0 - r2 * (1.0/40320.0 - r2/3628800.0))));
    int quad = (int)(q & 3);
    if (quad == 0)      { *out_s =  s; *out_c =  c; }
    else if (quad == 1) { *out_s =  c; *out_c = -s; }
    else if (quad == 2) { *out_s = -s; *out_c = -c; }
    else                { *out_s = -c; *out_c =  s; }
    (void)pi;
}

// -----------------------------------------------------------------------------
// 64-Bit SWAR Othello Bitboard Primitives
// -----------------------------------------------------------------------------
#define K_NOT_A    0xFEFEFEFEFEFEFEFEULL
#define K_NOT_H    0x7F7F7F7F7F7F7F7FULL
#define K_CORNERS  0x8100000000000081ULL

static inline int popcnt64(uint64_t x) { return __builtin_popcountll(x); }
static inline int ctz64(uint64_t x)    { return __builtin_ctzll(x); }
static inline int clz64(uint64_t x)    { return __builtin_clzll(x); }

static inline uint64_t legal_moves_bb(uint64_t my, uint64_t opp) {
    const uint64_t empty = ~(my | opp);
    uint64_t leg = 0, mo, f;
    // +1 (east)
    mo = opp & K_NOT_A; f = mo & ((my & K_NOT_H) << 1);
    f |= mo & ((f & K_NOT_H) << 1); f |= mo & ((f & K_NOT_H) << 1);
    f |= mo & ((f & K_NOT_H) << 1); f |= mo & ((f & K_NOT_H) << 1);
    f |= mo & ((f & K_NOT_H) << 1); leg |= empty & ((f & K_NOT_H) << 1);
    // -1 (west)
    mo = opp & K_NOT_H; f = mo & ((my & K_NOT_A) >> 1);
    f |= mo & ((f & K_NOT_A) >> 1); f |= mo & ((f & K_NOT_A) >> 1);
    f |= mo & ((f & K_NOT_A) >> 1); f |= mo & ((f & K_NOT_A) >> 1);
    f |= mo & ((f & K_NOT_A) >> 1); leg |= empty & ((f & K_NOT_A) >> 1);
    // +8 (south)
    mo = opp; f = mo & (my << 8);
    f |= mo & (f << 8); f |= mo & (f << 8); f |= mo & (f << 8);
    f |= mo & (f << 8); f |= mo & (f << 8); leg |= empty & (f << 8);
    // -8 (north)
    mo = opp; f = mo & (my >> 8);
    f |= mo & (f >> 8); f |= mo & (f >> 8); f |= mo & (f >> 8);
    f |= mo & (f >> 8); f |= mo & (f >> 8); leg |= empty & (f >> 8);
    // +9 (SE)
    mo = opp & K_NOT_A; f = mo & ((my & K_NOT_H) << 9);
    f |= mo & ((f & K_NOT_H) << 9); f |= mo & ((f & K_NOT_H) << 9);
    f |= mo & ((f & K_NOT_H) << 9); f |= mo & ((f & K_NOT_H) << 9);
    f |= mo & ((f & K_NOT_H) << 9); leg |= empty & ((f & K_NOT_H) << 9);
    // +7 (SW)
    mo = opp & K_NOT_H; f = mo & ((my & K_NOT_A) << 7);
    f |= mo & ((f & K_NOT_A) << 7); f |= mo & ((f & K_NOT_A) << 7);
    f |= mo & ((f & K_NOT_A) << 7); f |= mo & ((f & K_NOT_A) << 7);
    f |= mo & ((f & K_NOT_A) << 7); leg |= empty & ((f & K_NOT_A) << 7);
    // -7 (NE)
    mo = opp & K_NOT_A; f = mo & ((my & K_NOT_H) >> 7);
    f |= mo & ((f & K_NOT_H) >> 7); f |= mo & ((f & K_NOT_H) >> 7);
    f |= mo & ((f & K_NOT_H) >> 7); f |= mo & ((f & K_NOT_H) >> 7);
    f |= mo & ((f & K_NOT_H) >> 7); leg |= empty & ((f & K_NOT_H) >> 7);
    // -9 (NW)
    mo = opp & K_NOT_H; f = mo & ((my & K_NOT_A) >> 9);
    f |= mo & ((f & K_NOT_A) >> 9); f |= mo & ((f & K_NOT_A) >> 9);
    f |= mo & ((f & K_NOT_A) >> 9); f |= mo & ((f & K_NOT_A) >> 9);
    f |= mo & ((f & K_NOT_A) >> 9); leg |= empty & ((f & K_NOT_A) >> 9);
    return leg;
}

static inline uint64_t flips_bb(uint64_t my, uint64_t opp, int sq) {
    if ((unsigned)sq >= 64u) return 0ULL;
    const uint64_t p = 1ULL << sq;
    if ((my | opp) & p) return 0ULL;
    uint64_t flips = 0, mo, f;
    mo = opp & K_NOT_A; f = mo & ((p & K_NOT_H) << 1);
    f |= mo & ((f & K_NOT_H) << 1); f |= mo & ((f & K_NOT_H) << 1);
    f |= mo & ((f & K_NOT_H) << 1); f |= mo & ((f & K_NOT_H) << 1);
    f |= mo & ((f & K_NOT_H) << 1); if (((f & K_NOT_H) << 1) & my) flips |= f;

    mo = opp & K_NOT_H; f = mo & ((p & K_NOT_A) >> 1);
    f |= mo & ((f & K_NOT_A) >> 1); f |= mo & ((f & K_NOT_A) >> 1);
    f |= mo & ((f & K_NOT_A) >> 1); f |= mo & ((f & K_NOT_A) >> 1);
    f |= mo & ((f & K_NOT_A) >> 1); if (((f & K_NOT_A) >> 1) & my) flips |= f;

    mo = opp; f = mo & (p << 8);
    f |= mo & (f << 8); f |= mo & (f << 8); f |= mo & (f << 8);
    f |= mo & (f << 8); f |= mo & (f << 8); if ((f << 8) & my) flips |= f;

    mo = opp; f = mo & (p >> 8);
    f |= mo & (f >> 8); f |= mo & (f >> 8); f |= mo & (f >> 8);
    f |= mo & (f >> 8); f |= mo & (f >> 8); if ((f >> 8) & my) flips |= f;

    mo = opp & K_NOT_A; f = mo & ((p & K_NOT_H) << 9);
    f |= mo & ((f & K_NOT_H) << 9); f |= mo & ((f & K_NOT_H) << 9);
    f |= mo & ((f & K_NOT_H) << 9); f |= mo & ((f & K_NOT_H) << 9);
    f |= mo & ((f & K_NOT_H) << 9); if (((f & K_NOT_H) << 9) & my) flips |= f;

    mo = opp & K_NOT_H; f = mo & ((p & K_NOT_A) << 7);
    f |= mo & ((f & K_NOT_A) << 7); f |= mo & ((f & K_NOT_A) << 7);
    f |= mo & ((f & K_NOT_A) << 7); f |= mo & ((f & K_NOT_A) << 7);
    f |= mo & ((f & K_NOT_A) << 7); if (((f & K_NOT_A) << 7) & my) flips |= f;

    mo = opp & K_NOT_A; f = mo & ((p & K_NOT_H) >> 7);
    f |= mo & ((f & K_NOT_H) >> 7); f |= mo & ((f & K_NOT_H) >> 7);
    f |= mo & ((f & K_NOT_H) >> 7); f |= mo & ((f & K_NOT_H) >> 7);
    f |= mo & ((f & K_NOT_H) >> 7); if (((f & K_NOT_H) >> 7) & my) flips |= f;

    mo = opp & K_NOT_H; f = mo & ((p & K_NOT_A) >> 9);
    f |= mo & ((f & K_NOT_A) >> 9); f |= mo & ((f & K_NOT_A) >> 9);
    f |= mo & ((f & K_NOT_A) >> 9); f |= mo & ((f & K_NOT_A) >> 9);
    f |= mo & ((f & K_NOT_A) >> 9); if (((f & K_NOT_A) >> 9) & my) flips |= f;

    return flips;
}

static inline uint64_t flips_and_rays(uint64_t my, uint64_t opp, int sq, int* rays_out) {
    const uint64_t p = 1ULL << sq;
    uint64_t fl = 0, mo, f;
    int rays = 0;

    mo = opp & K_NOT_A; f = mo & ((p & K_NOT_H) << 1);
    f |= mo & ((f & K_NOT_H) << 1); f |= mo & ((f & K_NOT_H) << 1);
    f |= mo & ((f & K_NOT_H) << 1); f |= mo & ((f & K_NOT_H) << 1);
    f |= mo & ((f & K_NOT_H) << 1); if (((f & K_NOT_H) << 1) & my) { fl |= f; ++rays; }

    mo = opp & K_NOT_H; f = mo & ((p & K_NOT_A) >> 1);
    f |= mo & ((f & K_NOT_A) >> 1); f |= mo & ((f & K_NOT_A) >> 1);
    f |= mo & ((f & K_NOT_A) >> 1); f |= mo & ((f & K_NOT_A) >> 1);
    f |= mo & ((f & K_NOT_A) >> 1); if (((f & K_NOT_A) >> 1) & my) { fl |= f; ++rays; }

    mo = opp; f = mo & (p << 8);
    f |= mo & (f << 8); f |= mo & (f << 8); f |= mo & (f << 8);
    f |= mo & (f << 8); f |= mo & (f << 8); if ((f << 8) & my) { fl |= f; ++rays; }

    mo = opp; f = mo & (p >> 8);
    f |= mo & (f >> 8); f |= mo & (f >> 8); f |= mo & (f >> 8);
    f |= mo & (f >> 8); f |= mo & (f >> 8); if ((f >> 8) & my) { fl |= f; ++rays; }

    mo = opp & K_NOT_A; f = mo & ((p & K_NOT_H) << 9);
    f |= mo & ((f & K_NOT_H) << 9); f |= mo & ((f & K_NOT_H) << 9);
    f |= mo & ((f & K_NOT_H) << 9); f |= mo & ((f & K_NOT_H) << 9);
    f |= mo & ((f & K_NOT_H) << 9); if (((f & K_NOT_H) << 9) & my) { fl |= f; ++rays; }

    mo = opp & K_NOT_H; f = mo & ((p & K_NOT_A) << 7);
    f |= mo & ((f & K_NOT_A) << 7); f |= mo & ((f & K_NOT_A) << 7);
    f |= mo & ((f & K_NOT_A) << 7); f |= mo & ((f & K_NOT_A) << 7);
    f |= mo & ((f & K_NOT_A) << 7); if (((f & K_NOT_A) << 7) & my) { fl |= f; ++rays; }

    mo = opp & K_NOT_A; f = mo & ((p & K_NOT_H) >> 7);
    f |= mo & ((f & K_NOT_H) >> 7); f |= mo & ((f & K_NOT_H) >> 7);
    f |= mo & ((f & K_NOT_H) >> 7); f |= mo & ((f & K_NOT_H) >> 7);
    f |= mo & ((f & K_NOT_H) >> 7); if (((f & K_NOT_H) >> 7) & my) { fl |= f; ++rays; }

    mo = opp & K_NOT_H; f = mo & ((p & K_NOT_A) >> 9);
    f |= mo & ((f & K_NOT_A) >> 9); f |= mo & ((f & K_NOT_A) >> 9);
    f |= mo & ((f & K_NOT_A) >> 9); f |= mo & ((f & K_NOT_A) >> 9);
    f |= mo & ((f & K_NOT_A) >> 9); if (((f & K_NOT_A) >> 9) & my) { fl |= f; ++rays; }

    *rays_out = rays;
    return fl;
}

static inline uint64_t neighbors8(uint64_t x) {
    const uint64_t lr = ((x & K_NOT_H) << 1) | ((x & K_NOT_A) >> 1);
    const uint64_t xlr = x | lr;
    return lr | (xlr << 8) | (xlr >> 8);
}

static inline uint64_t edge_wedge(uint64_t leg, uint64_t other) {
    return leg & ((((other << 1) & (other >> 1)) & 0x7E0000000000007EULL)
                | (((other << 8) & (other >> 8)) & 0x0081818181818100ULL));
}

static inline int cor_edge_chain(uint64_t bb) {
    static const int kC[4]  = {0, 7, 56, 63};
    static const int kD1[4] = {1, -1, 1, -1};
    static const int kD2[4] = {8, 8, -8, -8};
    int cnt = 0;
    for (int c = 0; c < 4; ++c) {
        if ((bb >> kC[c]) & 1ULL) {
            for (int k = 1; k <= 6; ++k) { if ((bb >> (kC[c] + k * kD1[c])) & 1ULL) ++cnt; else break; }
            for (int k = 1; k <= 6; ++k) { if ((bb >> (kC[c] + k * kD2[c])) & 1ULL) ++cnt; else break; }
        }
    }
    return cnt;
}

static inline uint64_t stab2d(uint64_t mine) {
    uint64_t st = 0ULL;
    for (int k = 0; k < 12; ++k) {
        const uint64_t n_ok  = 0x00000000000000FFULL | (st << 8);
        const uint64_t s_ok  = 0xFF00000000000000ULL | (st >> 8);
        const uint64_t w_ok  = 0x0101010101010101ULL | ((st & K_NOT_H) << 1);
        const uint64_t e_ok  = 0x8080808080808080ULL | ((st & K_NOT_A) >> 1);
        const uint64_t nw_ok = 0x01010101010101FFULL | ((st & K_NOT_H) << 9);
        const uint64_t se_ok = 0xFF80808080808080ULL | ((st & K_NOT_A) >> 9);
        const uint64_t ne_ok = 0x80808080808080FFULL | ((st & K_NOT_A) << 7);
        const uint64_t sw_ok = 0xFF01010101010101ULL | ((st & K_NOT_H) >> 7);
        const uint64_t nxt = mine & (n_ok | s_ok) & (w_ok | e_ok) & (nw_ok | se_ok) & (ne_ok | sw_ok);
        if (nxt == st) break;
        st = nxt;
    }
    return st;
}

static inline void compute_gauge_links(uint64_t my_bb, uint64_t opp_bb, int sq,
                                       uint64_t* m_opp, uint64_t* m_my, uint64_t* m_bi) {
    static const int8_t kDR[8] = {-1, -1, -1,  0, 0,  1, 1, 1};
    static const int8_t kDC[8] = {-1,  0,  1, -1, 1, -1, 0, 1};
    const int r0 = sq >> 3, c0 = sq & 7;
    uint64_t lo = 0ULL, lm = 0ULL, lb = 0ULL;
    for (int d = 0; d < 8; ++d) {
        const int dr = kDR[d], dc = kDC[d];
        int r = r0 + dr, c = c0 + dc;
        if ((r | c) & ~7) continue;
        const uint64_t b1 = 1ULL << ((r << 3) | c);
        int sm = (my_bb  & b1) != 0ULL;
        int so = (opp_bb & b1) != 0ULL;
        if (!(sm | so)) continue;
        for (;;) {
            r += dr; c += dc;
            if ((r | c) & ~7) break;
            const uint64_t bj = 1ULL << ((r << 3) | c);
            if (sm && so) lb |= bj;
            else if (so)  lo |= bj;
            else          lm |= bj;
            const int jm = (my_bb  & bj) != 0ULL;
            const int jo = (opp_bb & bj) != 0ULL;
            if (!(jm | jo)) break;
            sm |= jm; so |= jo;
        }
    }
    *m_opp = lo; *m_my = lm; *m_bi = lb;
}

// -----------------------------------------------------------------------------
// Static Geometry Tables & Model Weights
// -----------------------------------------------------------------------------
static float   g_params[TOTAL_PARAMS];
static uint8_t g_sq_orbit[64];
static float   g_ana64[ANA_OPS][4096];
static uint8_t g_reg_len[NUM_REGS];
static uint8_t g_reg_sq[NUM_REGS][16];
static uint8_t g_reg_slot[NUM_REGS][16];
static uint8_t g_reg_type[NUM_REGS];
static uint8_t g_macro_orb[NUM_REGS][NUM_REGS];
static int8_t  g_sq_q_idx[64];
static uint8_t g_sq_e_cnt[64];
static uint8_t g_sq_e_idx[64][2];
static uint8_t g_sq_dc_cnt[64];
static uint8_t g_sq_dc_idx[64][2];
static uint8_t g_vc_idx[64][VC_CHANS][2];
static float   g_vc_wt[64][VC_CHANS][2];
static float   g_log_sz[65];

// Parameter Offsets (H4 spec_id = 4)
typedef struct {
    int mqk_abw, mqk_ang, vscale, rv, ue, uoq, uok, wg;
    int beta, omega, gamma, omega_mix, gamma_mix;
    int pin, wup, bup, wdn, bdn, qout, bout;
} BlkOff;

static struct {
    int off_tile, off_hopf, off_orbit;
    BlkOff blk[STAGES];
    int off_wvc, off_omvc, off_gamvc, off_vrot_vc;
    int off_vrot;
    int off_mtype, off_m_mqk_abw, off_m_mqk_ang, off_m_vscale, off_m_rv, off_m_emacro;
    int off_m_beta, off_m_omega, off_m_gamma, off_m_omega_mix, off_m_gamma_mix;
    int off_m_pin, off_m_pphi, off_m_wup, off_m_bup, off_m_wdn, off_m_bdn, off_m_qout, off_m_bout;
    int off_vthin, off_vmar, off_wvp, off_wmp, off_wvphi, off_bv2, off_wmphi, off_bm2;
    int off_wvfg, off_wvfb, off_wv2r;
    int off_bpol, off_cp_self, off_cp_qin, off_cp_qout, off_cp_e, off_cp_dc;
    int off_greg, off_wpmfin, off_wpskip, off_bp1, off_upfg, off_vpfg;
    int off_wp2, off_bp2, off_wpass, off_bpass, off_wleg, off_cleg, off_aleg;
} g_off;

// Precomputed CPU Model Arrays (natural log base!)
static float g_tile_orb[DED_TILES * ORBITS * D_DIM];
static float g_efull[STAGES][H_HEADS * 4096];
static float g_wg[STAGES][H_HEADS * GAUGE_LINKS];
static float g_mqk[STAGES][H_HEADS * 9];
static float g_vmat[STAGES][H_HEADS * 9];
static float g_com_a[STAGES][H_HEADS], g_gam_a[STAGES][H_HEADS];
static float g_com_m[STAGES][H_HEADS], g_gam_m[STAGES][H_HEADS];
static float g_pin_mid[STAGES][R_AX * D_DIM], g_pin_s0[STAGES][R_AX * D_DIM];
static float g_wvc[H_HEADS * VC_CHANS], g_com_vc[H_HEADS], g_gam_vc[H_HEADS];
static float g_rmat_vc[VC_COR_SLOTS * H_HEADS * 9];
static float g_rmat[NUM_SLOTS * H_HEADS * 9];
static float g_mqk_m[H_HEADS * 9], g_vmat_m[H_HEADS * 9], g_emacro_m[H_HEADS * MACRO_ORBS];
static float g_com_ma[H_HEADS], g_gam_ma[H_HEADS], g_com_mm[H_HEADS], g_gam_mm[H_HEADS];
static float g_w_pself[POL_HID * D_DIM], g_w_pqin[POL_HID * D_DIM], g_w_pqout[POL_HID * D_DIM];
static float g_w_pe[POL_HID * D_DIM], g_w_pdc[POL_HID * D_DIM];
static float g_w_pfg[POL_HID * PHASE_DIM];
static float g_palph[4][POL_HID];
static float g_alpha_leg;

// -----------------------------------------------------------------------------
// Pre-Packed WebGL2 Static Texture Buffers (RGBA32F, read directly from WASM!)
// -----------------------------------------------------------------------------
static float tex_tile_orb[24 * 30 * 4];       // W=30, H=24
static float tex_hopf[24 * 18 * 4];           // W=18, H=24
static float tex_efull[STAGES * 24 * 64 * 16 * 4]; // W=16 (j4), H=3072 (st*24*64 + h*64 + i)
static float tex_attn_p[72 * 8 * 4];          // W=8, H=72 (0..23 st0, 24..47 st1, 48..71 macro)
static float tex_pin_s0[32 * 24 * 4];         // W=24 (h), H=32 (st*16 + r)
static float tex_pin_mid[32 * 24 * 4];        // W=24 (h), H=32 (st*16 + r)
static float tex_wup[96 * 5 * 4];             // W=5 (r4=0..3 + bup), H=96 (st*48 + u)
static float tex_wdn[98 * 4 * 4];             // W=4 (r4), H=98 (st*49 + u=0..47, +48=bdn)
static float tex_qout[48 * 13 * 4];           // W=13 (3*4 + bout), H=48 (st*24 + h)
static float tex_rmat[23 * 24 * 3 * 4];       // W=3, H=552 (slot*24 + h; 0..5=vc_cor, 6..22=rmat)
static float tex_wvc[24 * 2 * 4];             // W=2, H=24
static float tex_reg_tab[15 * 16 * 4];        // W=16 (k), H=15 (reg): (sq, vc_slot, fin_slot, len)
static float tex_vc_tab[64 * 7 * 4];          // W=7 (c), H=64 (sq): (n0, w0, n1, w1)
static float tex_mtype[24 * 5 * 4];           // W=5 (rt), H=24 (h)
static float tex_emacro[24 * 11 * 4];         // W=11 (o4), H=24 (h)
static float tex_morb[15 * 16 * 4];           // W=16 (j), H=15 (i): (orb_idx, 0, 0, 0)
static float tex_m_pin[12 * 48 * 4];          // W=48 (0..23 mid, 24..47 s0), H=12 (ra)
static float tex_m_pphi[12 * 4 * 4];          // W=4 (p4), H=12 (ra)
static float tex_m_wup[32 * 4 * 4];           // W=4 (0..2 wup, 3 bup), H=32 (u)
static float tex_m_wdn[33 * 3 * 4];           // W=3 (r4), H=33 (0..31 wdn, 32 bdn)
static float tex_m_qout[24 * 10 * 4];         // W=10 (3*3 + bout), H=24 (h)
static float tex_vhead[24 * 54 * 4];          // W=54 (k=0..8 * 6 + r=0..5), H=24 (h)
static float tex_vmnorm[6 * 4 * 4];           // W=4 (m4), H=6 (r=0..5)
static float tex_vphi[18 * 4 * 4];            // W=4, H=18 (0..3 Wvp, 4..5 Wmp, 6..9 Wvfg, 10..13 Wvfb, 14 Wvphi, 15 Wmphi, 16 scalars, 17 Wv2r)
static float tex_wpol[80 * 24 * 4];           // W=24 (h), H=80 (m=0..4 * 16 + j)
static float tex_pol_misc[44 * 4 * 4];        // W=4, H=44 (0..15 W_pfg, 16..19 palph[0..3], 20..35 W_pmfin, 36..39 bp1/wp2/scalars, ...)
static float tex_pol_skip[16 * 2 * 4];        // W=2, H=16 (x=0: wpskip[0..3], x=1: wpskip[4], bp1, wp2, 0)
static float tex_wleg_pass[2 * 24 * 4];       // W=24 (h), H=2 (y=0 w_leg, y=1 w_pass)
static float tex_sq_reg[2 * 64 * 4];          // W=64 (sq), H=2 (y=0: qi,ec,e0,e1; y=1: dc,d0,d1,0)

// -----------------------------------------------------------------------------
// Shared Batch I/O Buffers (WASM <-> WebGL2 / JS)
// -----------------------------------------------------------------------------
static uint64_t g_batch_my[MAX_BATCH];
static uint64_t g_batch_opp[MAX_BATCH];
static float    g_gpu_ded_feat[MAX_BATCH * 5 * 64 * 4];  // W=64, H=B*5 RGBA32F
static float    g_gpu_phi[MAX_BATCH * 4 * 4];            // W=4,  H=B   RGBA32F
static uint32_t g_gpu_gauge[MAX_BATCH * 2 * 64 * 4];     // W=64, H=B*2 RGBA32UI
static float    g_batch_logits[MAX_BATCH * 65];
static float    g_batch_val[MAX_BATCH];
static float    g_batch_mar[MAX_BATCH];
static float    g_gpu_readback[MAX_BATCH * 17 * 4];      // W=17, H=B   RGBA32F

// CPU Scratch buffers for Layer-0 + Forward
static uint8_t  g_l0_tile[MAX_BATCH][64];
static float    g_l0_df[MAX_BATCH][64 * HOPF_FEATS];
static float    g_l0_phi[MAX_BATCH][PHASE_DIM];
static uint64_t g_l0_gauge[MAX_BATCH][64 * GAUGE_LINKS];

// -----------------------------------------------------------------------------
// Init Geometry Tables (Exact Match to InitHostGeoTables in marsv4_cpu_ref.h)
// -----------------------------------------------------------------------------
static void invert_real64(const double A_in[64][64], double inv_out[64][64]) {
    static double aug[64][128];
    for (int i = 0; i < 64; ++i) {
        for (int j = 0; j < 64; ++j) { aug[i][j] = A_in[i][j]; aug[i][64 + j] = (i == j) ? 1.0 : 0.0; }
    }
    for (int c = 0; c < 64; ++c) {
        int piv = c;
        for (int r = c + 1; r < 64; ++r)
            if (m_fabs(aug[r][c]) > m_fabs(aug[piv][c])) piv = r;
        if (piv != c) {
            for (int k = 0; k < 128; ++k) { double tmp = aug[c][k]; aug[c][k] = aug[piv][k]; aug[piv][k] = tmp; }
        }
        const double inv_p = 1.0 / aug[c][c];
        for (int k = c; k < 128; ++k) aug[c][k] *= inv_p;
        for (int r = 0; r < 64; ++r) {
            if (r == c) continue;
            const double f = aug[r][c];
            if (f != 0.0) for (int k = c; k < 128; ++k) aug[r][k] -= f * aug[c][k];
        }
    }
    for (int i = 0; i < 64; ++i)
        for (int j = 0; j < 64; ++j) inv_out[i][j] = aug[i][64 + j];
}

static void invert_cplx_real64(const double Ar[64][64], double om, double real_out[64][64]) {
    static double M[64][64], Minv[64][64];
    for (int i = 0; i < 64; ++i) {
        for (int j = 0; j < 64; ++j) {
            double s = (i == j) ? (om * om) : 0.0;
            for (int k = 0; k < 64; ++k) s += Ar[i][k] * Ar[k][j];
            M[i][j] = s;
        }
    }
    invert_real64(M, Minv);
    for (int i = 0; i < 64; ++i) {
        for (int j = 0; j < 64; ++j) {
            double s = 0.0;
            for (int k = 0; k < 64; ++k) s += Minv[i][k] * Ar[k][j];
            real_out[i][j] = s;
        }
    }
}

static void init_geo_tables(void) {
    static int inited = 0;
    if (inited) return;
    inited = 1;

    for (int s = 0; s <= 64; ++s) g_log_sz[s] = (float)(m_logd(1.0 + (double)s) / 4.2);

    static const int kRowOff[4] = {0, 4, 7, 9};
    for (int sq = 0; sq < 64; ++sq) {
        int r = sq >> 3, c = sq & 7;
        int a = (r < 7 - r) ? r : (7 - r);
        int b = (c < 7 - c) ? c : (7 - c);
        if (a > b) { int t = a; a = b; b = t; }
        g_sq_orbit[sq] = (uint8_t)(kRowOff[a] + (b - a));
    }

    zero_bytes(g_reg_len, sizeof(g_reg_len));
    zero_bytes(g_reg_sq, sizeof(g_reg_sq));
    zero_bytes(g_reg_slot, sizeof(g_reg_slot));
    for (int i = 0; i < 64; ++i) g_sq_q_idx[i] = -1;
    zero_bytes(g_sq_e_cnt, sizeof(g_sq_e_cnt));
    zero_bytes(g_sq_e_idx, sizeof(g_sq_e_idx));
    zero_bytes(g_sq_dc_cnt, sizeof(g_sq_dc_cnt));
    zero_bytes(g_sq_dc_idx, sizeof(g_sq_dc_idx));

    static const int kCr[4] = {0, 0, 7, 7}, kCc[4] = {0, 7, 7, 0};
    static const int kDr[4] = {1, 1, -1, -1}, kDc[4] = {1, -1, -1, 1};
    static const int kCornerSlot[3][3] = {{0, 1, 3}, {1, 2, 4}, {3, 4, 5}};
    for (int q = 0; q < 4; ++q) {
        int idx_in = 0, idx_out = 0;
        for (int a = 0; a < 3; ++a) {
            for (int b = 0; b < 3; ++b) {
                int r = kCr[q] + kDr[q] * a, c = kCc[q] + kDc[q] * b;
                int sq = r * 8 + c;
                uint8_t sl = (uint8_t)kCornerSlot[a][b];
                if (a <= 1 && b <= 1) {
                    g_reg_sq[q][idx_in] = (uint8_t)sq;
                    g_reg_slot[q][idx_in] = sl;
                    ++idx_in;
                } else {
                    g_reg_sq[4 + q][idx_out] = (uint8_t)sq;
                    g_reg_slot[4 + q][idx_out] = sl;
                    ++idx_out;
                }
                g_sq_q_idx[sq] = (int8_t)q;
            }
        }
        g_reg_len[q] = (uint8_t)idx_in;
        g_reg_len[4 + q] = (uint8_t)idx_out;
    }

    for (int t = 0; t < 8; ++t) {
        int mn = (t < 7 - t) ? t : (7 - t);
        uint8_t sl = (uint8_t)(6 + mn);
        int sqs[4] = {t, t * 8 + 7, 56 + (7 - t), (7 - t) * 8};
        for (int e = 0; e < 4; ++e) {
            int reg = 8 + e;
            g_reg_sq[reg][t] = (uint8_t)sqs[e];
            g_reg_slot[reg][t] = sl;
            g_reg_len[reg] = 8;
            int cnt = g_sq_e_cnt[sqs[e]];
            g_sq_e_idx[sqs[e]][cnt] = (uint8_t)reg;
            g_sq_e_cnt[sqs[e]] = (uint8_t)(cnt + 1);
        }
    }

    for (int t = 0; t < 8; ++t) {
        int mn = (t < 7 - t) ? t : (7 - t);
        uint8_t sl = (uint8_t)(10 + mn);
        int sq0 = t * 8 + t, sq1 = t * 8 + (7 - t);
        g_reg_sq[12][t] = (uint8_t)sq0; g_reg_slot[12][t] = sl; g_reg_len[12] = 8;
        g_reg_sq[13][t] = (uint8_t)sq1; g_reg_slot[13][t] = sl; g_reg_len[13] = 8;
        g_sq_dc_idx[sq0][g_sq_dc_cnt[sq0]++] = 12;
        g_sq_dc_idx[sq1][g_sq_dc_cnt[sq1]++] = 13;
    }

    int ci = 0;
    for (int r = 2; r <= 5; ++r) {
        for (int c = 2; c <= 5; ++c) {
            int sq = r * 8 + c;
            int a = ((r < 7 - r) ? r : (7 - r)) - 2;
            int b = ((c < 7 - c) ? c : (7 - c)) - 2;
            if (a > b) { int t = a; a = b; b = t; }
            uint8_t sl = (uint8_t)(14 + (a == 0 ? b : 2));
            g_reg_sq[14][ci] = (uint8_t)sq;
            g_reg_slot[14][ci] = sl;
            ++ci;
            g_sq_dc_idx[sq][g_sq_dc_cnt[sq]++] = 14;
        }
    }
    g_reg_len[14] = 16;

    for (int r = 0; r < NUM_REGS; ++r)
        g_reg_type[r] = (uint8_t)((r < 4) ? 0 : ((r < 8) ? 1 : ((r < 12) ? 2 : ((r < 14) ? 3 : 4))));

    uint64_t reg_mask[NUM_REGS];
    for (int r = 0; r < NUM_REGS; ++r) {
        reg_mask[r] = 0ULL;
        for (int k = 0; k < g_reg_len[r]; ++k) reg_mask[r] |= (1ULL << g_reg_sq[r][k]);
    }
    int reg_perm[8][NUM_REGS];
    for (int sym = 0; sym < 8; ++sym) {
        for (int r = 0; r < NUM_REGS; ++r) {
            uint64_t mapped = 0ULL;
            for (int k = 0; k < g_reg_len[r]; ++k) {
                int sq = g_reg_sq[r][k];
                int rr = sq >> 3, cc = sq & 7;
                if (sym & 1) cc = 7 - cc;
                if (sym & 2) rr = 7 - rr;
                if (sym & 4) { int t = rr; rr = cc; cc = t; }
                mapped |= (1ULL << ((rr << 3) | cc));
            }
            int found = 0;
            for (int r2 = 0; r2 < NUM_REGS; ++r2) if (reg_mask[r2] == mapped) { found = r2; break; }
            reg_perm[sym][r] = found;
        }
    }
    for (int i = 0; i < NUM_REGS; ++i) for (int j = 0; j < NUM_REGS; ++j) g_macro_orb[i][j] = 255;
    int n_morb = 0;
    for (int i = 0; i < NUM_REGS; ++i) {
        for (int j = 0; j < NUM_REGS; ++j) {
            if (g_macro_orb[i][j] != 255) continue;
            for (int sym = 0; sym < 8; ++sym)
                g_macro_orb[reg_perm[sym][i]][reg_perm[sym][j]] = (uint8_t)n_morb;
            ++n_morb;
        }
    }

    zero_bytes(g_vc_idx, sizeof(g_vc_idx));
    zero_bytes(g_vc_wt, sizeof(g_vc_wt));
    for (int i = 0; i < 64; ++i) {
        int r = i >> 3, c = i & 7;
        int q = (r < 4) ? ((c < 4) ? 0 : 1) : ((c >= 4) ? 2 : 3);
        g_vc_idx[i][0][0] = (uint8_t)q;           g_vc_wt[i][0][0] = 1.0f;
        g_vc_idx[i][1][0] = (uint8_t)(4 + q);     g_vc_wt[i][1][0] = 1.0f;
        g_vc_idx[i][2][0] = (uint8_t)((q + 1)&3); g_vc_wt[i][2][0] = 0.5f;
        g_vc_idx[i][2][1] = (uint8_t)((q + 3)&3); g_vc_wt[i][2][1] = 0.5f;
        g_vc_idx[i][3][0] = (uint8_t)((q + 2)&3); g_vc_wt[i][3][0] = 1.0f;
        if (g_sq_e_cnt[i] == 1) {
            g_vc_idx[i][4][0] = g_sq_e_idx[i][0]; g_vc_wt[i][4][0] = 1.0f;
        } else if (g_sq_e_cnt[i] == 2) {
            g_vc_idx[i][4][0] = g_sq_e_idx[i][0]; g_vc_wt[i][4][0] = 0.5f;
            g_vc_idx[i][4][1] = g_sq_e_idx[i][1]; g_vc_wt[i][4][1] = 0.5f;
        } else {
            g_vc_idx[i][4][0] = (uint8_t)(8 + q);           g_vc_wt[i][4][0] = 0.5f;
            g_vc_idx[i][4][1] = (uint8_t)(8 + ((q + 3)&3)); g_vc_wt[i][4][1] = 0.5f;
        }
        g_vc_idx[i][5][0] = 15; g_vc_wt[i][5][0] = 1.0f;
        g_vc_idx[i][6][0] = 16; g_vc_wt[i][6][0] = 1.0f;
    }

    // 11 analytical PDE operators + Lowdin orthonormalization (exact FP64)
    static double Ao[64][64], Ad[64][64], D02[64][64], D22[64][64], Akn[64][64];
    static double LoN[64][64], LdN[64][64], LoD[64][64], LdD[64][64];
    static double raw_ops[ANA_OPS][4096], M[64][64], G[64][64];
    zero_bytes(Ao, sizeof(Ao)); zero_bytes(Ad, sizeof(Ad));
    zero_bytes(D02, sizeof(D02)); zero_bytes(D22, sizeof(D22)); zero_bytes(Akn, sizeof(Akn));
    zero_bytes(raw_ops, sizeof(raw_ops));
    for (int i = 0; i < 64; ++i) {
        int ri = i >> 3, ci0 = i & 7;
        double do_s = 0.0, dd_s = 0.0;
        for (int j = 0; j < 64; ++j) {
            int rj = j >> 3, cj0 = j & 7;
            int dr = ri - rj; if (dr < 0) dr = -dr;
            int dc = ci0 - cj0; if (dc < 0) dc = -dc;
            if (dr + dc == 1)                                      { Ao[i][j] = 1.0; do_s += 1.0; }
            else if (dr == 1 && dc == 1)                           { Ad[i][j] = 1.0; dd_s += 1.0; }
            else if ((dr == 2 && dc == 0) || (dr == 0 && dc == 2)) { D02[i][j] = 1.0; }
            else if (dr == 2 && dc == 2)                           { D22[i][j] = 1.0; }
            else if ((dr == 2 && dc == 1) || (dr == 1 && dc == 2)) { Akn[i][j] = 1.0; }
        }
        for (int j = 0; j < 64; ++j) {
            LoN[i][j] = (i == j ? do_s : 0.0) - Ao[i][j];
            LdN[i][j] = (i == j ? dd_s : 0.0) - Ad[i][j];
            LoD[i][j] = (i == j ? 4.0  : 0.0) - Ao[i][j];
            LdD[i][j] = (i == j ? 4.0  : 0.0) - Ad[i][j];
        }
    }
    for (int i = 0; i < 64; ++i) {
        raw_ops[0][i * 64 + i] = 1.0;
        for (int j = 0; j < 64; ++j) {
            raw_ops[1][i*64+j] = Ao[i][j]; raw_ops[2][i*64+j] = Ad[i][j];
            raw_ops[3][i*64+j] = D02[i][j]; raw_ops[4][i*64+j] = D22[i][j];
            raw_ops[5][i*64+j] = Akn[i][j];
        }
    }
    for (int i = 0; i < 64; ++i) for (int j = 0; j < 64; ++j) M[i][j] = (i==j?0.5:0.0) + LoN[i][j] + 0.25*LdN[i][j];
    invert_real64(M, G); for (int i=0;i<64;++i) for (int j=0;j<64;++j) raw_ops[6][i*64+j] = G[i][j];
    for (int i = 0; i < 64; ++i) for (int j = 0; j < 64; ++j) M[i][j] = (i==j?0.5:0.0) + LoD[i][j] + 0.25*LdD[i][j];
    invert_real64(M, G); for (int i=0;i<64;++i) for (int j=0;j<64;++j) raw_ops[7][i*64+j] = G[i][j];
    for (int i = 0; i < 64; ++i) for (int j = 0; j < 64; ++j) M[i][j] = (i==j?0.25:0.0) + LoN[i][j] - 0.5*LdN[i][j];
    invert_cplx_real64(M, 0.0625, G); for (int i=0;i<64;++i) for (int j=0;j<64;++j) raw_ops[8][i*64+j] = G[i][j];
    for (int i = 0; i < 64; ++i) for (int j = 0; j < 64; ++j) M[i][j] = (i==j?1.0:0.0) + 0.25*Ao[i][j];
    invert_real64(M, G); for (int i=0;i<64;++i) for (int j=0;j<64;++j) raw_ops[9][i*64+j] = G[i][j];
    for (int i = 0; i < 64; ++i) for (int j = 0; j < 64; ++j) M[i][j] = (i==j?1.0:0.0) + 0.25*Ad[i][j];
    invert_real64(M, G); for (int i=0;i<64;++i) for (int j=0;j<64;++j) raw_ops[10][i*64+j] = G[i][j];

    for (int r = 0; r < ANA_OPS; ++r) {
        for (int i = 0; i < 64; ++i) {
            double mu = 0.0;
            for (int j = 0; j < 64; ++j) mu += raw_ops[r][i*64+j];
            mu /= 64.0;
            for (int j = 0; j < 64; ++j) raw_ops[r][i*64+j] -= mu;
        }
        double v2 = 0.0;
        for (int p = 0; p < 4096; ++p) v2 += raw_ops[r][p] * raw_ops[r][p];
        double inv = 1.0 / m_sqrt(v2 / 4096.0);
        for (int p = 0; p < 4096; ++p) raw_ops[r][p] *= inv;
    }
    double Sgram[ANA_OPS][ANA_OPS], Vev[ANA_OPS][ANA_OPS];
    for (int i = 0; i < ANA_OPS; ++i) {
        for (int j = 0; j < ANA_OPS; ++j) {
            Vev[i][j] = (i == j) ? 1.0 : 0.0;
            double s = 0.0;
            for (int p = 0; p < 4096; ++p) s += raw_ops[i][p] * raw_ops[j][p];
            Sgram[i][j] = s / 4096.0;
        }
    }
    for (int sweep = 0; sweep < 60; ++sweep) {
        for (int p = 0; p < ANA_OPS; ++p) {
            for (int q = p + 1; q < ANA_OPS; ++q) {
                double apq = Sgram[p][q];
                if (m_fabs(apq) < 1e-15) continue;
                double tau = (Sgram[q][q] - Sgram[p][p]) / (2.0 * apq);
                double t = (tau >= 0.0 ? 1.0 : -1.0) / (m_fabs(tau) + m_sqrt(1.0 + tau * tau));
                double c = 1.0 / m_sqrt(1.0 + t * t), s = t * c;
                double app = Sgram[p][p] - t * apq, aqq = Sgram[q][q] + t * apq;
                Sgram[p][p] = app; Sgram[q][q] = aqq; Sgram[p][q] = Sgram[q][p] = 0.0;
                for (int k = 0; k < ANA_OPS; ++k) {
                    if (k != p && k != q) {
                        double akp = Sgram[k][p], akq = Sgram[k][q];
                        Sgram[k][p] = Sgram[p][k] = c * akp - s * akq;
                        Sgram[k][q] = Sgram[q][k] = s * akp + c * akq;
                    }
                    double vkp = Vev[k][p], vkq = Vev[k][q];
                    Vev[k][p] = c * vkp - s * vkq;
                    Vev[k][q] = s * vkp + c * vkq;
                }
            }
        }
    }
    double Sinv_half[ANA_OPS][ANA_OPS];
    zero_bytes(Sinv_half, sizeof(Sinv_half));
    for (int i = 0; i < ANA_OPS; ++i)
        for (int j = 0; j < ANA_OPS; ++j)
            for (int k = 0; k < ANA_OPS; ++k) {
                double ev = Sgram[k][k] > 1e-12 ? Sgram[k][k] : 1e-12;
                Sinv_half[i][j] += Vev[i][k] * (1.0 / m_sqrt(ev)) * Vev[j][k];
            }
    for (int r = 0; r < ANA_OPS; ++r) {
        for (int p = 0; p < 4096; ++p) {
            double v = 0.0;
            for (int k = 0; k < ANA_OPS; ++k) v += Sinv_half[r][k] * raw_ops[k][p];
            g_ana64[r][p] = (float)v;
        }
    }
}

static int init_offsets(void) {
    int cur = 0;
    #define ADD(sz) (cur += (sz), cur - (sz))
    g_off.off_tile  = ADD(DED_TILES * D_DIM);
    g_off.off_hopf  = ADD(HOPF_FEATS * D_DIM);
    g_off.off_orbit = ADD(ORBITS * D_DIM);
    for (int st = 0; st < STAGES; ++st) {
        BlkOff* b = &g_off.blk[st];
        b->mqk_abw   = ADD(H_HEADS * 5);
        b->mqk_ang   = ADD(H_HEADS * 2);
        b->vscale    = ADD(H_HEADS);
        b->rv        = ADD(H_HEADS * 3);
        b->ue        = ADD(H_HEADS * R_E);
        b->uoq       = ADD(H_HEADS * R_O * ORBITS);
        b->uok       = ADD(H_HEADS * R_O * ORBITS);
        b->wg        = ADD(H_HEADS * GAUGE_LINKS);
        b->beta      = ADD(H_HEADS);
        b->omega     = ADD(H_HEADS);
        b->gamma     = ADD(H_HEADS);
        b->omega_mix = ADD(H_HEADS);
        b->gamma_mix = ADD(H_HEADS);
        b->pin       = ADD(R_AX * (2 * D_DIM));
        b->wup       = ADD(D_HID * R_AX);
        b->bup       = ADD(D_HID);
        b->wdn       = ADD(R_AX * D_HID);
        b->bdn       = ADD(R_AX);
        b->qout      = ADD(D_DIM * R_AX);
        b->bout      = ADD(D_DIM);
    }
    g_off.off_wvc     = ADD(H_HEADS * VC_CHANS);
    g_off.off_omvc    = ADD(H_HEADS);
    g_off.off_gamvc   = ADD(H_HEADS);
    g_off.off_vrot_vc = ADD(VC_COR_SLOTS * H_HEADS * 3);
    g_off.off_vrot    = ADD(NUM_SLOTS * H_HEADS * 3);

    g_off.off_mtype       = ADD(REG_TYPES * D_DIM);
    g_off.off_m_mqk_abw   = ADD(H_HEADS * 5);
    g_off.off_m_mqk_ang   = ADD(H_HEADS * 2);
    g_off.off_m_vscale    = ADD(H_HEADS);
    g_off.off_m_rv        = ADD(H_HEADS * 3);
    g_off.off_m_emacro    = ADD(H_HEADS * MACRO_ORBS);
    g_off.off_m_beta      = ADD(H_HEADS);
    g_off.off_m_omega     = ADD(H_HEADS);
    g_off.off_m_gamma     = ADD(H_HEADS);
    g_off.off_m_omega_mix = ADD(H_HEADS);
    g_off.off_m_gamma_mix = ADD(H_HEADS);
    g_off.off_m_pin       = ADD(R_AX_M * (2 * D_DIM));
    g_off.off_m_pphi      = ADD(R_AX_M * PHASE_DIM);
    g_off.off_m_wup       = ADD(D_HID_M * R_AX_M);
    g_off.off_m_bup       = ADD(D_HID_M);
    g_off.off_m_wdn       = ADD(R_AX_M * D_HID_M);
    g_off.off_m_bdn       = ADD(R_AX_M);
    g_off.off_m_qout      = ADD(D_DIM * R_AX_M);
    g_off.off_m_bout      = ADD(D_DIM);

    g_off.off_vthin = ADD(R_V * VAL_FEAT);
    g_off.off_vmar  = ADD(R_M * VAL_FEAT);
    g_off.off_wvp   = ADD(R_V * (1 + PHASE_DIM));
    g_off.off_wmp   = ADD(R_M * (1 + PHASE_DIM));
    g_off.off_wvphi = ADD(PHASE_DIM);
    g_off.off_bv2   = ADD(1);
    g_off.off_wmphi = ADD(PHASE_DIM);
    g_off.off_bm2   = ADD(1);
    g_off.off_wvfg  = ADD(R_V * PHASE_DIM);
    g_off.off_wvfb  = ADD(R_V * PHASE_DIM);
    g_off.off_wv2r  = ADD(R_V);

    g_off.off_bpol    = ADD(R_PB * D_DIM);
    g_off.off_cp_self = ADD(POL_HID * R_PB);
    g_off.off_cp_qin  = ADD(POL_HID * R_PB);
    g_off.off_cp_qout = ADD(POL_HID * R_PB);
    g_off.off_cp_e    = ADD(POL_HID * R_PB);
    g_off.off_cp_dc   = ADD(POL_HID * R_PB);
    g_off.off_greg    = ADD(4 * POL_HID);
    g_off.off_wpmfin  = ADD(POL_HID * R_V);
    g_off.off_wpskip  = ADD(POL_HID * POL_SKIP);
    g_off.off_bp1     = ADD(POL_HID);
    g_off.off_upfg    = ADD(POL_HID * R_PFG);
    g_off.off_vpfg    = ADD(R_PFG * POL_PH_DIM);
    g_off.off_wp2     = ADD(POL_HID);
    g_off.off_bp2     = ADD(1);
    g_off.off_wpass   = ADD(D_DIM);
    g_off.off_bpass   = ADD(1);
    g_off.off_wleg    = ADD(D_DIM);
    g_off.off_cleg    = ADD(QUAD_DIM);
    g_off.off_aleg    = ADD(1);
    #undef ADD
    return cur;
}

static void build_rot3(const float* v, float scale, float* m) {
    float vx = v[0], vy = v[1], vz = v[2];
    float td = 2.0f / (1.0f + vx*vx + vy*vy + vz*vz);
    m[0] = scale * (1.0f - td*(vy*vy + vz*vz)); m[1] = scale * td*(vx*vy - vz);             m[2] = scale * td*(vx*vz + vy);
    m[3] = scale * td*(vx*vy + vz);             m[4] = scale * (1.0f - td*(vx*vx + vz*vz)); m[5] = scale * td*(vy*vz - vx);
    m[6] = scale * td*(vx*vz - vy);             m[7] = scale * td*(vy*vz + vx);             m[8] = scale * (1.0f - td*(vx*vx + vy*vy));
}

static void build_mqk(const float* abw, const float* ang, float beta, float* out) {
    float a_m = abw[0], b_m = abw[1], wx = abw[2], wy = abw[3], wz = abw[4];
    double sth, cth, sph, cph;
    m_sincosd((double)ang[0], &sth, &cth);
    m_sincosd((double)ang[1], &sph, &cph);
    float nx = (float)(sth * cph), ny = (float)(sth * sph), nz = (float)cth;
    float s[9] = {
        a_m + b_m*nx*nx, b_m*nx*ny - wz,  b_m*nx*nz + wy,
        b_m*ny*nx + wz,  a_m + b_m*ny*ny, b_m*ny*nz - wx,
        b_m*nz*nx - wy,  b_m*nz*ny + wx,  a_m + b_m*nz*nz
    };
    for (int k = 0; k < 9; ++k) out[k] = beta * s[k];
}

static void expand_pol(int off_c, float* dst) {
    zero_bytes(dst, (size_t)(POL_HID * D_DIM) * 4);
    for (int j = 0; j < POL_HID; ++j)
        for (int d = 0; d < D_DIM; ++d) {
            float acc = 0.0f;
            for (int r = 0; r < R_PB; ++r)
                acc += g_params[off_c + j * R_PB + r] * g_params[g_off.off_bpol + r * D_DIM + d];
            dst[j * D_DIM + d] = acc;
        }
}

static void pack_gpu_textures(void) {
    const float* P = g_params;
    zero_bytes(tex_tile_orb, sizeof(tex_tile_orb));
    for (int h = 0; h < H_HEADS; ++h)
        for (int to = 0; to < DED_TILES * ORBITS; ++to) {
            float* d = &tex_tile_orb[(h * 30 + to) * 4];
            d[0] = g_tile_orb[to * D_DIM + h*3 + 0];
            d[1] = g_tile_orb[to * D_DIM + h*3 + 1];
            d[2] = g_tile_orb[to * D_DIM + h*3 + 2];
        }
    zero_bytes(tex_hopf, sizeof(tex_hopf));
    for (int h = 0; h < H_HEADS; ++h)
        for (int f = 0; f < HOPF_FEATS; ++f) {
            float* d = &tex_hopf[(h * 18 + f) * 4];
            d[0] = P[g_off.off_hopf + f * D_DIM + h*3 + 0];
            d[1] = P[g_off.off_hopf + f * D_DIM + h*3 + 1];
            d[2] = P[g_off.off_hopf + f * D_DIM + h*3 + 2];
        }
    // tex_efull: W=16 (j4), H=2*24*64=3072
    for (int st = 0; st < STAGES; ++st)
        for (int h = 0; h < H_HEADS; ++h)
            for (int i = 0; i < 64; ++i) {
                int y = (st * H_HEADS + h) * 64 + i;
                const float* src = &g_efull[st][(h * 64 + i) * 64];
                float* dst = &tex_efull[y * 64];
                for (int j = 0; j < 64; ++j) dst[j] = src[j];
            }
    // tex_attn_p: W=8, H=72 (0..23 st0, 24..47 st1, 48..71 macro)
    zero_bytes(tex_attn_p, sizeof(tex_attn_p));
    for (int st = 0; st < STAGES; ++st) {
        for (int h = 0; h < H_HEADS; ++h) {
            float* row = &tex_attn_p[(st * H_HEADS + h) * 32];
            const float* mq = &g_mqk[st][h * 9];
            const float* vm = &g_vmat[st][h * 9];
            row[0]=mq[0]; row[1]=mq[1]; row[2]=mq[2]; row[3]=g_com_a[st][h];
            row[4]=mq[3]; row[5]=mq[4]; row[6]=mq[5]; row[7]=g_gam_a[st][h];
            row[8]=mq[6]; row[9]=mq[7]; row[10]=mq[8]; row[11]=g_com_m[st][h];
            row[12]=vm[0]; row[13]=vm[1]; row[14]=vm[2]; row[15]=g_gam_m[st][h];
            row[16]=vm[3]; row[17]=vm[4]; row[18]=vm[5]; row[19]=g_wg[st][h*3+0];
            row[20]=vm[6]; row[21]=vm[7]; row[22]=vm[8]; row[23]=g_wg[st][h*3+1];
            row[24]=g_wg[st][h*3+2]; row[25]=g_com_vc[h]; row[26]=g_gam_vc[h]; row[27]=0.0f;
        }
    }
    for (int h = 0; h < H_HEADS; ++h) {
        float* row = &tex_attn_p[(48 + h) * 32];
        const float* mq = &g_mqk_m[h * 9];
        const float* vm = &g_vmat_m[h * 9];
        row[0]=mq[0]; row[1]=mq[1]; row[2]=mq[2]; row[3]=g_com_ma[h];
        row[4]=mq[3]; row[5]=mq[4]; row[6]=mq[5]; row[7]=g_gam_ma[h];
        row[8]=mq[6]; row[9]=mq[7]; row[10]=mq[8]; row[11]=g_com_mm[h];
        row[12]=vm[0]; row[13]=vm[1]; row[14]=vm[2]; row[15]=g_gam_mm[h];
        row[16]=vm[3]; row[17]=vm[4]; row[18]=vm[5]; row[19]=0.0f;
        row[20]=vm[6]; row[21]=vm[7]; row[22]=vm[8]; row[23]=0.0f;
    }

    zero_bytes(tex_pin_s0, sizeof(tex_pin_s0));
    zero_bytes(tex_pin_mid, sizeof(tex_pin_mid));
    for (int st = 0; st < STAGES; ++st)
        for (int r = 0; r < R_AX; ++r)
            for (int h = 0; h < H_HEADS; ++h) {
                float* d0 = &tex_pin_s0[((st * R_AX + r) * H_HEADS + h) * 4];
                float* dm = &tex_pin_mid[((st * R_AX + r) * H_HEADS + h) * 4];
                for (int q = 0; q < 3; ++q) {
                    d0[q] = g_pin_s0[st][r * D_DIM + h*3 + q];
                    dm[q] = g_pin_mid[st][r * D_DIM + h*3 + q];
                }
            }

    zero_bytes(tex_wup, sizeof(tex_wup));
    zero_bytes(tex_wdn, sizeof(tex_wdn));
    zero_bytes(tex_qout, sizeof(tex_qout));
    for (int st = 0; st < STAGES; ++st) {
        const BlkOff* b = &g_off.blk[st];
        for (int u = 0; u < D_HID; ++u) {
            float* row = &tex_wup[(st * D_HID + u) * 20];
            for (int r = 0; r < R_AX; ++r) row[r] = P[b->wup + u * R_AX + r];
            row[16] = P[b->bup + u];
        }
        for (int u = 0; u < D_HID; ++u) {
            float* row = &tex_wdn[(st * 49 + u) * 16];
            for (int r = 0; r < R_AX; ++r) row[r] = P[b->wdn + r * D_HID + u];
        }
        float* brow = &tex_wdn[(st * 49 + 48) * 16];
        for (int r = 0; r < R_AX; ++r) brow[r] = P[b->bdn + r];

        for (int h = 0; h < H_HEADS; ++h) {
            float* row = &tex_qout[(st * H_HEADS + h) * 52];
            for (int q = 0; q < 3; ++q) {
                int d = h * 3 + q;
                for (int r = 0; r < R_AX; ++r) row[q * 16 + r] = P[b->qout + d * R_AX + r];
                row[48 + q] = P[b->bout + d];
            }
        }
    }

    // tex_rmat: W=3, H=23*24 (slots 0..5 = vc_cor, 6..22 = Rmat[0..16])
    zero_bytes(tex_rmat, sizeof(tex_rmat));
    for (int sl = 0; sl < VC_COR_SLOTS; ++sl)
        for (int h = 0; h < H_HEADS; ++h) {
            const float* m = &g_rmat_vc[(sl * H_HEADS + h) * 9];
            float* d = &tex_rmat[(sl * H_HEADS + h) * 12];
            d[0]=m[0]; d[1]=m[1]; d[2]=m[2]; d[4]=m[3]; d[5]=m[4]; d[6]=m[5]; d[8]=m[6]; d[9]=m[7]; d[10]=m[8];
        }
    for (int sl = 0; sl < NUM_SLOTS; ++sl)
        for (int h = 0; h < H_HEADS; ++h) {
            const float* m = &g_rmat[(sl * H_HEADS + h) * 9];
            float* d = &tex_rmat[((VC_COR_SLOTS + sl) * H_HEADS + h) * 12];
            d[0]=m[0]; d[1]=m[1]; d[2]=m[2]; d[4]=m[3]; d[5]=m[4]; d[6]=m[5]; d[8]=m[6]; d[9]=m[7]; d[10]=m[8];
        }

    zero_bytes(tex_wvc, sizeof(tex_wvc));
    for (int h = 0; h < H_HEADS; ++h)
        for (int c = 0; c < VC_CHANS; ++c) tex_wvc[h * 8 + c] = g_wvc[h * VC_CHANS + c];

    zero_bytes(tex_reg_tab, sizeof(tex_reg_tab));
    for (int reg = 0; reg < NUM_REGS; ++reg)
        for (int k = 0; k < g_reg_len[reg]; ++k) {
            float* d = &tex_reg_tab[(reg * 16 + k) * 4];
            int sl = g_reg_slot[reg][k];
            d[0] = (float)g_reg_sq[reg][k];
            d[1] = (float)((sl < VC_COR_SLOTS) ? sl : (VC_COR_SLOTS + sl));
            d[2] = (float)(VC_COR_SLOTS + sl);
            d[3] = (float)g_reg_len[reg];
        }

    zero_bytes(tex_vc_tab, sizeof(tex_vc_tab));
    for (int sq = 0; sq < 64; ++sq)
        for (int c = 0; c < VC_CHANS; ++c) {
            float* d = &tex_vc_tab[(sq * VC_CHANS + c) * 4];
            d[0] = (float)g_vc_idx[sq][c][0]; d[1] = g_vc_wt[sq][c][0];
            d[2] = (float)g_vc_idx[sq][c][1]; d[3] = g_vc_wt[sq][c][1];
        }

    zero_bytes(tex_mtype, sizeof(tex_mtype));
    for (int h = 0; h < H_HEADS; ++h)
        for (int rt = 0; rt < REG_TYPES; ++rt) {
            float* d = &tex_mtype[(h * REG_TYPES + rt) * 4];
            for (int q = 0; q < 3; ++q) d[q] = P[g_off.off_mtype + (rt * H_HEADS + h) * 3 + q];
        }
    for (int h = 0; h < H_HEADS; ++h)
        for (int o = 0; o < MACRO_ORBS; ++o) tex_emacro[h * 44 + o] = g_emacro_m[h * MACRO_ORBS + o];
    zero_bytes(tex_morb, sizeof(tex_morb));
    for (int i = 0; i < NUM_REGS; ++i)
        for (int j = 0; j < NUM_REGS; ++j) tex_morb[(i * 16 + j) * 4] = (float)g_macro_orb[i][j];

    zero_bytes(tex_m_pin, sizeof(tex_m_pin));
    for (int ra = 0; ra < R_AX_M; ++ra)
        for (int h = 0; h < H_HEADS; ++h) {
            float* dm = &tex_m_pin[(ra * 48 + h) * 4];
            float* d0 = &tex_m_pin[(ra * 48 + 24 + h) * 4];
            for (int q = 0; q < 3; ++q) {
                dm[q] = P[g_off.off_m_pin + ra * (2 * D_DIM) + h*3 + q];
                d0[q] = P[g_off.off_m_pin + ra * (2 * D_DIM) + D_DIM + h*3 + q];
            }
        }
    zero_bytes(tex_m_pphi, sizeof(tex_m_pphi));
    for (int ra = 0; ra < R_AX_M; ++ra)
        for (int p = 0; p < PHASE_DIM; ++p) tex_m_pphi[ra * 16 + p] = P[g_off.off_m_pphi + ra * PHASE_DIM + p];

    zero_bytes(tex_m_wup, sizeof(tex_m_wup));
    for (int u = 0; u < D_HID_M; ++u) {
        float* row = &tex_m_wup[u * 16];
        for (int ra = 0; ra < R_AX_M; ++ra) row[ra] = P[g_off.off_m_wup + u * R_AX_M + ra];
        row[12] = P[g_off.off_m_bup + u];
    }
    zero_bytes(tex_m_wdn, sizeof(tex_m_wdn));
    for (int u = 0; u < D_HID_M; ++u)
        for (int ra = 0; ra < R_AX_M; ++ra) tex_m_wdn[u * 12 + ra] = P[g_off.off_m_wdn + ra * D_HID_M + u];
    for (int ra = 0; ra < R_AX_M; ++ra) tex_m_wdn[32 * 12 + ra] = P[g_off.off_m_bdn + ra];

    zero_bytes(tex_m_qout, sizeof(tex_m_qout));
    for (int h = 0; h < H_HEADS; ++h) {
        float* row = &tex_m_qout[h * 40];
        for (int q = 0; q < 3; ++q) {
            int d = h * 3 + q;
            for (int ra = 0; ra < R_AX_M; ++ra) row[q * 12 + ra] = P[g_off.off_m_qout + d * R_AX_M + ra];
            row[36 + q] = P[g_off.off_m_bout + d];
        }
    }

    // Value/Margin Readout Textures
    zero_bytes(tex_vhead, sizeof(tex_vhead));
    for (int h = 0; h < H_HEADS; ++h) {
        for (int k = 0; k < 9; ++k) {
            for (int r = 0; r < 6; ++r) {
                const float* base = (r < 4) ? &P[g_off.off_vthin + r * VAL_FEAT] : &P[g_off.off_vmar + (r - 4) * VAL_FEAT];
                float* d = &tex_vhead[(h * 54 + k * 6 + r) * 4];
                d[0] = base[k * D_DIM + h*3 + 0];
                d[1] = base[k * D_DIM + h*3 + 1];
                d[2] = base[k * D_DIM + h*3 + 2];
            }
        }
    }
    zero_bytes(tex_vmnorm, sizeof(tex_vmnorm));
    for (int r = 0; r < 6; ++r) {
        const float* base = (r < 4) ? &P[g_off.off_vthin + r * VAL_FEAT] : &P[g_off.off_vmar + (r - 4) * VAL_FEAT];
        for (int m = 0; m < MNORM_DIM; ++m) tex_vmnorm[r * 16 + m] = base[9 * D_DIM + m];
    }
    zero_bytes(tex_vphi, sizeof(tex_vphi));
    // Rows 0..3: W_vp[r]: phi[0..12] at cols 0..12, bias at col 15 (v3.w)!
    for (int r = 0; r < 4; ++r) {
        tex_vphi[r * 16 + 15] = P[g_off.off_wvp + r * 14 + 0];
        for (int p = 0; p < PHASE_DIM; ++p) tex_vphi[r * 16 + p] = P[g_off.off_wvp + r * 14 + 1 + p];
    }
    // Rows 4..5: W_mp[r]: phi[0..12] at cols 0..12, bias at col 15 (v3.w)!
    for (int r = 0; r < 2; ++r) {
        tex_vphi[(4 + r) * 16 + 15] = P[g_off.off_wmp + r * 14 + 0];
        for (int p = 0; p < PHASE_DIM; ++p) tex_vphi[(4 + r) * 16 + p] = P[g_off.off_wmp + r * 14 + 1 + p];
    }
    // Rows 6..9: W_vfg[r][0..12]
    for (int r = 0; r < 4; ++r)
        for (int p = 0; p < PHASE_DIM; ++p) tex_vphi[(6 + r) * 16 + p] = P[g_off.off_wvfg + r * PHASE_DIM + p];
    // Rows 10..13: W_vfb[r][0..12]
    for (int r = 0; r < 4; ++r)
        for (int p = 0; p < PHASE_DIM; ++p) tex_vphi[(10 + r) * 16 + p] = P[g_off.off_wvfb + r * PHASE_DIM + p];
    // Row 14: W_vphi[0..12], col 15 = b_v2
    for (int p = 0; p < PHASE_DIM; ++p) tex_vphi[14 * 16 + p] = P[g_off.off_wvphi + p];
    tex_vphi[14 * 16 + 15] = P[g_off.off_bv2];
    // Row 15: W_mphi[0..12], col 15 = b_m2
    for (int p = 0; p < PHASE_DIM; ++p) tex_vphi[15 * 16 + p] = P[g_off.off_wmphi + p];
    tex_vphi[15 * 16 + 15] = P[g_off.off_bm2];
    // Row 16: W_v2r[0..3]
    for (int r = 0; r < 4; ++r) tex_vphi[16 * 16 + r] = P[g_off.off_wv2r + r];

    // Policy Readout Textures
    zero_bytes(tex_wpol, sizeof(tex_wpol));
    const float* pmats[5] = {g_w_pself, g_w_pqin, g_w_pqout, g_w_pe, g_w_pdc};
    for (int m = 0; m < 5; ++m)
        for (int j = 0; j < POL_HID; ++j)
            for (int h = 0; h < H_HEADS; ++h) {
                float* d = &tex_wpol[((m * POL_HID + j) * H_HEADS + h) * 4];
                d[0] = pmats[m][j * D_DIM + h*3 + 0];
                d[1] = pmats[m][j * D_DIM + h*3 + 1];
                d[2] = pmats[m][j * D_DIM + h*3 + 2];
            }

    zero_bytes(tex_pol_misc, sizeof(tex_pol_misc));
    // Rows 0..15: W_pfg[j][0..12]
    for (int j = 0; j < POL_HID; ++j)
        for (int p = 0; p < PHASE_DIM; ++p) tex_pol_misc[j * 16 + p] = g_w_pfg[j * PHASE_DIM + p];
    // Rows 16..19: palph[t][0..15]
    for (int t = 0; t < 4; ++t)
        for (int j = 0; j < POL_HID; ++j) tex_pol_misc[(16 + t) * 16 + j] = g_palph[t][j];
    // Rows 20..35: W_pmfin[j][0..3] in first vec4
    for (int j = 0; j < POL_HID; ++j)
        for (int r = 0; r < R_V; ++r) tex_pol_misc[(20 + j) * 16 + r] = P[g_off.off_wpmfin + j * R_V + r];
    // Row 36: (b_p2, b_pass, alpha_leg, 0) | vec4 #1: (c_leg[0..2], 0)
    tex_pol_misc[36 * 16 + 0] = P[g_off.off_bp2];
    tex_pol_misc[36 * 16 + 1] = P[g_off.off_bpass];
    tex_pol_misc[36 * 16 + 2] = g_alpha_leg;
    tex_pol_misc[36 * 16 + 4] = P[g_off.off_cleg + 0];
    tex_pol_misc[36 * 16 + 5] = P[g_off.off_cleg + 1];
    tex_pol_misc[36 * 16 + 6] = P[g_off.off_cleg + 2];

    zero_bytes(tex_pol_skip, sizeof(tex_pol_skip));
    for (int j = 0; j < POL_HID; ++j) {
        float* row = &tex_pol_skip[j * 8];
        for (int s = 0; s < POL_SKIP; ++s) row[s] = P[g_off.off_wpskip + j * POL_SKIP + s];
        row[5] = P[g_off.off_bp1 + j];
        row[6] = P[g_off.off_wp2 + j];
    }

    zero_bytes(tex_wleg_pass, sizeof(tex_wleg_pass));
    for (int h = 0; h < H_HEADS; ++h) {
        for (int q = 0; q < 3; ++q) {
            tex_wleg_pass[h * 4 + q] = P[g_off.off_wleg + h*3 + q];
            tex_wleg_pass[(H_HEADS + h) * 4 + q] = P[g_off.off_wpass + h*3 + q];
        }
    }

    zero_bytes(tex_sq_reg, sizeof(tex_sq_reg));
    for (int sq = 0; sq < 64; ++sq) {
        float* r0 = &tex_sq_reg[sq * 4];
        float* r1 = &tex_sq_reg[(64 + sq) * 4];
        r0[0] = (float)g_sq_q_idx[sq];
        r0[1] = (float)g_sq_e_cnt[sq];
        r0[2] = (float)(g_sq_e_cnt[sq] > 0 ? (g_sq_e_idx[sq][0] - 8) : 0);
        r0[3] = (float)(g_sq_e_cnt[sq] > 1 ? (g_sq_e_idx[sq][1] - 8) : 0);
        r1[0] = (float)g_sq_dc_cnt[sq];
        r1[1] = (float)(g_sq_dc_cnt[sq] > 0 ? (g_sq_dc_idx[sq][0] - 12) : 0);
        r1[2] = (float)(g_sq_dc_cnt[sq] > 1 ? (g_sq_dc_idx[sq][1] - 12) : 0);
    }
}

WASM_EXPORT float* wasm_get_params_ptr(void) { return g_params; }

WASM_EXPORT int wasm_init(void) {
    init_geo_tables();
    int tot = init_offsets();
    if (tot != TOTAL_PARAMS) return -tot;
    const float* P = g_params;

    for (int t = 0; t < DED_TILES; ++t)
        for (int o = 0; o < ORBITS; ++o)
            for (int d = 0; d < D_DIM; ++d)
                g_tile_orb[(t * ORBITS + o) * D_DIM + d] = P[g_off.off_tile + t*D_DIM + d] + P[g_off.off_orbit + o*D_DIM + d];

    for (int st = 0; st < STAGES; ++st) {
        const BlkOff* blk = &g_off.blk[st];
        static float eo[H_HEADS * 100];
        zero_bytes(eo, sizeof(eo));
        for (int h = 0; h < H_HEADS; ++h)
            for (int oi = 0; oi < 10; ++oi)
                for (int oj = 0; oj < 10; ++oj)
                    for (int r = 0; r < R_O; ++r)
                        eo[h*100 + oi*10 + oj] += P[blk->uoq + (h*R_O + r)*10 + oi] * P[blk->uok + (h*R_O + r)*10 + oj];

        for (int h = 0; h < H_HEADS; ++h) {
            for (int g = 0; g < GAUGE_LINKS; ++g) g_wg[st][h * GAUGE_LINKS + g] = P[blk->wg + h * GAUGE_LINKS + g];
            float beta = 0.1f + 9.9f * m_sigf(P[blk->beta + h]);
            build_rot3(&P[blk->rv + h * 3], P[blk->vscale + h], &g_vmat[st][h * 9]);
            build_mqk(&P[blk->mqk_abw + h * 5], &P[blk->mqk_ang + h * 2], beta, &g_mqk[st][h * 9]);
            g_com_a[st][h] = 0.5f * m_spf(P[blk->omega + h]);
            g_gam_a[st][h] = 0.8f * m_sigf(P[blk->gamma + h]);
            g_com_m[st][h] = 0.5f * m_spf(P[blk->omega_mix + h]);
            g_gam_m[st][h] = 0.8f * m_sigf(P[blk->gamma_mix + h]);
            const float* ue_h = &P[blk->ue + h * R_E];
            for (int i = 0; i < 64; ++i) {
                int oi = g_sq_orbit[i];
                float* dst = &g_efull[st][(h * 64 + i) * 64];
                for (int j = 0; j < 64; ++j) {
                    float er = eo[h * 100 + oi * 10 + g_sq_orbit[j]];
                    int ij = i * 64 + j;
                    for (int r = 0; r < R_E; ++r) er += ue_h[r] * g_ana64[r][ij];
                    dst[j] = er;
                }
            }
        }
        for (int r = 0; r < R_AX; ++r) {
            copy_bytes(&g_pin_mid[st][r * D_DIM], &P[blk->pin + r * (2 * D_DIM)],         D_DIM * 4);
            copy_bytes(&g_pin_s0[st][r * D_DIM],  &P[blk->pin + r * (2 * D_DIM) + D_DIM], D_DIM * 4);
        }
    }

    for (int h = 0; h < H_HEADS; ++h) {
        g_com_vc[h] = 0.5f * m_spf(P[g_off.off_omvc + h]);
        g_gam_vc[h] = 0.8f * m_sigf(P[g_off.off_gamvc + h]);
        for (int c = 0; c < VC_CHANS; ++c) g_wvc[h * VC_CHANS + c] = P[g_off.off_wvc + h * VC_CHANS + c];
    }
    for (int sl = 0; sl < VC_COR_SLOTS; ++sl)
        for (int h = 0; h < H_HEADS; ++h)
            build_rot3(&P[g_off.off_vrot_vc + (sl * H_HEADS + h) * 3], 1.0f, &g_rmat_vc[(sl * H_HEADS + h) * 9]);
    for (int sl = 0; sl < NUM_SLOTS; ++sl)
        for (int h = 0; h < H_HEADS; ++h)
            build_rot3(&P[g_off.off_vrot + (sl * H_HEADS + h) * 3], 1.0f, &g_rmat[(sl * H_HEADS + h) * 9]);

    copy_bytes(g_emacro_m, &P[g_off.off_m_emacro], H_HEADS * MACRO_ORBS * 4);
    for (int h = 0; h < H_HEADS; ++h) {
        float beta = 0.1f + 9.9f * m_sigf(P[g_off.off_m_beta + h]);
        g_com_ma[h] = 0.5f * m_spf(P[g_off.off_m_omega + h]);
        g_gam_ma[h] = 0.8f * m_sigf(P[g_off.off_m_gamma + h]);
        g_com_mm[h] = 0.5f * m_spf(P[g_off.off_m_omega_mix + h]);
        g_gam_mm[h] = 0.8f * m_sigf(P[g_off.off_m_gamma_mix + h]);
        build_rot3(&P[g_off.off_m_rv + h * 3], P[g_off.off_m_vscale + h], &g_vmat_m[h * 9]);
        build_mqk(&P[g_off.off_m_mqk_abw + h * 5], &P[g_off.off_m_mqk_ang + h * 2], beta, &g_mqk_m[h * 9]);
    }

    expand_pol(g_off.off_cp_self, g_w_pself);
    expand_pol(g_off.off_cp_qin,  g_w_pqin);
    expand_pol(g_off.off_cp_qout, g_w_pqout);
    expand_pol(g_off.off_cp_e,    g_w_pe);
    expand_pol(g_off.off_cp_dc,   g_w_pdc);

    zero_bytes(g_w_pfg, sizeof(g_w_pfg));
    for (int j = 0; j < POL_HID; ++j) {
        for (int p10 = 0; p10 < POL_PH_DIM; ++p10) {
            int p11 = (p10 < 3) ? p10 : (p10 + 1);
            float sf = 0.0f;
            for (int r = 0; r < R_PFG; ++r)
                sf += P[g_off.off_upfg + j * R_PFG + r] * P[g_off.off_vpfg + r * POL_PH_DIM + p10];
            g_w_pfg[j * PHASE_DIM + p11] = sf;
        }
        for (int t = 0; t < 4; ++t) g_palph[t][j] = m_sigf(P[g_off.off_greg + t * POL_HID + j]);
    }
    g_alpha_leg = m_spf(P[g_off.off_aleg]);

    pack_gpu_textures();
    return TOTAL_PARAMS;
}

// Pointer table for zero-copy WebGL2 texture uploads
WASM_EXPORT uintptr_t wasm_get_ptr(int id) {
    switch (id) {
        case 0:  return (uintptr_t)tex_tile_orb;
        case 1:  return (uintptr_t)tex_hopf;
        case 2:  return (uintptr_t)tex_efull;
        case 3:  return (uintptr_t)tex_attn_p;
        case 4:  return (uintptr_t)tex_pin_s0;
        case 5:  return (uintptr_t)tex_pin_mid;
        case 6:  return (uintptr_t)tex_wup;
        case 7:  return (uintptr_t)tex_wdn;
        case 8:  return (uintptr_t)tex_qout;
        case 9:  return (uintptr_t)tex_rmat;
        case 10: return (uintptr_t)tex_wvc;
        case 11: return (uintptr_t)tex_reg_tab;
        case 12: return (uintptr_t)tex_vc_tab;
        case 13: return (uintptr_t)tex_mtype;
        case 14: return (uintptr_t)tex_emacro;
        case 15: return (uintptr_t)tex_morb;
        case 16: return (uintptr_t)tex_m_pin;
        case 17: return (uintptr_t)tex_m_pphi;
        case 18: return (uintptr_t)tex_m_wup;
        case 19: return (uintptr_t)tex_m_wdn;
        case 20: return (uintptr_t)tex_m_qout;
        case 21: return (uintptr_t)tex_vhead;
        case 22: return (uintptr_t)tex_vmnorm;
        case 23: return (uintptr_t)tex_vphi;
        case 24: return (uintptr_t)tex_wpol;
        case 25: return (uintptr_t)tex_pol_misc;
        case 26: return (uintptr_t)tex_pol_skip;
        case 27: return (uintptr_t)tex_wleg_pass;
        case 28: return (uintptr_t)tex_sq_reg;
        // Dynamic batch I/O buffers
        case 100: return (uintptr_t)g_gpu_ded_feat;
        case 101: return (uintptr_t)g_gpu_phi;
        case 102: return (uintptr_t)g_gpu_gauge;
        case 103: return (uintptr_t)g_batch_logits;
        case 104: return (uintptr_t)g_batch_val;
        case 105: return (uintptr_t)g_batch_mar;
        case 106: return (uintptr_t)g_gpu_readback;
        default: return 0;
    }
}

// -----------------------------------------------------------------------------
// Exact Layer-0 SWAR Hopf PDE (matches RunLayer0V4SwarCpu bit-for-bit!)
// -----------------------------------------------------------------------------
static void run_layer0_one(int b, uint64_t my_bb, uint64_t opp_bb) {
    uint8_t* ded_tile = g_l0_tile[b];
    float*   ded_feat = g_l0_df[b];
    float*   phase_phi = g_l0_phi[b];
    uint64_t* gauge_links = g_l0_gauge[b];

    const uint64_t em_bb = ~(my_bb | opp_bb);
    const int emp = popcnt64(em_bb);
    float u = (float)emp / 60.0f;
    if (u < 0.0f) u = 0.0f; else if (u > 1.0f) u = 1.0f;
    phase_phi[0] = 1.0f;
    phase_phi[1] = u;
    phase_phi[2] = u * u;
    phase_phi[3] = (emp & 1) ? 1.0f : -1.0f;

    const uint64_t leg_m = legal_moves_bb(my_bb, opp_bb);
    const uint64_t leg_o = legal_moves_bb(opp_bb, my_bb);
    const uint64_t st_m  = stab2d(my_bb), st_o = stab2d(opp_bb);
    const uint64_t wdg_m = edge_wedge(leg_m, opp_bb);
    const uint64_t wdg_o = edge_wedge(leg_o, my_bb);
    const int cur_st     = popcnt64(st_m);
    const int cur_fr_m   = popcnt64(my_bb & neighbors8(em_bb));
    const int cur_pmdiff = popcnt64(em_bb & neighbors8(opp_bb)) - popcnt64(em_bb & neighbors8(my_bb));

    uint8_t csz[64];
    zero_bytes(csz, 64);
    int odd_regs = 0, even_regs = 0, my_only = 0, opp_only = 0, shared_r = 0, my_odd = 0, opp_odd = 0;
    uint64_t rem = em_bb;
    while (rem) {
        uint64_t comp = rem & (~rem + 1ULL);
        for (;;) {
            uint64_t grow = comp | (em_bb & (((comp & K_NOT_H) << 1) | ((comp & K_NOT_A) >> 1) | (comp << 8) | (comp >> 8)));
            if (grow == comp) break;
            comp = grow;
        }
        uint8_t sz = (uint8_t)popcnt64(comp);
        int is_odd = (sz & 1u) != 0;
        int hm = (comp & leg_m) != 0ULL;
        int ho = (comp & leg_o) != 0ULL;
        if (is_odd) ++odd_regs; else ++even_regs;
        if (hm && !ho) { ++my_only; if (is_odd) ++my_odd; }
        else if (ho && !hm) { ++opp_only; if (is_odd) ++opp_odd; }
        else if (hm && ho) { ++shared_r; }
        rem ^= comp;
        uint64_t c = comp;
        while (c) { int sq = ctz64(c); c &= c - 1; csz[sq] = sz; }
    }
    #define CLAMPF(v, lo, hi) ((v) < (lo) ? (lo) : ((v) > (hi) ? (hi) : (v)))
    phase_phi[4]  = (odd_regs < 8 ? (float)odd_regs : 8.0f) * 0.125f;
    phase_phi[5]  = CLAMPF((float)(popcnt64(leg_m & ~leg_o) - popcnt64(leg_o & ~leg_m)) * (1.0f / 12.0f), -1.0f, 1.0f);
    phase_phi[6]  = CLAMPF((float)(cor_edge_chain(my_bb) - cor_edge_chain(opp_bb)) * (1.0f / 16.0f), -1.0f, 1.0f);
    phase_phi[7]  = (even_regs < 8 ? (float)even_regs : 8.0f) * 0.125f;
    phase_phi[8]  = CLAMPF((float)(my_only - opp_only) * (1.0f / 6.0f), -1.0f, 1.0f);
    phase_phi[9]  = (shared_r < 6 ? (float)shared_r : 6.0f) * (1.0f / 6.0f);
    phase_phi[10] = CLAMPF((float)(my_odd - opp_odd) * 0.25f, -1.0f, 1.0f);
    phase_phi[11] = ((leg_m & K_CORNERS) != 0ULL) ? 1.0f : 0.0f;
    phase_phi[12] = ((leg_o & K_CORNERS) != 0ULL) ? 1.0f : 0.0f;

    zero_bytes(ded_feat, 64 * HOPF_FEATS * sizeof(float));
    for (int i = 0; i < 64; ++i) {
        const uint64_t bit = 1ULL << i;
        uint8_t raw = (my_bb & bit) ? 1u : ((opp_bb & bit) ? 2u : 0u);
        ded_tile[i] = raw;
        float* df = ded_feat + i * HOPF_FEATS;
        if (raw == 1u) { if (st_m & bit) df[6] = 1.0f; }
        else if (raw == 2u) { if (st_o & bit) df[6] = 1.0f; }
        else {
            df[7] = (csz[i] & 1u) ? 1.0f : 0.0f;
            df[8] = g_log_sz[csz[i]];
        }
    }
    uint64_t lm = leg_m;
    while (lm) {
        int i = ctz64(lm); lm &= lm - 1;
        uint64_t bit = 1ULL << i;
        int rm = 0;
        uint64_t fl = flips_and_rays(my_bb, opp_bb, i, &rm);
        int fm = popcnt64(fl);
        uint64_t n_my = my_bb | bit | fl, n_opp = opp_bb & ~fl;
        uint64_t n_emp = ~(n_my | n_opp);
        uint64_t oleg = legal_moves_bb(n_opp, n_my);
        int om = popcnt64(oleg);
        int mxo = 0; uint64_t omask = oleg;
        while (omask) {
            int osq = ctz64(omask); omask &= omask - 1;
            int cnt = popcnt64(flips_bb(n_opp, n_my, osq));
            if (cnt > mxo) mxo = cnt;
        }
        int new_st   = popcnt64(stab2d(n_my));
        int n_fr_m   = popcnt64(n_my & neighbors8(n_emp));
        int n_pmdiff = popcnt64(n_emp & neighbors8(n_opp)) - popcnt64(n_emp & neighbors8(n_my));
        float* df = ded_feat + i * HOPF_FEATS;
        df[0]  = 1.0f;
        df[2]  = (fm < 18 ? (float)fm : 18.0f) * (1.0f / 18.0f);
        df[4]  = (rm < 4 ? (float)rm : 4.0f) * 0.25f;
        df[9]  = (om < 16 ? (float)om : 16.0f) * (1.0f / 16.0f);
        df[10] = (om == 0) ? 1.0f : 0.0f;
        df[11] = ((oleg & K_CORNERS) != 0ULL) ? 1.0f : 0.0f;
        df[12] = (mxo < 18 ? (float)mxo : 18.0f) * (1.0f / 18.0f);
        int dst_st = new_st - cur_st; if (dst_st < 0) dst_st = 0;
        df[13] = (dst_st < 8 ? (float)dst_st : 8.0f) * 0.125f;
        df[14] = CLAMPF((float)(n_fr_m - cur_fr_m) * 0.125f, -1.0f, 1.0f);
        df[15] = CLAMPF((float)(n_pmdiff - cur_pmdiff) * (1.0f / 12.0f), -1.0f, 1.0f);
        if (!(leg_o & bit)) df[16] = 1.0f;
        if (wdg_m & bit)    df[17] = 1.0f;
    }
    uint64_t lo = leg_o;
    while (lo) {
        int i = ctz64(lo); lo &= lo - 1;
        uint64_t bit = 1ULL << i;
        int ro = 0;
        uint64_t fl = flips_and_rays(opp_bb, my_bb, i, &ro);
        int fo = popcnt64(fl);
        float* df = ded_feat + i * HOPF_FEATS;
        df[1] = 1.0f;
        df[3] = (fo < 18 ? (float)fo : 18.0f) * (1.0f / 18.0f);
        df[5] = (ro < 4 ? (float)ro : 4.0f) * 0.25f;
        if (!(leg_m & bit)) df[16] = -1.0f;
        if (wdg_o & bit)    df[17] -= 1.0f;
    }
    #undef CLAMPF

    // Pack directly into WebGL2-ready RGBA32F / RGBA32UI upload buffers!
    float* g_phi = &g_gpu_phi[b * 16];
    for (int p = 0; p < PHASE_DIM; ++p) g_phi[p] = phase_phi[p];
    g_phi[13] = 0.0f; g_phi[14] = 0.0f; g_phi[15] = 0.0f;

    const uint32_t lm_lo = (uint32_t)(leg_m & 0xFFFFFFFFULL);
    const uint32_t lm_hi = (uint32_t)(leg_m >> 32);
    for (int i = 0; i < 64; ++i) {
        uint64_t glo = 0ULL, glm = 0ULL, glb = 0ULL;
        compute_gauge_links(my_bb, opp_bb, i, &glo, &glm, &glb);
        gauge_links[i * GAUGE_LINKS + 0] = glo;
        gauge_links[i * GAUGE_LINKS + 1] = glm;
        gauge_links[i * GAUGE_LINKS + 2] = glb;

        const float* df = ded_feat + i * HOPF_FEATS;
        for (int row = 0; row < 4; ++row) {
            float* dst = &g_gpu_ded_feat[((b * 5 + row) * 64 + i) * 4];
            dst[0] = df[row*4+0]; dst[1] = df[row*4+1]; dst[2] = df[row*4+2]; dst[3] = df[row*4+3];
        }
        float* d4 = &g_gpu_ded_feat[((b * 5 + 4) * 64 + i) * 4];
        d4[0] = df[16]; d4[1] = df[17];
        d4[2] = (float)(ded_tile[i] * ORBITS + g_sq_orbit[i]);
        d4[3] = 0.0f;

        uint32_t* gg0 = &g_gpu_gauge[((b * 2 + 0) * 64 + i) * 4];
        uint32_t* gg1 = &g_gpu_gauge[((b * 2 + 1) * 64 + i) * 4];
        gg0[0] = (uint32_t)(glo & 0xFFFFFFFFULL); gg0[1] = (uint32_t)(glo >> 32);
        gg0[2] = (uint32_t)(glm & 0xFFFFFFFFULL); gg0[3] = (uint32_t)(glm >> 32);
        gg1[0] = (uint32_t)(glb & 0xFFFFFFFFULL); gg1[1] = (uint32_t)(glb >> 32);
        gg1[2] = lm_lo;                            gg1[3] = lm_hi;
    }
}

WASM_EXPORT void wasm_set_batch_board(int idx, uint32_t my_lo, uint32_t my_hi, uint32_t opp_lo, uint32_t opp_hi) {
    if (idx < 0 || idx >= MAX_BATCH) return;
    g_batch_my[idx]  = ((uint64_t)my_hi << 32) | (uint64_t)my_lo;
    g_batch_opp[idx] = ((uint64_t)opp_hi << 32) | (uint64_t)opp_lo;
}

WASM_EXPORT void wasm_prepare_batch(int B) {
    if (B > MAX_BATCH) B = MAX_BATCH;
    for (int b = 0; b < B; ++b) run_layer0_one(b, g_batch_my[b], g_batch_opp[b]);
}

// -----------------------------------------------------------------------------
// Exact Pure-WASM FP32/SIMD128 MarsV4 Neural Forward Pass (1 board at a time)
// -----------------------------------------------------------------------------
static inline void s2_llg_scalar(const float s[3], const float B[3], float c_om, float gam, float out[3]) {
    const float inv_u2 = 1.0f / (U_MAX_S2 * U_MAX_S2);
    const float b2 = B[0]*B[0] + B[1]*B[1] + B[2]*B[2];
    const float alpha = c_om / m_sqrtf(1.0f + (c_om * c_om * inv_u2) * b2);
    const float rx = B[0]*alpha, ry = B[1]*alpha, rz = B[2]*alpha;
    const float td = 2.0f / (1.0f + rx*rx + ry*ry + rz*rz);
    const float ax = ry*s[2] - rz*s[1], ay = rz*s[0] - rx*s[2], az = rx*s[1] - ry*s[0];
    const float cx = ry*az - rz*ay, cy = rz*ax - rx*az, cz = rx*ay - ry*ax;
    const float srx = s[0] + td*(ax + cx), sry = s[1] + td*(ay + cy), srz = s[2] + td*(az + cz);
    const float sc = (0.5f * gam) / m_sqrtf(1.0f + b2);
    const float px = sc*B[0], py = sc*B[1], pz = sc*B[2];
    const float p2 = px*px + py*py + pz*pz, p0 = 1.0f + 0.25f*p2;
    const float ps = px*srx + py*sry + pz*srz, p02 = p0*p0;
    const float c1 = p02 - p2, c2 = 2.0f*(ps + p0), inv = 1.0f / (p02 + p2 + 2.0f*p0*ps);
    out[0] = (c1*srx + c2*px)*inv; out[1] = (c1*sry + c2*py)*inv; out[2] = (c1*srz + c2*pz)*inv;
}

static inline float dot_f32(const float* a, const float* b, int n) {
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        s0 += a[i] * b[i]; s1 += a[i+1] * b[i+1]; s2 += a[i+2] * b[i+2]; s3 += a[i+3] * b[i+3];
    }
    float s = (s0 + s1) + (s2 + s3);
    for (; i < n; ++i) s += a[i] * b[i];
    return s;
}

// SoA MatMul: Y[N][64] = (add ? Y : 0) + bias + W[N][K] @ X[K][64], optional SiLU
static void soa_matmul(const float* W, const float* X, float* Y, int N, int K,
                       const float* bias, int add_y, int silu) {
    for (int n = 0; n < N; ++n) {
        const float* wn = W + n * K;
        float* yn = Y + n * 64;
        if (!add_y) {
            float bv = bias ? bias[n] : 0.0f;
            for (int sq = 0; sq < 64; ++sq) yn[sq] = bv;
        } else if (bias) {
            float bv = bias[n];
            for (int sq = 0; sq < 64; ++sq) yn[sq] += bv;
        }
        for (int k = 0; k < K; ++k) {
            float a = wn[k];
            const float* xk = X + k * 64;
            for (int sq = 0; sq < 64; ++sq) yn[sq] += a * xk[sq];
        }
        if (silu) {
            for (int sq = 0; sq < 64; ++sq) yn[sq] = yn[sq] * m_sigf(yn[sq]);
        }
    }
}

static void eval_one_cpu(int b) {
    const float* P = g_params;
    const uint8_t* ded_tile = g_l0_tile[b];
    const float*   df_all   = g_l0_df[b];
    const float*   phi      = g_l0_phi[b];
    const uint64_t* gauge   = g_l0_gauge[b];

    static float S0[D_DIM * 64], Scur[D_DIM * 64], Smid[D_DIM * 64];
    static float ax_s0[R_AX * 64], ax[R_AX * 64], hid[D_HID * 64], bm_soa[D_DIM * 64];

    // 1. S^2 Spinor Embedding (SoA [D][64])
    for (int sq = 0; sq < 64; ++sq) {
        const float* to = &g_tile_orb[(ded_tile[sq] * ORBITS + g_sq_orbit[sq]) * D_DIM];
        const float* df = df_all + sq * HOPF_FEATS;
        for (int h = 0; h < H_HEADS; ++h) {
            float e0 = to[h*3+0], e1 = to[h*3+1], e2 = to[h*3+2];
            for (int f = 0; f < HOPF_FEATS; ++f) {
                float fv = df[f];
                if (fv != 0.0f) {
                    const float* hw = &P[g_off.off_hopf + f * D_DIM + h*3];
                    e0 += hw[0]*fv; e1 += hw[1]*fv; e2 += hw[2]*fv;
                }
            }
            float iv = 1.0f / m_sqrtf(e0*e0 + e1*e1 + e2*e2 + 1e-8f);
            S0[(h*3+0)*64 + sq] = e0 * iv;
            S0[(h*3+1)*64 + sq] = e1 * iv;
            S0[(h*3+2)*64 + sq] = e2 * iv;
        }
    }
    copy_bytes(Scur, S0, sizeof(S0));

    // 2. Micro Stage 0 (K1=3) + V-Cycle + Micro Stage 1 (K2=6)
    for (int k = 0; k < KTOT_TICKS; ++k) {
        int st = (k < K1_TICKS) ? 0 : 1;
        const BlkOff* blk = &g_off.blk[st];
        if (k == 0 || k == K1_TICKS) {
            soa_matmul(g_pin_s0[st], S0, ax_s0, R_AX, D_DIM, NULL, 0, 0);
        }
        // Attention
        for (int h = 0; h < H_HEADS; ++h) {
            const float* sx = &Scur[(h*3+0)*64];
            const float* sy = &Scur[(h*3+1)*64];
            const float* sz = &Scur[(h*3+2)*64];
            const float* mq = &g_mqk[st][h * 9];
            const float* vm = &g_vmat[st][h * 9];
            const float wg0 = g_wg[st][h*3+0], wg1 = g_wg[st][h*3+1], wg2 = g_wg[st][h*3+2];
            float qx[64], qy[64], qz[64];
            for (int j = 0; j < 64; ++j) {
                qx[j] = mq[0]*sx[j] + mq[1]*sy[j] + mq[2]*sz[j];
                qy[j] = mq[3]*sx[j] + mq[4]*sy[j] + mq[5]*sz[j];
                qz[j] = mq[6]*sx[j] + mq[7]*sy[j] + mq[8]*sz[j];
            }
            const float* ef_h = &g_efull[st][h * 4096];
            float* ox = &Smid[(h*3+0)*64], *oy = &Smid[(h*3+1)*64], *oz = &Smid[(h*3+2)*64];
            for (int i = 0; i < 64; ++i) {
                const uint64_t go = gauge[i*3+0], gm = gauge[i*3+1], gb = gauge[i*3+2];
                const float* efi = ef_h + i * 64;
                float qi0 = qx[i], qi1 = qy[i], qi2 = qz[i];
                float zv[64], mx = -1e30f;
                for (int j = 0; j < 64; ++j) {
                    float gadd = (((go >> j) & 1ULL) ? wg0 : 0.0f)
                               + (((gm >> j) & 1ULL) ? wg1 : 0.0f)
                               + (((gb >> j) & 1ULL) ? wg2 : 0.0f);
                    float z = qi0*sx[j] + qi1*sy[j] + qi2*sz[j] + efi[j] + gadd;
                    zv[j] = z;
                    if (z > mx) mx = z;
                }
                float sm = 0.0f, u0 = 0.0f, u1 = 0.0f, u2 = 0.0f;
                for (int j = 0; j < 64; ++j) {
                    float w = m_expf(zv[j] - mx);
                    sm += w; u0 += w * sx[j]; u1 += w * sy[j]; u2 += w * sz[j];
                }
                float is = 1.0f / sm;
                u0 *= is; u1 *= is; u2 *= is;
                float Bi[3] = {
                    vm[0]*u0 + vm[1]*u1 + vm[2]*u2,
                    vm[3]*u0 + vm[4]*u1 + vm[5]*u2,
                    vm[6]*u0 + vm[7]*u1 + vm[8]*u2
                };
                float si[3] = {sx[i], sy[i], sz[i]}, so[3];
                s2_llg_scalar(si, Bi, g_com_a[st][h], g_gam_a[st][h], so);
                ox[i] = so[0]; oy[i] = so[1]; oz[i] = so[2];
            }
        }
        // Reaction MLP
        copy_bytes(ax, ax_s0, sizeof(ax));
        soa_matmul(g_pin_mid[st], Smid, ax, R_AX, D_DIM, NULL, 1, 0);
        soa_matmul(&P[blk->wup], ax, hid, D_HID, R_AX, &P[blk->bup], 0, 1);
        soa_matmul(&P[blk->wdn], hid, ax, R_AX, D_HID, &P[blk->bdn], 1, 0);
        soa_matmul(&P[blk->qout], ax, bm_soa, D_DIM, R_AX, &P[blk->bout], 0, 0);
        for (int h = 0; h < H_HEADS; ++h) {
            const float* smx = &Smid[(h*3+0)*64], *smy = &Smid[(h*3+1)*64], *smz = &Smid[(h*3+2)*64];
            const float* bmx = &bm_soa[(h*3+0)*64], *bmy = &bm_soa[(h*3+1)*64], *bmz = &bm_soa[(h*3+2)*64];
            float* ox = &Scur[(h*3+0)*64], *oy = &Scur[(h*3+1)*64], *oz = &Scur[(h*3+2)*64];
            for (int i = 0; i < 64; ++i) {
                float si[3] = {smx[i], smy[i], smz[i]};
                float bi[3] = {bmx[i], bmy[i], bmz[i]};
                float so[3];
                s2_llg_scalar(si, bi, g_com_m[st][h], g_gam_m[st][h], so);
                ox[i] = so[0]; oy[i] = so[1]; oz[i] = so[2];
            }
        }
        // Kadanoff V-Cycle between Stage 0 and Stage 1
        if (k == K1_TICKS - 1) {
            float M_vc[VC_NODES][D_DIM];
            int nl = 0;
            for (int sq = 0; sq < 64; ++sq) if (df_all[sq * HOPF_FEATS + 0] > 0.5f) ++nl;
            float inv_l = (nl > 0) ? (1.0f / (float)nl) : 0.0f;
            for (int h = 0; h < H_HEADS; ++h) {
                const float* sx = &Scur[(h*3+0)*64], *sy = &Scur[(h*3+1)*64], *sz = &Scur[(h*3+2)*64];
                for (int reg = 0; reg < NUM_REGS; ++reg) {
                    int len = g_reg_len[reg];
                    float inv = 1.0f / (float)len, a0 = 0, a1 = 0, a2 = 0;
                    for (int t = 0; t < len; ++t) {
                        int sq = g_reg_sq[reg][t], sl = g_reg_slot[reg][t];
                        const float* m = (sl < VC_COR_SLOTS) ? &g_rmat_vc[(sl * H_HEADS + h) * 9] : &g_rmat[(sl * H_HEADS + h) * 9];
                        float s0 = sx[sq], s1 = sy[sq], s2 = sz[sq];
                        a0 += m[0]*s0 + m[1]*s1 + m[2]*s2;
                        a1 += m[3]*s0 + m[4]*s1 + m[5]*s2;
                        a2 += m[6]*s0 + m[7]*s1 + m[8]*s2;
                    }
                    M_vc[reg][h*3+0] = a0 * inv; M_vc[reg][h*3+1] = a1 * inv; M_vc[reg][h*3+2] = a2 * inv;
                }
                float l0=0, l1=0, l2=0, g0=0, g1=0, g2=0;
                for (int sq = 0; sq < 64; ++sq) {
                    g0 += sx[sq]; g1 += sy[sq]; g2 += sz[sq];
                    if (df_all[sq * HOPF_FEATS + 0] > 0.5f) { l0 += sx[sq]; l1 += sy[sq]; l2 += sz[sq]; }
                }
                M_vc[15][h*3+0] = l0*inv_l; M_vc[15][h*3+1] = l1*inv_l; M_vc[15][h*3+2] = l2*inv_l;
                M_vc[16][h*3+0] = g0*(1.0f/64.0f); M_vc[16][h*3+1] = g1*(1.0f/64.0f); M_vc[16][h*3+2] = g2*(1.0f/64.0f);
                const float* wh = &g_wvc[h * VC_CHANS];
                float* ox = &Scur[(h*3+0)*64], *oy = &Scur[(h*3+1)*64], *oz = &Scur[(h*3+2)*64];
                for (int i = 0; i < 64; ++i) {
                    float Bi[3] = {0, 0, 0};
                    for (int c = 0; c < VC_CHANS; ++c) {
                        float wc = wh[c];
                        int n0 = g_vc_idx[i][c][0], n1 = g_vc_idx[i][c][1];
                        float w0 = g_vc_wt[i][c][0], w1 = g_vc_wt[i][c][1];
                        Bi[0] += wc * (w0 * M_vc[n0][h*3+0] + w1 * M_vc[n1][h*3+0]);
                        Bi[1] += wc * (w0 * M_vc[n0][h*3+1] + w1 * M_vc[n1][h*3+1]);
                        Bi[2] += wc * (w0 * M_vc[n0][h*3+2] + w1 * M_vc[n1][h*3+2]);
                    }
                    float si[3] = {ox[i], oy[i], oz[i]}, so[3];
                    s2_llg_scalar(si, Bi, g_com_vc[h], g_gam_vc[h], so);
                    ox[i] = so[0]; oy[i] = so[1]; oz[i] = so[2];
                }
            }
        }
    }

    // 3. Transpose Scur -> AoS + Kadanoff Restriction (64 -> 15) + M_glb + M_norm
    float Scur_aos[64 * D_DIM], M_glb[D_DIM], M_raw[NUM_REGS][D_DIM], M0[NUM_REGS][D_DIM], M_fin[NUM_REGS][D_DIM], Mmid[NUM_REGS][D_DIM];
    float M_norm[MNORM_DIM];
    zero_bytes(M_raw, sizeof(M_raw)); zero_bytes(M_norm, sizeof(M_norm));
    for (int d = 0; d < D_DIM; ++d) {
        const float* sd = &Scur[d * 64];
        float acc = 0.0f;
        for (int sq = 0; sq < 64; ++sq) { acc += sd[sq]; Scur_aos[sq * D_DIM + d] = sd[sq]; }
        M_glb[d] = acc * (1.0f / 64.0f);
    }
    for (int reg = 0; reg < NUM_REGS; ++reg) {
        int len = g_reg_len[reg];
        float inv = 1.0f / (float)len;
        for (int k = 0; k < len; ++k) {
            int sq = g_reg_sq[reg][k], sl = g_reg_slot[reg][k];
            const float* s_sq = &Scur_aos[sq * D_DIM];
            for (int h = 0; h < H_HEADS; ++h) {
                const float* m = &g_rmat[(sl * H_HEADS + h) * 9];
                const float* s = s_sq + h * 3;
                M_raw[reg][h*3+0] += m[0]*s[0] + m[1]*s[1] + m[2]*s[2];
                M_raw[reg][h*3+1] += m[3]*s[0] + m[4]*s[1] + m[5]*s[2];
                M_raw[reg][h*3+2] += m[6]*s[0] + m[7]*s[1] + m[8]*s[2];
            }
        }
        for (int d = 0; d < D_DIM; ++d) M_raw[reg][d] *= inv;
    }
    for (int h = 0; h < H_HEADS; ++h) {
        float n0 = 0, n1 = 0, n2 = 0;
        for (int c = 0; c < 4; ++c) {
            const float* p0 = &M_raw[c][h*3], *p1 = &M_raw[4+c][h*3], *p2 = &M_raw[8+c][h*3];
            n0 += m_sqrtf(p0[0]*p0[0]+p0[1]*p0[1]+p0[2]*p0[2]+1e-8f);
            n1 += m_sqrtf(p1[0]*p1[0]+p1[1]*p1[1]+p1[2]*p1[2]+1e-8f);
            n2 += m_sqrtf(p2[0]*p2[0]+p2[1]*p2[1]+p2[2]*p2[2]+1e-8f);
        }
        const float* d0 = &M_raw[12][h*3], *d1 = &M_raw[13][h*3];
        float n3 = m_sqrtf(d0[0]*d0[0]+d0[1]*d0[1]+d0[2]*d0[2]+1e-8f)
                 + m_sqrtf(d1[0]*d1[0]+d1[1]*d1[1]+d1[2]*d1[2]+1e-8f);
        int grp = h / 6;
        M_norm[0 * MNORM_GRP + grp] += (n0 * 0.25f) * (1.0f / 6.0f);
        M_norm[1 * MNORM_GRP + grp] += (n1 * 0.25f) * (1.0f / 6.0f);
        M_norm[2 * MNORM_GRP + grp] += (n2 * 0.25f) * (1.0f / 6.0f);
        M_norm[3 * MNORM_GRP + grp] += (n3 * 0.50f) * (1.0f / 6.0f);
    }

    // 4. Open 15-Region Macro-Spinor LLG PDE (Km = 4)
    for (int r = 0; r < NUM_REGS; ++r) {
        int rt = g_reg_type[r];
        for (int h = 0; h < H_HEADS; ++h) {
            float x = M_raw[r][h*3+0] + P[g_off.off_mtype + (rt*H_HEADS + h)*3 + 0];
            float y = M_raw[r][h*3+1] + P[g_off.off_mtype + (rt*H_HEADS + h)*3 + 1];
            float z = M_raw[r][h*3+2] + P[g_off.off_mtype + (rt*H_HEADS + h)*3 + 2];
            float inv = 1.0f / m_sqrtf(x*x + y*y + z*z + 1e-10f);
            M0[r][h*3+0] = M_fin[r][h*3+0] = x * inv;
            M0[r][h*3+1] = M_fin[r][h*3+1] = y * inv;
            M0[r][h*3+2] = M_fin[r][h*3+2] = z * inv;
        }
    }
    float ax_phi_m[R_AX_M];
    for (int ra = 0; ra < R_AX_M; ++ra) ax_phi_m[ra] = dot_f32(&P[g_off.off_m_pphi + ra * PHASE_DIM], phi, PHASE_DIM);
    for (int km = 0; km < KM_TICKS; ++km) {
        for (int h = 0; h < H_HEADS; ++h) {
            const float* mq = &g_mqk_m[h * 9], *vm = &g_vmat_m[h * 9], *eh = &g_emacro_m[h * MACRO_ORBS];
            for (int i = 0; i < NUM_REGS; ++i) {
                const float* mi = &M_fin[i][h * 3];
                float q0 = mq[0]*mi[0]+mq[1]*mi[1]+mq[2]*mi[2];
                float q1 = mq[3]*mi[0]+mq[4]*mi[1]+mq[5]*mi[2];
                float q2 = mq[6]*mi[0]+mq[7]*mi[1]+mq[8]*mi[2];
                float z[NUM_REGS], mx = -1e30f;
                for (int j = 0; j < NUM_REGS; ++j) {
                    const float* mj = &M_fin[j][h * 3];
                    z[j] = (q0*mj[0] + q1*mj[1] + q2*mj[2]) + eh[g_macro_orb[i][j]];
                    if (z[j] > mx) mx = z[j];
                }
                float sm = 0, u0 = 0, u1 = 0, u2 = 0;
                for (int j = 0; j < NUM_REGS; ++j) {
                    float w = m_expf(z[j] - mx); sm += w;
                    u0 += w*M_fin[j][h*3+0]; u1 += w*M_fin[j][h*3+1]; u2 += w*M_fin[j][h*3+2];
                }
                float is = 1.0f / sm; u0 *= is; u1 *= is; u2 *= is;
                float Bi[3] = {
                    vm[0]*u0+vm[1]*u1+vm[2]*u2,
                    vm[3]*u0+vm[4]*u1+vm[5]*u2,
                    vm[6]*u0+vm[7]*u1+vm[8]*u2
                };
                s2_llg_scalar(mi, Bi, g_com_ma[h], g_gam_ma[h], &Mmid[i][h * 3]);
            }
        }
        for (int i = 0; i < NUM_REGS; ++i) {
            float axm[R_AX_M], hidm[D_HID_M], dnm[R_AX_M], bmm[D_DIM];
            for (int ra = 0; ra < R_AX_M; ++ra) {
                axm[ra] = ax_phi_m[ra]
                        + dot_f32(&P[g_off.off_m_pin + ra*(2*D_DIM)],         Mmid[i], D_DIM)
                        + dot_f32(&P[g_off.off_m_pin + ra*(2*D_DIM) + D_DIM], M0[i],   D_DIM);
            }
            for (int u = 0; u < D_HID_M; ++u) {
                float a = P[g_off.off_m_bup + u] + dot_f32(&P[g_off.off_m_wup + u*R_AX_M], axm, R_AX_M);
                hidm[u] = a * m_sigf(a);
            }
            for (int ra = 0; ra < R_AX_M; ++ra) {
                dnm[ra] = axm[ra] + P[g_off.off_m_bdn + ra] + dot_f32(&P[g_off.off_m_wdn + ra*D_HID_M], hidm, D_HID_M);
            }
            for (int d = 0; d < D_DIM; ++d) {
                bmm[d] = P[g_off.off_m_bout + d] + dot_f32(&P[g_off.off_m_qout + d*R_AX_M], dnm, R_AX_M);
            }
            for (int h = 0; h < H_HEADS; ++h)
                s2_llg_scalar(&Mmid[i][h*3], &bmm[h*3], g_com_mm[h], g_gam_mm[h], &M_fin[i][h*3]);
        }
    }

    // 5. Decoupled Value / Margin Readout (val_mode == 3)
    float zval[VAL_FEAT];
    for (int d = 0; d < D_DIM; ++d) {
        float mu0 = 0.25f * (M_fin[0][d] + M_fin[1][d] + M_fin[2][d] + M_fin[3][d]);
        float mu1 = 0.25f * (M_fin[4][d] + M_fin[5][d] + M_fin[6][d] + M_fin[7][d]);
        float mu2 = 0.25f * (M_fin[8][d] + M_fin[9][d] + M_fin[10][d] + M_fin[11][d]);
        zval[0*D_DIM + d] = mu0;
        zval[1*D_DIM + d] = mu1;
        zval[2*D_DIM + d] = mu2;
        zval[3*D_DIM + d] = 0.50f * (M_fin[12][d] + M_fin[13][d]);
        zval[4*D_DIM + d] = M_fin[14][d];
        zval[5*D_DIM + d] = M_glb[d];
        float v0 = 0, v1 = 0, v2 = 0;
        for (int c = 0; c < 4; ++c) {
            float d0 = M_fin[c][d] - mu0;     v0 += d0 * d0;
            float d1 = M_fin[4+c][d] - mu1;   v1 += d1 * d1;
            float d2 = M_fin[8+c][d] - mu2;   v2 += d2 * d2;
        }
        zval[6*D_DIM + d] = m_sqrtf(0.25f * v0 + 1e-6f);
        zval[7*D_DIM + d] = m_sqrtf(0.25f * v1 + 1e-6f);
        zval[8*D_DIM + d] = m_sqrtf(0.25f * v2 + 1e-6f);
    }
    copy_bytes(&zval[9 * D_DIM], M_norm, MNORM_DIM * 4);

    float u_val[R_V], u_mar[R_M];
    for (int r = 0; r < R_V; ++r) u_val[r] = dot_f32(&P[g_off.off_vthin + r * VAL_FEAT], zval, VAL_FEAT);
    for (int r = 0; r < R_M; ++r) u_mar[r] = dot_f32(&P[g_off.off_vmar  + r * VAL_FEAT], zval, VAL_FEAT);

    float vr = P[g_off.off_bv2] + dot_f32(&P[g_off.off_wvphi], phi, PHASE_DIM);
    float mr = P[g_off.off_bm2] + dot_f32(&P[g_off.off_wmphi], phi, PHASE_DIM);
    for (int r = 0; r < R_V; ++r) {
        float wv = P[g_off.off_wvp + r * 14] + dot_f32(&P[g_off.off_wvp + r * 14 + 1], phi, PHASE_DIM);
        vr += wv * u_val[r];
        float fg = dot_f32(&P[g_off.off_wvfg + r * PHASE_DIM], phi, PHASE_DIM);
        float fb = dot_f32(&P[g_off.off_wvfb + r * PHASE_DIM], phi, PHASE_DIM);
        float zr = (1.0f + m_tanhf(fg)) * u_val[r] + fb;
        vr += P[g_off.off_wv2r + r] * (zr * m_sigf(zr));
    }
    for (int r = 0; r < R_M; ++r) {
        float wm = P[g_off.off_wmp + r * 14] + dot_f32(&P[g_off.off_wmp + r * 14 + 1], phi, PHASE_DIM);
        mr += wm * u_mar[r];
    }
    g_batch_val[b] = m_tanhf(vr);
    g_batch_mar[b] = m_tanhf(mr);

    // 6. Policy Readout (pol_ctx_mode == 3)
    float pq_b[4][POL_HID], pe_b[4][POL_HID], pdc_b[3][POL_HID], psc[POL_HID], pmfin[POL_HID];
    for (int j = 0; j < POL_HID; ++j) {
        psc[j] = 1.0f + m_tanhf(dot_f32(&g_w_pfg[j * PHASE_DIM], phi, PHASE_DIM));
        pmfin[j] = dot_f32(&P[g_off.off_wpmfin + j * R_V], u_val, R_V);
        float a0 = g_palph[0][j], a1 = g_palph[1][j], a2 = g_palph[2][j], a3 = g_palph[3][j];
        for (int q = 0; q < 4; ++q) {
            float ri = dot_f32(&g_w_pqin[j*D_DIM],  M_raw[q],     D_DIM);
            float fi = dot_f32(&g_w_pqin[j*D_DIM],  M_fin[q],     D_DIM);
            float ro = dot_f32(&g_w_pqout[j*D_DIM], M_raw[4 + q], D_DIM);
            float fo = dot_f32(&g_w_pqout[j*D_DIM], M_fin[4 + q], D_DIM);
            pq_b[q][j] = ((1.0f - a0)*ri + a0*fi) + ((1.0f - a1)*ro + a1*fo);
        }
        for (int e = 0; e < 4; ++e) {
            float re = dot_f32(&g_w_pe[j*D_DIM], M_raw[8 + e], D_DIM);
            float fe = dot_f32(&g_w_pe[j*D_DIM], M_fin[8 + e], D_DIM);
            pe_b[e][j] = (1.0f - a2)*re + a2*fe;
        }
        for (int d = 0; d < 3; ++d) {
            float rd = dot_f32(&g_w_pdc[j*D_DIM], M_raw[12 + d], D_DIM);
            float fd = dot_f32(&g_w_pdc[j*D_DIM], M_fin[12 + d], D_DIM);
            pdc_b[d][j] = (1.0f - a3)*rd + a3*fd;
        }
    }
    float cleg_phi = P[g_off.off_cleg + 0]*phi[0] + P[g_off.off_cleg + 1]*phi[1] + P[g_off.off_cleg + 2]*phi[2];
    const float* wleg_p = &P[g_off.off_wleg];
    float* out_lg = &g_batch_logits[b * 65];
    for (int sq = 0; sq < 64; ++sq) {
        int qi = g_sq_q_idx[sq], ec = g_sq_e_cnt[sq], dc = g_sq_dc_cnt[sq];
        const float* si = &Scur_aos[sq * D_DIM];
        const float* dfi = df_all + sq * HOPF_FEATS;
        float sk0 = dfi[8], sk1 = dfi[11], sk2 = dfi[14], sk3 = dfi[15], sk4 = dfi[17];
        float l = P[g_off.off_bp2];
        for (int j = 0; j < POL_HID; ++j) {
            const float* wps = &P[g_off.off_wpskip + j * POL_SKIP];
            float u = P[g_off.off_bp1 + j] + pmfin[j]
                    + wps[0]*sk0 + wps[1]*sk1 + wps[2]*sk2 + wps[3]*sk3 + wps[4]*sk4
                    + dot_f32(&g_w_pself[j * D_DIM], si, D_DIM);
            if (qi >= 0) u += pq_b[qi][j];
            if (ec == 1) u += pe_b[g_sq_e_idx[sq][0] - 8][j];
            else if (ec == 2) u += 0.5f * (pe_b[g_sq_e_idx[sq][0] - 8][j] + pe_b[g_sq_e_idx[sq][1] - 8][j]);
            if (dc == 1) u += pdc_b[g_sq_dc_idx[sq][0] - 12][j];
            else if (dc == 2) u += 0.5f * (pdc_b[g_sq_dc_idx[sq][0] - 12][j] + pdc_b[g_sq_dc_idx[sq][1] - 12][j]);
            float z = psc[j] * u;
            l += P[g_off.off_wp2 + j] * (z * m_sigf(z));
        }
        float z_leg = cleg_phi + dot_f32(wleg_p, si, D_DIM);
        out_lg[sq] = l - g_alpha_leg * m_spf(-z_leg);
    }
    out_lg[64] = P[g_off.off_bpass] + dot_f32(&P[g_off.off_wpass], M_glb, D_DIM);
}

WASM_EXPORT void wasm_eval_batch_cpu(int B) {
    if (B > MAX_BATCH) B = MAX_BATCH;
    for (int b = 0; b < B; ++b) eval_one_cpu(b);
}

// Unpack WebGL2 17xB RGBA32F readback directly into g_batch_logits / val / mar
WASM_EXPORT void wasm_unpack_gpu_readback(int B) {
    if (B > MAX_BATCH) B = MAX_BATCH;
    for (int b = 0; b < B; ++b) {
        const float* src = &g_gpu_readback[b * 68];
        float* dst = &g_batch_logits[b * 65];
        for (int i = 0; i < 65; ++i) dst[i] = src[i];
        g_batch_val[b] = src[65];
        g_batch_mar[b] = src[66];
    }
}

// -----------------------------------------------------------------------------
// Exact Single-Tree PUCT MCTS Engine (Compact Dynamic Edge Arena + Eval Cache)
// -----------------------------------------------------------------------------
typedef struct {
    float prior;
    float w;
    int32_t n;
    int32_t child;
    uint16_t vl;
    uint8_t move;
    uint8_t pad;
} MctsEdge;

typedef struct {
    uint64_t my, opp;
    float node_w, node_v, node_mar;
    int32_t edge_off;
    int32_t node_n, node_done;
    uint8_t num_moves, state, is_term, pad;
} MctsNode;

typedef struct {
    uint64_t my, opp;
    float val, mar;
    float logits[65];
} EvalCacheEntry;

static MctsNode g_nodes[MAX_NODES];
static MctsEdge g_edges[MAX_EDGES];
static EvalCacheEntry g_ecache[CACHE_SIZE];

static int g_root_id = -1;
static int g_node_cnt = 0;
static int g_edge_cnt = 0;
static int g_total_sims = 0;
static int g_cache_hits = 0;
static int g_neural_evals = 0;
static int g_in_flight = 0;
static uint32_t g_mcts_gen = 1;

#define MCTS_WAVE_SLOTS 3
static uint32_t g_slot_gen[MCTS_WAVE_SLOTS];
static int     g_leaf_node[MCTS_WAVE_SLOTS][MAX_BATCH];
static int     g_path_len[MCTS_WAVE_SLOTS][MAX_BATCH];
static int     g_path_node[MCTS_WAVE_SLOTS][MAX_BATCH][MAX_DEPTH];
static uint8_t g_path_edge[MCTS_WAVE_SLOTS][MAX_BATCH][MAX_DEPTH];

static inline uint32_t hash_board(uint64_t m, uint64_t o) {
    uint64_t h = m * 0x9e3779b97f4a7c15ULL ^ (o * 0xbf58476d1ce4e5b9ULL);
    h ^= h >> 30; h *= 0xbf58476d1ce4e5b9ULL; h ^= h >> 27;
    return (uint32_t)(h & CACHE_MASK);
}

static int init_mcts_node(uint64_t my, uint64_t opp) {
    if (g_node_cnt >= MAX_NODES) return -1;
    int nid = g_node_cnt++;
    MctsNode* nd = &g_nodes[nid];
    nd->my = my; nd->opp = opp;
    nd->node_w = 0.0f; nd->node_v = 0.0f; nd->node_mar = 0.0f;
    nd->node_n = 0; nd->node_done = 0;
    uint64_t leg = legal_moves_bb(my, opp);
    if (leg != 0ULL) {
        int nm = popcnt64(leg);
        if (g_edge_cnt + nm > MAX_EDGES) { g_node_cnt--; return -1; }
        nd->edge_off = g_edge_cnt;
        nd->num_moves = (uint8_t)nm;
        nd->is_term = 0; nd->state = 0;
        uint64_t rem = leg;
        for (int k = 0; k < nm; ++k) {
            int sq = ctz64(rem); rem &= rem - 1;
            MctsEdge* e = &g_edges[g_edge_cnt++];
            e->prior = 0.0f; e->w = 0.0f; e->n = 0; e->child = -1; e->vl = 0; e->move = (uint8_t)sq;
        }
    } else if (legal_moves_bb(opp, my) != 0ULL) {
        if (g_edge_cnt + 1 > MAX_EDGES) { g_node_cnt--; return -1; }
        nd->edge_off = g_edge_cnt;
        nd->num_moves = 1; nd->is_term = 0; nd->state = 0;
        MctsEdge* e = &g_edges[g_edge_cnt++];
        e->prior = 1.0f; e->w = 0.0f; e->n = 0; e->child = -1; e->vl = 0; e->move = 64;
    } else {
        nd->edge_off = 0; nd->num_moves = 0; nd->is_term = 1; nd->state = 2;
        int diff = popcnt64(my) - popcnt64(opp);
        nd->node_v = (diff > 0) ? 1.0f : ((diff < 0) ? -1.0f : 0.0f);
        nd->node_mar = (float)diff / 64.0f;
    }
    return nid;
}

static void expand_node_from_logits(int nid, const float* lg, float val, float mar, float inv_pol_temp) {
    MctsNode* nd = &g_nodes[nid];
    nd->node_v = val;
    nd->node_mar = mar;
    int nm = nd->num_moves;
    if (nm <= 0) { nd->state = 2; return; }
    if (nm == 1) {
        g_edges[nd->edge_off].prior = 1.0f;
        nd->state = 2;
        return;
    }
    float mx = -1e30f;
    for (int k = 0; k < nm; ++k) {
        float v = lg[g_edges[nd->edge_off + k].move];
        if (v > mx) mx = v;
    }
    float sm = 0.0f;
    for (int k = 0; k < nm; ++k) {
        float e = m_expf((lg[g_edges[nd->edge_off + k].move] - mx) * inv_pol_temp);
        g_edges[nd->edge_off + k].prior = e;
        sm += e;
    }
    float inv = 1.0f / (sm > 1e-12f ? sm : 1e-12f);
    for (int k = 0; k < nm; ++k) g_edges[nd->edge_off + k].prior *= inv;
    nd->state = 2;
}

WASM_EXPORT int wasm_mcts_get_max_legal(void) {
    return 36;
}

WASM_EXPORT void wasm_mcts_clear_cache(void) {
    for (int i = 0; i < CACHE_SIZE; ++i) { g_ecache[i].my = 0ULL; g_ecache[i].opp = 0ULL; }
    g_root_id = -1;
    g_node_cnt = 0;
    g_edge_cnt = 0;
    g_in_flight = 0;
    g_mcts_gen += 1u;
}

WASM_EXPORT int wasm_mcts_reset_root(uint32_t my_lo, uint32_t my_hi, uint32_t opp_lo, uint32_t opp_hi, int reuse) {
    uint64_t my  = ((uint64_t)my_hi << 32)  | (uint64_t)my_lo;
    uint64_t opp = ((uint64_t)opp_hi << 32) | (uint64_t)opp_lo;
    int prev_in_flight = g_in_flight;
    g_total_sims = 0;
    g_cache_hits = 0;
    g_neural_evals = 0;
    g_in_flight = 0;
    g_mcts_gen += 1u;

    int reused = 0;
    if (reuse && prev_in_flight == 0 && g_node_cnt > 0 && g_node_cnt < (MAX_NODES * 7) / 8 && g_edge_cnt < (MAX_EDGES * 7) / 8) {
        int r = g_root_id;
        if (r >= 0 && r < g_node_cnt) {
            if (g_nodes[r].my == my && g_nodes[r].opp == opp && g_nodes[r].state != 1) {
                reused = 1;
            } else if (g_nodes[r].state == 2) {
                int nm = g_nodes[r].num_moves;
                for (int k = 0; k < nm && !reused; ++k) {
                    int c1 = g_edges[g_nodes[r].edge_off + k].child;
                    if (c1 < 0 || c1 >= g_node_cnt) continue;
                    if (g_nodes[c1].my == my && g_nodes[c1].opp == opp && g_nodes[c1].state != 1) { g_root_id = c1; reused = 1; break; }
                    if (g_nodes[c1].state == 2) {
                        int nm2 = g_nodes[c1].num_moves;
                        for (int j = 0; j < nm2 && !reused; ++j) {
                            int c2 = g_edges[g_nodes[c1].edge_off + j].child;
                            if (c2 < 0 || c2 >= g_node_cnt) continue;
                            if (g_nodes[c2].my == my && g_nodes[c2].opp == opp && g_nodes[c2].state != 1) { g_root_id = c2; reused = 1; break; }
                        }
                    }
                }
            }
        }
    }
    if (!reused) {
        g_node_cnt = 0; g_edge_cnt = 0;
        g_root_id = init_mcts_node(my, opp);
    }
    return (g_root_id >= 0 && g_root_id < g_node_cnt && g_nodes[g_root_id].state == 2) ? 1 : 0; // 1 if root already expanded
}

WASM_EXPORT int wasm_mcts_select_batch_slot(int slot, int B_target, int max_sims,
                                            float c_puct, float vl_weight, float fpu_red, float inv_pol_temp) {
    slot = ((slot % MCTS_WAVE_SLOTS) + MCTS_WAVE_SLOTS) % MCTS_WAVE_SLOTS;
    if (inv_pol_temp <= 0.0f) inv_pol_temp = 1.0f;
    if (B_target > MAX_BATCH) B_target = MAX_BATCH;
    if (B_target < 1) B_target = 1;
    int root = g_root_id;
    if (root < 0 || root >= g_node_cnt) return 0;
    if (g_nodes[root].is_term) return 0;

    // Root unexpanded? Queue just root!
    if (g_nodes[root].state == 0) {
        uint32_t h = hash_board(g_nodes[root].my, g_nodes[root].opp);
        if (g_ecache[h].my == g_nodes[root].my && g_ecache[h].opp == g_nodes[root].opp && (g_nodes[root].my | g_nodes[root].opp) != 0ULL) {
            expand_node_from_logits(root, g_ecache[h].logits, g_ecache[h].val, g_ecache[h].mar, inv_pol_temp);
            g_nodes[root].node_done += 1;
            g_nodes[root].node_w += g_ecache[h].val;
            g_total_sims += 1;
            g_cache_hits += 1;
        } else {
            g_nodes[root].state = 1;
            g_slot_gen[slot] = g_mcts_gen;
            g_leaf_node[slot][0] = root;
            g_path_len[slot][0] = 0;
            g_batch_my[0] = g_nodes[root].my;
            g_batch_opp[0] = g_nodes[root].opp;
            run_layer0_one(0, g_batch_my[0], g_batch_opp[0]);
            g_in_flight += 1;
            return 1;
        }
    }
    if (g_nodes[root].state != 2) return 0;

    int root_done = g_nodes[root].node_done;
    int eff_B = root_done + 16;
    if (eff_B < 16) eff_B = 16;
    if (eff_B > B_target) eff_B = B_target;
    int rem_budget = (max_sims > 0) ? (max_sims - g_total_sims - g_in_flight) : eff_B;
    if (eff_B > rem_budget) eff_B = rem_budget;
    if (eff_B <= 0) return 0;

    int bn = 0;
    int max_tries = eff_B * 6 + 48;
    int pn[MAX_DEPTH];
    uint8_t pe[MAX_DEPTH];

    for (int tr = 0; tr < max_tries && bn < eff_B; ++tr) {
        if (max_sims > 0 && g_total_sims + g_in_flight + bn >= max_sims) break;
        if (g_node_cnt >= MAX_NODES - 4 || g_edge_cnt >= MAX_EDGES - 40) break;

        int cur = root;
        int depth = 0;
        int aborted = 0;

        while (depth < MAX_DEPTH) {
            MctsNode* nd = &g_nodes[cur];
            if (nd->state != 2 || nd->is_term) break;
            int nm = nd->num_moves;
            float pq = (nd->node_done > 0) ? (nd->node_w / (float)nd->node_done) : nd->node_v;
            float fpu = pq - fpu_red;
            if (fpu > 1.0f) fpu = 1.0f; else if (fpu < -1.0f) fpu = -1.0f;
            float sqrt_n = m_sqrtf((float)(nd->node_n > 1 ? nd->node_n : 1));
            MctsEdge* edges = &g_edges[nd->edge_off];

            float best_sc = -1e30f;
            int best_k = -1;
            int k = 0;
#ifdef __wasm_simd128__
            v128_t v_fpu = wasm_f32x4_splat(fpu);
            v128_t v_neg1 = wasm_f32x4_splat(-1.0f);
            v128_t v_one = wasm_f32x4_splat(1.0f);
            v128_t v_vlw = wasm_f32x4_splat(vl_weight);
            v128_t v_cs = wasm_f32x4_splat(c_puct * sqrt_n);
            v128_t v_zero = wasm_i32x4_splat(0);
            for (; k + 4 <= nm; k += 4) {
                v128_t en = wasm_i32x4_make(edges[k].n, edges[k+1].n, edges[k+2].n, edges[k+3].n);
                v128_t evl = wasm_i32x4_make((int)edges[k].vl, (int)edges[k+1].vl, (int)edges[k+2].vl, (int)edges[k+3].vl);
                v128_t nv = wasm_i32x4_add(en, evl);
                v128_t fnv = wasm_f32x4_convert_i32x4(nv);
                v128_t fevl = wasm_f32x4_convert_i32x4(evl);
                v128_t w = wasm_f32x4_make(edges[k].w, edges[k+1].w, edges[k+2].w, edges[k+3].w);
                v128_t pr = wasm_f32x4_make(edges[k].prior, edges[k+1].prior, edges[k+2].prior, edges[k+3].prior);
                v128_t has_n = wasm_i32x4_gt(en, v_zero);
                v128_t has_vl = wasm_i32x4_gt(evl, v_zero);
                v128_t q_vis = wasm_f32x4_div(wasm_f32x4_sub(w, wasm_f32x4_mul(v_vlw, fevl)),
                                              wasm_f32x4_max(fnv, v_one));
                v128_t q_unvis = wasm_v128_bitselect(v_neg1, v_fpu, has_vl);
                v128_t q = wasm_v128_bitselect(q_vis, q_unvis, has_n);
                v128_t sc = wasm_f32x4_add(q, wasm_f32x4_div(wasm_f32x4_mul(v_cs, pr), wasm_f32x4_add(v_one, fnv)));
                float s0 = wasm_f32x4_extract_lane(sc, 0); if (s0 > best_sc) { best_sc = s0; best_k = k; }
                float s1 = wasm_f32x4_extract_lane(sc, 1); if (s1 > best_sc) { best_sc = s1; best_k = k + 1; }
                float s2 = wasm_f32x4_extract_lane(sc, 2); if (s2 > best_sc) { best_sc = s2; best_k = k + 2; }
                float s3 = wasm_f32x4_extract_lane(sc, 3); if (s3 > best_sc) { best_sc = s3; best_k = k + 3; }
            }
#endif
            for (; k < nm; ++k) {
                int en = edges[k].n, evl = edges[k].vl;
                int nv = en + evl;
                float q = (en > 0) ? ((edges[k].w - vl_weight * (float)evl) / (float)nv) : ((evl > 0) ? -1.0f : fpu);
                float sc = q + c_puct * edges[k].prior * sqrt_n / (1.0f + (float)nv);
                if (sc > best_sc) { best_sc = sc; best_k = k; }
            }
            if (best_k < 0) { aborted = 1; break; }

            pn[depth] = cur;
            pe[depth] = (uint8_t)best_k;
            edges[best_k].vl += 1;
            nd->node_n += 1;

            int nxt = edges[best_k].child;
            if (nxt < 0) {
                uint64_t cm = nd->my, co = nd->opp;
                int mv = edges[best_k].move;
                uint64_t nm_bb, no_bb;
                if (mv == 64) { nm_bb = co; no_bb = cm; }
                else {
                    uint64_t fl = flips_bb(cm, co, mv);
                    nm_bb = co & ~fl;
                    no_bb = cm | (1ULL << mv) | fl;
                }
                nxt = init_mcts_node(nm_bb, no_bb);
                if (nxt < 0) { ++depth; aborted = 1; break; }
                edges[best_k].child = nxt;
            }
            cur = nxt;
            ++depth;
        }

        if (aborted) {
            for (int d = depth - 1; d >= 0; --d) {
                MctsNode* p = &g_nodes[pn[d]];
                if (g_edges[p->edge_off + pe[d]].vl > 0) g_edges[p->edge_off + pe[d]].vl -= 1;
                if (p->node_n > 0) p->node_n -= 1;
            }
            continue;
        }

        MctsNode* leaf = &g_nodes[cur];
        if (leaf->is_term) {
            float v = leaf->node_v;
            leaf->node_done += 1;
            leaf->node_w += v;
            for (int d = depth - 1; d >= 0; --d) {
                v = -v;
                MctsNode* p = &g_nodes[pn[d]];
                MctsEdge* e = &g_edges[p->edge_off + pe[d]];
                if (e->vl > 0) e->vl -= 1;
                e->n += 1; e->w += v;
                p->node_done += 1; p->node_w += v;
            }
            g_total_sims += 1;
        } else if (leaf->state == 0) {
            uint32_t h = hash_board(leaf->my, leaf->opp);
            if (g_ecache[h].my == leaf->my && g_ecache[h].opp == leaf->opp && (leaf->my | leaf->opp) != 0ULL) {
                float v = g_ecache[h].val;
                expand_node_from_logits(cur, g_ecache[h].logits, v, g_ecache[h].mar, inv_pol_temp);
                leaf->node_done += 1;
                leaf->node_w += v;
                for (int d = depth - 1; d >= 0; --d) {
                    v = -v;
                    MctsNode* p = &g_nodes[pn[d]];
                    MctsEdge* e = &g_edges[p->edge_off + pe[d]];
                    if (e->vl > 0) e->vl -= 1;
                    e->n += 1; e->w += v;
                    p->node_done += 1; p->node_w += v;
                }
                g_total_sims += 1;
                g_cache_hits += 1;
            } else {
                leaf->state = 1;
                g_leaf_node[slot][bn] = cur;
                g_path_len[slot][bn] = depth;
                for (int d = 0; d < depth; ++d) { g_path_node[slot][bn][d] = pn[d]; g_path_edge[slot][bn][d] = pe[d]; }
                g_batch_my[bn] = leaf->my;
                g_batch_opp[bn] = leaf->opp;
                run_layer0_one(bn, leaf->my, leaf->opp);
                ++bn;
            }
        } else {
            // Already in-flight in this batch: undo VL
            for (int d = depth - 1; d >= 0; --d) {
                MctsNode* p = &g_nodes[pn[d]];
                if (g_edges[p->edge_off + pe[d]].vl > 0) g_edges[p->edge_off + pe[d]].vl -= 1;
                if (p->node_n > 0) p->node_n -= 1;
            }
        }
    }
    if (bn > 0) {
        g_slot_gen[slot] = g_mcts_gen;
        g_in_flight += bn;
    }
    return bn;
}

WASM_EXPORT int wasm_mcts_select_batch(int B_target, int max_sims, float c_puct, float vl_weight, float fpu_red, float inv_pol_temp) {
    return wasm_mcts_select_batch_slot(0, B_target, max_sims, c_puct, vl_weight, fpu_red, inv_pol_temp);
}

WASM_EXPORT void wasm_mcts_expand_backprop_slot(int slot, int bn, float inv_pol_temp) {
    slot = ((slot % MCTS_WAVE_SLOTS) + MCTS_WAVE_SLOTS) % MCTS_WAVE_SLOTS;
    if (g_slot_gen[slot] != g_mcts_gen) return;
    if (bn < 0) return;
    if (bn > MAX_BATCH) bn = MAX_BATCH;
    if (inv_pol_temp <= 0.0f) inv_pol_temp = 1.0f;
    for (int b = 0; b < bn; ++b) {
        int nid = g_leaf_node[slot][b];
        if (nid < 0 || nid >= g_node_cnt) continue;
        const float* lg = &g_batch_logits[b * 65];
        float val = g_batch_val[b];
        float mar = g_batch_mar[b];
        MctsNode* leaf = &g_nodes[nid];
        if (!leaf->is_term && leaf->state == 1) {
            uint32_t h = hash_board(leaf->my, leaf->opp);
            g_ecache[h].my = leaf->my; g_ecache[h].opp = leaf->opp;
            g_ecache[h].val = val; g_ecache[h].mar = mar;
            for (int i = 0; i < 65; ++i) g_ecache[h].logits[i] = lg[i];
            expand_node_from_logits(nid, lg, val, mar, inv_pol_temp);
        }
        float v = val;
        leaf->node_done += 1;
        leaf->node_w += v;
        int plen = g_path_len[slot][b];
        for (int d = plen - 1; d >= 0; --d) {
            v = -v;
            MctsNode* p = &g_nodes[g_path_node[slot][b][d]];
            MctsEdge* e = &g_edges[p->edge_off + g_path_edge[slot][b][d]];
            if (e->vl > 0) e->vl -= 1;
            e->n += 1; e->w += v;
            p->node_done += 1; p->node_w += v;
        }
        g_total_sims += 1;
        g_neural_evals += 1;
    }
    g_in_flight -= bn;
    if (g_in_flight < 0) g_in_flight = 0;
}

WASM_EXPORT void wasm_mcts_expand_backprop(int bn, float inv_pol_temp) {
    wasm_mcts_expand_backprop_slot(0, bn, inv_pol_temp);
}

// Result struct written into linear memory for zero-hassle JS readback
static struct {
    int32_t best_move;
    int32_t total_sims;
    int32_t cache_hits;
    int32_t neural_evals;
    int32_t nodes;
    int32_t root_done;
    int32_t pv_len;
    int32_t pv_moves[8];
    float   root_q;
    float   root_mar;
    int32_t num_root_moves;
    int32_t move_sq[36];
    int32_t move_n[36];
    float   move_q[36];
    float   move_prior[36];
} g_mcts_res;

WASM_EXPORT int wasm_mcts_get_total_sims(void) {
    return g_total_sims;
}

static uintptr_t fill_mcts_result_from_node(int root, int use_lcb) {
    g_mcts_res.total_sims = g_total_sims;
    g_mcts_res.cache_hits = g_cache_hits;
    g_mcts_res.neural_evals = g_neural_evals;
    g_mcts_res.nodes = g_node_cnt;
    if (root < 0 || root >= g_node_cnt) {
        g_mcts_res.root_done = 0;
        g_mcts_res.root_mar = 0.0f;
        g_mcts_res.num_root_moves = 0;
        g_mcts_res.best_move = -1;
        g_mcts_res.root_q = 0.0f;
        g_mcts_res.pv_len = 0;
        return (uintptr_t)&g_mcts_res;
    }
    MctsNode* nd = &g_nodes[root];
    int nm = nd->num_moves;
    if (nm > 36) nm = 36;
    g_mcts_res.root_done = nd->node_done;
    g_mcts_res.root_mar = nd->node_mar;
    g_mcts_res.num_root_moves = nm;
    if (nm <= 0) {
        g_mcts_res.best_move = -1; g_mcts_res.root_q = nd->node_v; g_mcts_res.pv_len = 0;
        return (uintptr_t)&g_mcts_res;
    }
    MctsEdge* edges = &g_edges[nd->edge_off];
    int max_n = 0;
    for (int k = 0; k < nm; ++k) {
        g_mcts_res.move_sq[k] = (edges[k].move == 64) ? -1 : (int)edges[k].move;
        g_mcts_res.move_n[k]  = edges[k].n;
        g_mcts_res.move_q[k]  = (edges[k].n > 0) ? (edges[k].w / (float)edges[k].n) : nd->node_v;
        g_mcts_res.move_prior[k] = edges[k].prior;
        if (edges[k].n > max_n) max_n = edges[k].n;
    }
    int best_k = 0, best_n = -1;
    float best_q = -1e30f;
    if (max_n <= 0) {
        float best_p = -1e30f;
        for (int k = 0; k < nm; ++k) if (edges[k].prior > best_p) { best_p = edges[k].prior; best_k = k; }
        best_q = nd->node_v;
    } else if (use_lcb) {
        int min_n = max_n >> 2; if (min_n < 1) min_n = 1;
        float best_lcb = -1e30f;
        for (int k = 0; k < nm; ++k) {
            if (edges[k].n < min_n) continue;
            float q = edges[k].w / (float)edges[k].n;
            float lcb = q - 1.25f / m_sqrtf((float)edges[k].n);
            if (lcb > best_lcb || (lcb == best_lcb && edges[k].n > best_n)) {
                best_lcb = lcb; best_q = q; best_n = edges[k].n; best_k = k;
            }
        }
    } else {
        for (int k = 0; k < nm; ++k) {
            float q = (edges[k].n > 0) ? (edges[k].w / (float)edges[k].n) : (-1e6f + edges[k].prior);
            if (edges[k].n > best_n || (edges[k].n == best_n && q > best_q)) {
                best_n = edges[k].n; best_q = q; best_k = k;
            }
        }
    }
    int mv = (edges[best_k].move == 64) ? -1 : (int)edges[best_k].move;
    g_mcts_res.best_move = mv;
    g_mcts_res.root_q = best_q;

    int pvl = 0;
    g_mcts_res.pv_moves[pvl++] = mv;
    int cur = edges[best_k].child;
    while (cur >= 0 && cur < g_node_cnt && pvl < 8) {
        MctsNode* cn = &g_nodes[cur];
        if (cn->num_moves <= 0) break;
        MctsEdge* ce = &g_edges[cn->edge_off];
        int ck = -1, best_cn = 0;
        for (int k = 0; k < cn->num_moves; ++k) if (ce[k].n > best_cn) { best_cn = ce[k].n; ck = k; }
        if (ck < 0) break;
        g_mcts_res.pv_moves[pvl++] = (ce[ck].move == 64) ? -1 : (int)ce[ck].move;
        cur = ce[ck].child;
    }
    g_mcts_res.pv_len = pvl;
    return (uintptr_t)&g_mcts_res;
}

WASM_EXPORT uintptr_t wasm_mcts_get_result(int use_lcb) {
    return fill_mcts_result_from_node(g_root_id, use_lcb);
}

// Strictly read-only peek into existing MCTS tree (zero mutation to tree, root, or ecache!)
WASM_EXPORT uintptr_t wasm_mcts_peek_root(uint32_t my_lo, uint32_t my_hi, uint32_t opp_lo, uint32_t opp_hi, int use_lcb) {
    if (g_in_flight != 0 || g_node_cnt <= 0 || g_root_id < 0 || g_root_id >= g_node_cnt) return 0;
    uint64_t my  = ((uint64_t)my_hi << 32)  | (uint64_t)my_lo;
    uint64_t opp = ((uint64_t)opp_hi << 32) | (uint64_t)opp_lo;
    int r = g_root_id;
    int hit = -1;
    if (g_nodes[r].my == my && g_nodes[r].opp == opp && g_nodes[r].state == 2 && !g_nodes[r].is_term) {
        hit = r;
    } else if (g_nodes[r].state == 2) {
        int nm = g_nodes[r].num_moves;
        for (int k = 0; k < nm && hit < 0; ++k) {
            int c1 = g_edges[g_nodes[r].edge_off + k].child;
            if (c1 < 0 || c1 >= g_node_cnt) continue;
            if (g_nodes[c1].my == my && g_nodes[c1].opp == opp && g_nodes[c1].state == 2 && !g_nodes[c1].is_term) {
                hit = c1; break;
            }
            if (g_nodes[c1].state == 2) {
                int nm2 = g_nodes[c1].num_moves;
                for (int j = 0; j < nm2 && hit < 0; ++j) {
                    int c2 = g_edges[g_nodes[c1].edge_off + j].child;
                    if (c2 >= 0 && c2 < g_node_cnt && g_nodes[c2].my == my && g_nodes[c2].opp == opp &&
                        g_nodes[c2].state == 2 && !g_nodes[c2].is_term) {
                        hit = c2; break;
                    }
                }
            }
        }
    }
    if (hit < 0 || g_nodes[hit].num_moves <= 0) return 0;
    return fill_mcts_result_from_node(hit, use_lcb);
}

// Strictly read-only 0-ply root priors from batch slot 0 outputs (zero mutation to tree or ecache!)
WASM_EXPORT uintptr_t wasm_mcts_eval_root_priors(uint32_t my_lo, uint32_t my_hi, uint32_t opp_lo, uint32_t opp_hi) {
    uint64_t my  = ((uint64_t)my_hi << 32)  | (uint64_t)my_lo;
    uint64_t opp = ((uint64_t)opp_hi << 32) | (uint64_t)opp_lo;
    const float* lg = g_batch_logits;
    float val = g_batch_val[0];
    float mar = g_batch_mar[0];
    if (val > 1.0f) val = 1.0f; else if (val < -1.0f) val = -1.0f;
    g_mcts_res.total_sims = 0;
    g_mcts_res.cache_hits = 0;
    g_mcts_res.neural_evals = 0;
    g_mcts_res.nodes = 0;
    g_mcts_res.root_done = 0;
    g_mcts_res.root_q = val;
    g_mcts_res.root_mar = mar;
    uint64_t leg = legal_moves_bb(my, opp);
    if (leg != 0ULL) {
        int nm = 0;
        uint64_t rem = leg;
        float mx = -1e30f;
        while (rem && nm < 36) {
            int sq = ctz64(rem); rem &= rem - 1;
            g_mcts_res.move_sq[nm] = sq;
            g_mcts_res.move_n[nm] = 0;
            g_mcts_res.move_q[nm] = val;
            float v = lg[sq];
            g_mcts_res.move_prior[nm] = v;
            if (v > mx) mx = v;
            ++nm;
        }
        g_mcts_res.num_root_moves = nm;
        int best_k = 0;
        if (nm == 1) {
            g_mcts_res.move_prior[0] = 1.0f;
        } else {
            float sm = 0.0f;
            for (int k = 0; k < nm; ++k) {
                float e = m_expf(g_mcts_res.move_prior[k] - mx);
                g_mcts_res.move_prior[k] = e;
                sm += e;
            }
            float inv = 1.0f / (sm > 1e-12f ? sm : 1e-12f);
            float best_p = -1e30f;
            for (int k = 0; k < nm; ++k) {
                g_mcts_res.move_prior[k] *= inv;
                if (g_mcts_res.move_prior[k] > best_p) { best_p = g_mcts_res.move_prior[k]; best_k = k; }
            }
        }
        g_mcts_res.best_move = g_mcts_res.move_sq[best_k];
        g_mcts_res.pv_moves[0] = g_mcts_res.move_sq[best_k];
        g_mcts_res.pv_len = 1;
    } else if (legal_moves_bb(opp, my) != 0ULL) {
        g_mcts_res.num_root_moves = 1;
        g_mcts_res.move_sq[0] = -1;
        g_mcts_res.move_n[0] = 0;
        g_mcts_res.move_q[0] = val;
        g_mcts_res.move_prior[0] = 1.0f;
        g_mcts_res.best_move = -1;
        g_mcts_res.pv_moves[0] = -1;
        g_mcts_res.pv_len = 1;
    } else {
        g_mcts_res.num_root_moves = 0;
        g_mcts_res.best_move = -1;
        g_mcts_res.pv_len = 0;
    }
    return (uintptr_t)&g_mcts_res;
}

// -----------------------------------------------------------------------------
// Exact Bitboard Endgame Solver (Ported from MarsV4 ExactEndgameSolver -> WASM i64)
// -----------------------------------------------------------------------------
typedef struct {
    uint64_t my, opp;
    int8_t lo, hi, best_sq;
    uint8_t emp;
} SolverSlot;

typedef struct { SolverSlot slot[2]; } SolverBucket;
static SolverBucket g_tt[TT_BUCKETS];
static uint64_t g_solver_nodes = 0;
static uint64_t g_solver_node_limit = 0;
static int g_solver_aborted = 0;

static const uint64_t K_QUAD[4] = {
    0x000000000F0F0F0FULL, 0x00000000F0F0F0F0ULL,
    0x0F0F0F0F00000000ULL, 0xF0F0F0F000000000ULL
};

static inline uint64_t odd_parity_mask(uint64_t emp_bb) {
    uint64_t m = 0ULL;
    if (popcnt64(emp_bb & K_QUAD[0]) & 1) m |= K_QUAD[0];
    if (popcnt64(emp_bb & K_QUAD[1]) & 1) m |= K_QUAD[1];
    if (popcnt64(emp_bb & K_QUAD[2]) & 1) m |= K_QUAD[2];
    if (popcnt64(emp_bb & K_QUAD[3]) & 1) m |= K_QUAD[3];
    return m;
}

static inline int static_sq_bonus(int sq, uint64_t occ) {
    if ((1ULL << sq) & K_CORNERS) return 360;
    switch (sq) {
        case 9:  return (occ & (1ULL << 0))  ? 20 : -140;
        case 14: return (occ & (1ULL << 7))  ? 20 : -140;
        case 49: return (occ & (1ULL << 56)) ? 20 : -140;
        case 54: return (occ & (1ULL << 63)) ? 20 : -140;
        case 1: case 8:   return (occ & (1ULL << 0))  ? 30 : -70;
        case 6: case 15:  return (occ & (1ULL << 7))  ? 30 : -70;
        case 48: case 57: return (occ & (1ULL << 56)) ? 30 : -70;
        case 55: case 62: return (occ & (1ULL << 63)) ? 30 : -70;
        default: return 0;
    }
}

static inline int stable_count(uint64_t p, uint64_t occ) {
    uint64_t fh = occ;
    fh &= fh >> 4; fh &= fh >> 2; fh &= fh >> 1;
    fh = (fh & 0x0101010101010101ULL) * 0xFFULL;
    uint64_t fv = occ;
    fv &= fv >> 32; fv &= fv >> 16; fv &= fv >> 8;
    fv = (fv & 0xFFULL) * 0x0101010101010101ULL;
    uint64_t s = p & (K_CORNERS | (fh & 0xFF000000000000FFULL) | (fv & 0x8181818181818181ULL));
    if (!s) return 0;
    for (;;) {
        uint64_t h_ok  = fh | ((s & 0x7F7F7F7F7F7F7F7FULL) << 1) | ((s & 0xFEFEFEFEFEFEFEFEULL) >> 1) | 0x8181818181818181ULL;
        uint64_t v_ok  = fv | (s << 8) | (s >> 8) | 0xFF000000000000FFULL;
        uint64_t d7_ok = ((s & 0x00FEFEFEFEFEFEFEULL) << 7) | ((s & 0x7F7F7F7F7F7F7F00ULL) >> 7) | 0xFF818181818181FFULL;
        uint64_t d9_ok = ((s & 0x007F7F7F7F7F7F7FULL) << 9) | ((s & 0xFEFEFEFEFEFEFE00ULL) >> 9) | 0xFF818181818181FFULL;
        uint64_t ns = s | (p & h_ok & v_ok & d7_ok & d9_ok);
        if (ns == s) break;
        s = ns;
    }
    return popcnt64(s);
}

static inline uint32_t tt_hash(uint64_t m, uint64_t o) {
    uint64_t h = m * 0x9e3779b97f4a7c15ULL ^ (o * 0xbf58476d1ce4e5b9ULL);
    h ^= h >> 30; h *= 0xbf58476d1ce4e5b9ULL; h ^= h >> 27;
    return (uint32_t)(h & TT_MASK);
}

static inline int probe_tt(uint32_t h, uint64_t my, uint64_t opp, int* lo, int* hi, int* bsq) {
    const SolverBucket* bk = &g_tt[h];
    for (int k = 0; k < 2; ++k) {
        if (bk->slot[k].my == my && bk->slot[k].opp == opp && bk->slot[k].emp > 0) {
            *lo = bk->slot[k].lo; *hi = bk->slot[k].hi; *bsq = bk->slot[k].best_sq;
            return 1;
        }
    }
    return 0;
}

static inline void store_tt(uint32_t h, uint64_t my, uint64_t opp, int nlo, int nhi, int bsq, int emp) {
    SolverBucket* bk = &g_tt[h];
    for (int k = 0; k < 2; ++k) {
        if (bk->slot[k].my == my && bk->slot[k].opp == opp && bk->slot[k].emp > 0) {
            if (nlo > bk->slot[k].lo) bk->slot[k].lo = (int8_t)nlo;
            if (nhi < bk->slot[k].hi) bk->slot[k].hi = (int8_t)nhi;
            if (bsq >= 0) bk->slot[k].best_sq = (int8_t)bsq;
            return;
        }
    }
    int idx = (emp >= (int)bk->slot[0].emp) ? 0 : 1;
    bk->slot[idx].my = my; bk->slot[idx].opp = opp;
    bk->slot[idx].lo = (int8_t)nlo; bk->slot[idx].hi = (int8_t)nhi;
    bk->slot[idx].best_sq = (int8_t)bsq; bk->slot[idx].emp = (uint8_t)emp;
}

static inline int eval1(uint64_t my, uint64_t opp, int sq) {
    ++g_solver_nodes;
    int n_my = popcnt64(my);
    uint64_t fl = flips_bb(my, opp, sq);
    if (fl) return 2 * (n_my + popcnt64(fl)) - 62;
    uint64_t fo = flips_bb(opp, my, sq);
    if (fo) return 2 * (n_my - popcnt64(fo)) - 64;
    return 2 * n_my - 63;
}

static int eval2(uint64_t my, uint64_t opp, int alpha, int beta, int e0, int e1) {
    ++g_solver_nodes;
    uint64_t f0 = flips_bb(my, opp, e0);
    if (f0) {
        int v0 = -eval1(opp & ~f0, my | (1ULL << e0) | f0, e1);
        if (v0 >= beta) return v0;
        uint64_t f1 = flips_bb(my, opp, e1);
        if (!f1) return v0;
        int v1 = -eval1(opp & ~f1, my | (1ULL << e1) | f1, e0);
        return (v1 > v0) ? v1 : v0;
    }
    uint64_t f1 = flips_bb(my, opp, e1);
    if (f1) return -eval1(opp & ~f1, my | (1ULL << e1) | f1, e0);
    uint64_t of0 = flips_bb(opp, my, e0);
    if (of0) {
        int v0 = -eval1(my & ~of0, opp | (1ULL << e0) | of0, e1);
        if (v0 >= -alpha) return -v0;
        uint64_t of1 = flips_bb(opp, my, e1);
        if (!of1) return -v0;
        int v1 = -eval1(my & ~of1, opp | (1ULL << e1) | of1, e0);
        return -((v1 > v0) ? v1 : v0);
    }
    uint64_t of1 = flips_bb(opp, my, e1);
    if (of1) return eval1(my & ~of1, opp | (1ULL << e1) | of1, e0);
    return popcnt64(my) - popcnt64(opp);
}

static int eval3(uint64_t my, uint64_t opp, int alpha, int beta, int e0, int e1, int e2, int prev_pass) {
    ++g_solver_nodes;
    int best = -65, played = 0;
    int es[3] = {e0, e1, e2}, r0[3] = {e1, e0, e0}, r1[3] = {e2, e2, e1};
    for (int k = 0; k < 3; ++k) {
        uint64_t fl = flips_bb(my, opp, es[k]);
        if (fl) {
            played = 1;
            int v = -eval2(opp & ~fl, my | (1ULL << es[k]) | fl, -beta, -alpha, r0[k], r1[k]);
            if (v > best) best = v;
            if (v > alpha) { alpha = v; if (alpha >= beta) return best; }
        }
    }
    if (played) return best;
    if (prev_pass) return popcnt64(my) - popcnt64(opp);
    return -eval3(opp, my, -beta, -alpha, e0, e1, e2, 1);
}

static int eval4(uint64_t my, uint64_t opp, int alpha, int beta, uint64_t emp_bb, int prev_pass) {
    ++g_solver_nodes;
    uint64_t rem = emp_bb;
    int e[4];
    e[0] = ctz64(rem); rem &= rem - 1;
    e[1] = ctz64(rem); rem &= rem - 1;
    e[2] = ctz64(rem); rem &= rem - 1;
    e[3] = ctz64(rem);
    uint64_t odd_m = odd_parity_mask(emp_bb);
    if (odd_m) {
        int pos = 0;
        for (int k = 0; k < 4; ++k) {
            if ((1ULL << e[k]) & odd_m) { int t = e[k]; e[k] = e[pos]; e[pos] = t; ++pos; }
        }
    }
    static const int kRem[4][3] = {{1,2,3},{0,2,3},{0,1,3},{0,1,2}};
    int best = -65, played = 0;
    for (int k = 0; k < 4; ++k) {
        uint64_t fl = flips_bb(my, opp, e[k]);
        if (fl) {
            played = 1;
            int v = -eval3(opp & ~fl, my | (1ULL << e[k]) | fl, -beta, -alpha,
                           e[kRem[k][0]], e[kRem[k][1]], e[kRem[k][2]], 0);
            if (v > best) best = v;
            if (v > alpha) { alpha = v; if (alpha >= beta) return best; }
        }
    }
    if (played) return best;
    if (prev_pass) return popcnt64(my) - popcnt64(opp);
    return -eval4(opp, my, -beta, -alpha, emp_bb, 1);
}

static int negamax_exact(uint64_t my, uint64_t opp, int alpha, int beta, int emp, int prev_pass) {
    if (g_solver_node_limit && g_solver_nodes >= g_solver_node_limit) { g_solver_aborted = 1; return 0; }
    if (emp == 0) { ++g_solver_nodes; return popcnt64(my) - popcnt64(opp); }
    uint64_t emp_bb = ~(my | opp);
    if (emp == 1) return eval1(my, opp, ctz64(emp_bb));
    if (emp == 2) {
        int e0 = ctz64(emp_bb);
        int e1 = ctz64(emp_bb & (emp_bb - 1));
        return eval2(my, opp, alpha, beta, e0, e1);
    }
    if (emp == 3) {
        int e0 = ctz64(emp_bb); uint64_t r1 = emp_bb & (emp_bb - 1);
        int e1 = ctz64(r1);     int e2 = ctz64(r1 & (r1 - 1));
        return eval3(my, opp, alpha, beta, e0, e1, e2, prev_pass);
    }
    if (emp == 4) return eval4(my, opp, alpha, beta, emp_bb, prev_pass);

    ++g_solver_nodes;
    uint64_t leg = legal_moves_bb(my, opp);
    if (!leg) {
        if (prev_pass) return popcnt64(my) - popcnt64(opp);
        return -negamax_exact(opp, my, -beta, -alpha, emp, 1);
    }
    uint64_t occ = my | opp;
    if (emp >= 6) {
        if (2 * popcnt64(opp) > 64 - beta) {
            int ub = 64 - 2 * stable_count(opp, occ);
            if (ub <= alpha) return ub;
            if (ub < beta) beta = ub;
        }
        if (2 * popcnt64(my) > 64 + alpha) {
            int lb = 2 * stable_count(my, occ) - 64;
            if (lb >= beta) return lb;
            if (lb > alpha) alpha = lb;
        }
        if (alpha >= beta) return alpha;
    }

    int orig_a = alpha, orig_b = beta, tt_mv = -1;
    uint32_t h = 0;
    if (emp >= 7) {
        h = tt_hash(my, opp);
        int tlo, thi, tbsq;
        if (probe_tt(h, my, opp, &tlo, &thi, &tbsq)) {
            if (tlo >= beta) return tlo;
            if (thi <= alpha) return thi;
            if (tlo == thi) return tlo;
            if (tlo > alpha) alpha = tlo;
            if (thi < beta)  beta  = thi;
            tt_mv = tbsq;
        }
    }

    int best = -65, best_sq = -1, searched_first = 0;
    uint64_t rem = leg;
    if (tt_mv >= 0 && (leg & (1ULL << tt_mv))) {
        uint64_t fl = flips_bb(my, opp, tt_mv);
        int val = -negamax_exact(opp & ~fl, my | (1ULL << tt_mv) | fl, -beta, -alpha, emp - 1, 0);
        if (g_solver_aborted) return 0;
        best = val; best_sq = tt_mv; searched_first = 1;
        if (val > alpha) alpha = val;
        if (alpha >= beta) {
            if (emp >= 7) store_tt(h, my, opp, best, 64, tt_mv, emp);
            return best;
        }
        rem ^= (1ULL << tt_mv);
        if (!rem) {
            if (emp >= 7) store_tt(h, my, opp, best > orig_a ? best : -64, best < orig_b ? best : 64, best_sq, emp);
            return best;
        }
    }

    int mvs[36], scs[36], nm = 0;
    uint64_t ch_my[36], ch_opp[36];
    uint64_t odd_m = (emp <= 14) ? odd_parity_mask(emp_bb) : 0ULL;
    while (rem) {
        int sq = ctz64(rem); rem &= rem - 1;
        uint64_t fl = flips_bb(my, opp, sq);
        uint64_t n_my = my | (1ULL << sq) | fl, n_opp = opp & ~fl;
        if (emp >= 8) {
            int clo, chi, cbsq;
            if (probe_tt(tt_hash(n_opp, n_my), n_opp, n_my, &clo, &chi, &cbsq)) {
                if (-chi >= beta) { store_tt(h, my, opp, -chi, 64, sq, emp); return -chi; }
                if (-clo <= alpha) { if (-clo > best) { best = -clo; best_sq = sq; } continue; }
                int sc = 6000 - 40 * chi - 20 * clo;
                mvs[nm] = sq; scs[nm] = sc; ch_my[nm] = n_my; ch_opp[nm] = n_opp; ++nm;
                continue;
            }
        }
        int sc = static_sq_bonus(sq, occ) / 2;
        if ((1ULL << sq) & odd_m) sc += 120;
        if (emp >= 7) {
            uint64_t ol = legal_moves_bb(n_opp, n_my);
            if (!ol) sc += 4000;
            else {
                sc -= 128 * popcnt64(ol) + 96 * popcnt64(ol & K_CORNERS);
                if (emp <= 14) sc -= 32 * popcnt64(ol & odd_m);
            }
        }
        mvs[nm] = sq; scs[nm] = sc; ch_my[nm] = n_my; ch_opp[nm] = n_opp; ++nm;
    }
    for (int i = 1; i < nm; ++i) {
        int mv = mvs[i], sc = scs[i]; uint64_t cm = ch_my[i], co = ch_opp[i];
        int j = i - 1;
        while (j >= 0 && scs[j] < sc) {
            mvs[j+1] = mvs[j]; scs[j+1] = scs[j]; ch_my[j+1] = ch_my[j]; ch_opp[j+1] = ch_opp[j]; --j;
        }
        mvs[j+1] = mv; scs[j+1] = sc; ch_my[j+1] = cm; ch_opp[j+1] = co;
    }
    for (int i = 0; i < nm; ++i) {
        int val;
        if (!searched_first && i == 0) {
            val = -negamax_exact(ch_opp[i], ch_my[i], -beta, -alpha, emp - 1, 0);
        } else {
            val = -negamax_exact(ch_opp[i], ch_my[i], -alpha - 1, -alpha, emp - 1, 0);
            if (!g_solver_aborted && val > alpha && val < beta)
                val = -negamax_exact(ch_opp[i], ch_my[i], -beta, -val, emp - 1, 0);
        }
        if (g_solver_aborted) return 0;
        if (val > best) { best = val; best_sq = mvs[i]; }
        if (val > alpha) alpha = val;
        if (alpha >= beta) break;
    }
    if (emp >= 7) store_tt(h, my, opp, best > orig_a ? best : -64, best < orig_b ? best : 64, best_sq, emp);
    return best;
}

static struct {
    int32_t best_move;
    int32_t score;      // exact disc diff (exact mode) or {-1, 0, +1} (wdl mode)
    int32_t solved;     // 1 = completed, 0 = aborted by node limit
    int32_t nodes_lo;
    int32_t nodes_hi;
} g_solver_res;

WASM_EXPORT void wasm_solver_clear_tt(void) {
    zero_bytes(g_tt, sizeof(g_tt));
}

// wdl_only=0 -> exact disc diff; wdl_only=1 -> fast WDL (-1, +1) solve
// Uses g_batch_logits[0..63] for neural policy move ordering if use_policy_order != 0!
WASM_EXPORT uintptr_t wasm_solve_endgame(uint32_t my_lo, uint32_t my_hi, uint32_t opp_lo, uint32_t opp_hi,
                                         int wdl_only, int use_policy_order, uint32_t max_nodes) {
    uint64_t my  = ((uint64_t)my_hi << 32)  | (uint64_t)my_lo;
    uint64_t opp = ((uint64_t)opp_hi << 32) | (uint64_t)opp_lo;
    uint64_t leg = legal_moves_bb(my, opp);
    int emp = popcnt64(~(my | opp));
    g_solver_nodes = 0;
    g_solver_node_limit = (uint64_t)max_nodes;
    g_solver_aborted = 0;
    if (!leg) {
        uint64_t opp_leg = legal_moves_bb(opp, my);
        if (!opp_leg) {
            int diff = popcnt64(my) - popcnt64(opp);
            if (diff > 0) diff += emp; else if (diff < 0) diff -= emp;
            int sc = wdl_only ? (diff > 0 ? 1 : (diff < 0 ? -1 : 0)) : diff;
            g_solver_res.best_move = -2; g_solver_res.score = sc; g_solver_res.solved = 0;
            g_solver_res.nodes_lo = 0; g_solver_res.nodes_hi = 0;
            return (uintptr_t)&g_solver_res;
        }
        int alpha = wdl_only ? -1 : -65;
        int beta  = wdl_only ?  1 :  65;
        int v = -negamax_exact(opp, my, -beta, -alpha, emp, 1);
        if (wdl_only && !g_solver_aborted) v = (v > 0) ? 1 : ((v == 0) ? 0 : -1);
        g_solver_res.best_move = -1; g_solver_res.score = v; g_solver_res.solved = g_solver_aborted ? 0 : 1;
        g_solver_res.nodes_lo = (int32_t)(g_solver_nodes & 0xFFFFFFFFULL);
        g_solver_res.nodes_hi = (int32_t)(g_solver_nodes >> 32);
        return (uintptr_t)&g_solver_res;
    }
    int mvs[36], nm = 0; float scs[36];
    uint64_t ch_my[36], ch_opp[36];
    uint64_t rem = leg;
    while (rem) {
        int sq = ctz64(rem); rem &= rem - 1;
        uint64_t fl = flips_bb(my, opp, sq);
        uint64_t n_my = my | (1ULL << sq) | fl, n_opp = opp & ~fl;
        float sc = use_policy_order ? (500.0f * g_batch_logits[sq]) : (float)static_sq_bonus(sq, my | opp);
        mvs[nm] = sq; scs[nm] = sc; ch_my[nm] = n_my; ch_opp[nm] = n_opp; ++nm;
    }
    for (int i = 1; i < nm; ++i) {
        int mv = mvs[i]; float sc = scs[i]; uint64_t cm = ch_my[i], co = ch_opp[i];
        int j = i - 1;
        while (j >= 0 && scs[j] < sc) { mvs[j+1]=mvs[j]; scs[j+1]=scs[j]; ch_my[j+1]=ch_my[j]; ch_opp[j+1]=ch_opp[j]; --j; }
        mvs[j+1] = mv; scs[j+1] = sc; ch_my[j+1] = cm; ch_opp[j+1] = co;
    }

    int alpha = wdl_only ? -1 : -65;
    int beta  = wdl_only ?  1 :  65;
    int best_val = -65, best_sq = mvs[0];
    for (int i = 0; i < nm; ++i) {
        int v;
        if (i == 0) {
            v = -negamax_exact(ch_opp[i], ch_my[i], -beta, -alpha, emp - 1, 0);
        } else {
            v = -negamax_exact(ch_opp[i], ch_my[i], -alpha - 1, -alpha, emp - 1, 0);
            if (!g_solver_aborted && v > alpha && v < beta)
                v = -negamax_exact(ch_opp[i], ch_my[i], -beta, -v, emp - 1, 0);
        }
        if (g_solver_aborted) break;
        if (v > best_val) { best_val = v; best_sq = mvs[i]; }
        if (v > alpha) { alpha = v; if (alpha >= beta) break; }
    }
    if (wdl_only && !g_solver_aborted) {
        best_val = (best_val > 0) ? 1 : ((best_val == 0) ? 0 : -1);
    }
    g_solver_res.best_move = best_sq;
    g_solver_res.score = best_val;
    g_solver_res.solved = g_solver_aborted ? 0 : 1;
    g_solver_res.nodes_lo = (int32_t)(g_solver_nodes & 0xFFFFFFFFULL);
    g_solver_res.nodes_hi = (int32_t)(g_solver_nodes >> 32);
    return (uintptr_t)&g_solver_res;
}

// Bitboard & canonical 64-bit state-hash exports for JS board logic & multiplayer sync
static uint32_t g_bb_out[2];
static uint32_t g_hash_out[2];

static inline uint64_t oth_mix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31);
}

WASM_EXPORT uintptr_t wasm_othello_hash(uint32_t b_lo, uint32_t b_hi, uint32_t w_lo, uint32_t w_hi, uint32_t turn, uint32_t ply) {
    uint64_t b = ((uint64_t)b_hi << 32) | (uint64_t)b_lo;
    uint64_t w = ((uint64_t)w_hi << 32) | (uint64_t)w_lo;
    uint64_t h = oth_mix64(b ^ 0xA17C9B5E3F12D409ULL);
    h ^= oth_mix64(w + 0x517CC1B727220A95ULL);
    h = oth_mix64(h ^ ((uint64_t)turn & 0xFFULL) ^ (((uint64_t)ply & 0xFFFFULL) << 16));
    g_hash_out[0] = (uint32_t)(h & 0xFFFFFFFFULL);
    g_hash_out[1] = (uint32_t)(h >> 32);
    return (uintptr_t)g_hash_out;
}

WASM_EXPORT uintptr_t wasm_legal_moves(uint32_t my_lo, uint32_t my_hi, uint32_t opp_lo, uint32_t opp_hi) {
    uint64_t l = legal_moves_bb(((uint64_t)my_hi<<32)|my_lo, ((uint64_t)opp_hi<<32)|opp_lo);
    g_bb_out[0] = (uint32_t)(l & 0xFFFFFFFFULL);
    g_bb_out[1] = (uint32_t)(l >> 32);
    return (uintptr_t)g_bb_out;
}
WASM_EXPORT uintptr_t wasm_flips(uint32_t my_lo, uint32_t my_hi, uint32_t opp_lo, uint32_t opp_hi, int sq) {
    uint64_t f = flips_bb(((uint64_t)my_hi<<32)|my_lo, ((uint64_t)opp_hi<<32)|opp_lo, sq);
    g_bb_out[0] = (uint32_t)(f & 0xFFFFFFFFULL);
    g_bb_out[1] = (uint32_t)(f >> 32);
    return (uintptr_t)g_bb_out;
}

#ifdef TEST_NATIVE
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

int main(int argc, char** argv) {
    FILE* f = fopen(argv[1], "rb");
    if (!f) { printf("Cannot open ckpt\n"); return 1; }
    uint32_t hdr[4];
    fread(hdr, 4, 4, f);
    fread(wasm_get_params_ptr(), 4, TOTAL_PARAMS, f);
    fclose(f);
    int r = wasm_init();
    printf("wasm_init() -> %d\n", r);
    if (r != TOTAL_PARAMS) return 1;

    // Test on Board 0 (Initial)
    uint64_t init_my = (1ULL << 28) | (1ULL << 35);
    uint64_t init_opp = (1ULL << 27) | (1ULL << 36);
    wasm_set_batch_board(0, (uint32_t)init_my, (uint32_t)(init_my>>32), (uint32_t)init_opp, (uint32_t)(init_opp>>32));
    wasm_prepare_batch(1);
    wasm_eval_batch_cpu(1);
    printf("Board 0: val=%+.6f mar=%+.6f lg[64]=%+.5f lg[19]=%+.5f lg[26]=%+.5f\n",
           g_batch_val[0], g_batch_mar[0], g_batch_logits[64], g_batch_logits[19], g_batch_logits[26]);

    // Test MCTS 200 sims on initial board
    wasm_mcts_clear_cache();
    wasm_mcts_reset_root((uint32_t)init_my, (uint32_t)(init_my>>32), (uint32_t)init_opp, (uint32_t)(init_opp>>32), 0);
    while (1) {
        int bn = wasm_mcts_select_batch(16, 200, 1.25f, 1.0f, 0.15f, 1.0f);
        if (bn <= 0) break;
        wasm_eval_batch_cpu(bn);
        wasm_mcts_expand_backprop(bn, 1.0f);
    }
    wasm_mcts_get_result(0);
    printf("MCTS 200s: best=%d q=%+.4f sims=%d evals=%d hits=%d nodes=%d\n",
           g_mcts_res.best_move, g_mcts_res.root_q, g_mcts_res.total_sims, g_mcts_res.neural_evals, g_mcts_res.cache_hits, g_mcts_res.nodes);

    // Test exact endgame solver on a 13-empty board from probe (Board 5!)
    uint64_t b5_my  = ((uint64_t)strtoull(argv[3], NULL, 10) << 32) | (uint64_t)strtoull(argv[2], NULL, 10);
    uint64_t b5_opp = ((uint64_t)strtoull(argv[5], NULL, 10) << 32) | (uint64_t)strtoull(argv[4], NULL, 10);
    wasm_set_batch_board(0, (uint32_t)b5_my, (uint32_t)(b5_my>>32), (uint32_t)b5_opp, (uint32_t)(b5_opp>>32));
    wasm_prepare_batch(1);
    wasm_eval_batch_cpu(1);
    printf("Board 5: val=%+.6f mar=%+.6f lg[64]=%+.5f\n", g_batch_val[0], g_batch_mar[0], g_batch_logits[64]);
    wasm_solver_clear_tt();
    wasm_solve_endgame((uint32_t)b5_my, (uint32_t)(b5_my>>32), (uint32_t)b5_opp, (uint32_t)(b5_opp>>32), 0, 1, 20000000);
    printf("Board 5 Exact Solver (emp=13): best=%d score=%+d solved=%d nodes=%llu\n",
           g_solver_res.best_move, g_solver_res.score, g_solver_res.solved,
           ((unsigned long long)(uint32_t)g_solver_res.nodes_hi << 32) | (uint32_t)g_solver_res.nodes_lo);
    return 0;
}
#endif
