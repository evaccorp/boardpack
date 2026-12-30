// =============================================================================
// BoardPack :: HexODE S7 (124.40 KiB) Freestanding Zero-Import WASM Engine
//   - Exact Hex 11x11 rules + Swap/Pie rule + Winning Chain extraction
//   - Authentic MoHex-grade 184-Template Bit128 H-Search + Inferior-Cell Pruning
//     + MoveCache Negamax df-pn Exact Endgame Solver (zero OS/heap imports!)
//   - 3-Wave Async PUCT MCTS with 1,024-Slot ExactXAXB GPU Warm-State Ring
//     + Root Must-Play & Inferior-Cell Pruning
//   - Exact Pure-WASM FP32 CPU S7 Reference Evaluator (fallback + Parity Check)
// =============================================================================
#include <cstddef>
#include <cstdint>

// ---- Freestanding libc memory primitives (zero external WASM imports!) ----
#ifdef __wasm__
extern "C" {
void* memcpy(void* dst, const void* src, size_t n) {
  auto* d = static_cast<uint8_t*>(dst);
  const auto* s = static_cast<const uint8_t*>(src);
  for (size_t i = 0; i < n; ++i) d[i] = s[i];
  return dst;
}
void* memmove(void* dst, const void* src, size_t n) {
  auto* d = static_cast<uint8_t*>(dst);
  const auto* s = static_cast<const uint8_t*>(src);
  if (d < s) {
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
  } else if (d > s) {
    for (size_t i = n; i > 0; --i) d[i - 1] = s[i - 1];
  }
  return dst;
}
void* memset(void* dst, int v, size_t n) {
  auto* d = static_cast<uint8_t*>(dst);
  const uint8_t b = static_cast<uint8_t>(v);
  for (size_t i = 0; i < n; ++i) d[i] = b;
  return dst;
}
int memcmp(const void* a, const void* b, size_t n) {
  const auto* pa = static_cast<const uint8_t*>(a);
  const auto* pb = static_cast<const uint8_t*>(b);
  for (size_t i = 0; i < n; ++i) {
    if (pa[i] != pb[i]) return int(pa[i]) - int(pb[i]);
  }
  return 0;
}
}
#else
#include <cstring>
#endif

#include "solvers/hex_core.h"
#include "solvers/hex_zobrist.h"
#include "solvers/hex_vc.h"
#include "solvers/hex_hsearch.h"
#include "solvers/hex_dfpn_wasm.h"

#define BP_EXPORT extern "C" __attribute__((visibility("default")))

#ifndef MAX_BATCH
#define MAX_BATCH 64
#endif
#ifndef HEXODE_WARM_SLOTS
#define HEXODE_WARM_SLOTS 1024
#endif

static constexpr int kS = 11;
static constexpr int kN = 121;
static constexpr int kMaxLegal = 123;
static constexpr int kWaveSlots = 3;
static constexpr int kMaxB = MAX_BATCH;

// ---- Freestanding IEEE FP32/FP64 Math (zero libm imports!) ----
namespace hmath {

static inline float SqrtF(float x) {
  if (x <= 0.0f) return 0.0f;
  return __builtin_sqrtf(x);
}
static inline double SqrtD(double x) {
  if (x <= 0.0) return 0.0;
  return __builtin_sqrt(x);
}
static inline float ExpF(float x) {
  if (x < -88.0f) return 0.0f;
  if (x > 88.0f) return 1.65163625e38f;
  // Range reduction x = k*ln2 + r, |r| <= ln2/2
  const float kLog2E = 1.4426950408889634f;
  const float kLn2Hi = 0.693145751953125f;
  const float kLn2Lo = 1.4286067653301870e-6f;
  float kf = x * kLog2E;
  int ki = int(kf >= 0.0f ? (kf + 0.5f) : (kf - 0.5f));
  float r = (x - float(ki) * kLn2Hi) - float(ki) * kLn2Lo;
  float p = 1.0f + r * (1.0f + r * (0.5f + r * (0.16666667f + r * (0.041666668f + r * (0.008333334f + r * 0.001388889f)))));
  uint32_t bits = uint32_t(ki + 127) << 23;
  float scale;
  memcpy(&scale, &bits, 4);
  return p * scale;
}
static inline double ExpD(double x) {
  if (x < -700.0) return 0.0;
  if (x > 700.0) return 1e304;
  const double kLog2E = 1.44269504088896340736;
  const double kLn2 = 0.69314718055994530942;
  double kf = x * kLog2E;
  int64_t ki = int64_t(kf >= 0.0 ? (kf + 0.5) : (kf - 0.5));
  double r = x - double(ki) * kLn2;
  double t = 1.0, s = 1.0;
  for (int n = 1; n <= 12; ++n) { t *= r / double(n); s += t; }
  uint64_t bits = uint64_t(ki + 1023) << 52;
  double scale;
  memcpy(&scale, &bits, 8);
  return s * scale;
}
static inline double LogD(double x) {
  if (x <= 0.0) return -1e30;
  uint64_t bits;
  memcpy(&bits, &x, 8);
  int exp2 = int((bits >> 52) & 0x7FFu) - 1023;
  bits = (bits & 0x000FFFFFFFFFFFFFULL) | (1023ULL << 52);
  double m;
  memcpy(&m, &bits, 8);
  if (m > 1.4142135623730951) { m *= 0.5; ++exp2; }
  double y = (m - 1.0) / (m + 1.0);
  double y2 = y * y;
  double s = 0.0, p = y;
  for (int k = 1; k <= 15; k += 2) { s += p / double(k); p *= y2; }
  return 2.0 * s + double(exp2) * 0.69314718055994530942;
}
static inline float TanhF(float x) {
  if (x > 9.0f) return 1.0f;
  if (x < -9.0f) return -1.0f;
  float e = ExpF(2.0f * x);
  return (e - 1.0f) / (e + 1.0f);
}
static inline double TanhD(double x) {
  if (x > 18.0) return 1.0;
  if (x < -18.0) return -1.0;
  double e = ExpD(2.0 * x);
  return (e - 1.0) / (e + 1.0);
}
static inline double SigmoidD(double x) { return 1.0 / (1.0 + ExpD(-x)); }
static inline double SoftplusD(double x) { return (x > 20.0) ? x : LogD(1.0 + ExpD(x)); }
static inline double SinCosApprox(double x, bool is_cos) {
  const double kTwoPi = 6.28318530717958647692;
  const double kPi = 3.14159265358979323846;
  if (is_cos) x += 0.5 * kPi;
  int64_t k = int64_t(x / kTwoPi);
  x -= double(k) * kTwoPi;
  if (x > kPi) x -= kTwoPi;
  if (x < -kPi) x += kTwoPi;
  double sgn = 1.0;
  if (x > 0.5 * kPi) { x = kPi - x; }
  else if (x < -0.5 * kPi) { x = -kPi - x; }
  double x2 = x * x;
  double term = x, sum = x;
  for (int n = 1; n <= 9; ++n) {
    term *= -x2 / double((2 * n) * (2 * n + 1));
    sum += term;
  }
  return sgn * sum;
}
static inline float Fp16ToF32(uint16_t h) {
  const uint32_t sign = uint32_t(h & 0x8000u) << 16;
  const uint32_t exp = (h >> 10) & 0x1Fu;
  const uint32_t mant = h & 0x3FFu;
  if (exp == 0) {
    if (mant == 0) { float z; memcpy(&z, &sign, 4); return z; }
    float v = float(mant) * (1.0f / 16777216.0f);
    return sign ? -v : v;
  }
  uint32_t f = (exp == 31) ? (sign | 0x7F800000u | (mant << 13))
                           : (sign | ((exp + 127u - 15u) << 23) | (mant << 13));
  float out;
  memcpy(&out, &f, 4);
  return out;
}

}  // namespace hmath

// =============================================================================
// 1. Exact Pure-WASM HexODE S7 CPU Reference Evaluator (Fallback + Parity Check)
// =============================================================================
namespace s7cpu {

static constexpr int kHs = 12, kP = 6, kD = 36, kM = 48;
static constexpr int kDeh = 40, kDoh = 16, kDe = 80, kDo = 32, kDtot = 112;
static constexpr int kMe = 160, kMo = 48, kMoo = 32, kSeR = 32, kSePmR = 16;
static constexpr int kCpp = 152, kZ = 195, kHp = 2, kDh = 4, kDve = 16, kPr = 32;
static constexpr int kFpp = 39, kFpm = 38, kFmp = 37, kFmm = 37;
static constexpr int kInPwE = 72, kInPwO = 96;
static constexpr float kInvS2 = 0.70710678118654752440f;
static constexpr int kDr[6] = {0, 1, 1, 1, 2, 1};
static constexpr int kDc[6] = {1, 0, -1, 1, -1, -2};
static constexpr float kNf4[16] = {
    -1.0f, -0.6961928009986877f, -0.5250730514526367f, -0.39491748809814453f,
    -0.28444138169288635f, -0.18477343022823334f, -0.09105003625154495f, 0.0f,
    0.07958029955625534f, 0.16093020141124725f, 0.24611230194568634f, 0.33791524171829224f,
    0.44070982933044434f, 0.5626170039176941f, 0.7229568362236023f, 1.0f};

struct Stage2 {
  float cat_alpha[kDtot], cat_g1[kDtot];
  float dw[kDtot][5], dr_mp[kDtot][3], dr_mm[kDtot][3];
  float pw_pp[kDeh * kInPwE], pw_pm[kDeh * kInPwE];
  float pw_mp[kDoh * kInPwO], pw_mm[kDoh * kInPwO];
  float ls1[kDtot];
  float cat_g3[kDe];
  float att_Wq[kHp * kDh * kDe], att_Wk[kHp * kDh * kDe], att_Wve[kHp * kDve * kDe];
  float att_Woe_pp[kDeh * kHp * kDve], att_Woe_pm[kDeh * kHp * kDve];
  float yk_bias[2][kHp][kN * kN];
  float ls3[kDe];
  float cat_g2[kDtot];
  float se_W1pp[kSeR * kCpp], se_W2pp[kCpp * kSeR], se_bpp[kCpp];
  float se_W1pm[kSePmR * kDeh], se_W2pm[kDeh * kSePmR];
  float cb_Wge[kMe * kDe], cb_Wue[kMe * kDe], cb_ce[kMe * 2];
  float cb_Wde_pp[kDeh * kMe], cb_Wde_pm[kDeh * kMe];
  float cb_Wgo[kMo * kDe], cb_Wuo[kMo * kDo], cb_co[kMo * 2];
  float cb_Wdo_mp[kDoh * kMo], cb_Wdo_mm[kDoh * kMo];
  float oo_W1[kMoo * kDo], oo_W2[kMoo * kDo], oo_Wpp[kDeh * kMoo], oo_Wpm[kDeh * kMoo];
  float ls2[kDtot];
  float cb_kap_e[kMe], cb_kap_o[kMo];
};

struct Model {
  int K_pde, Kw_pde, K_2a, K_2b, Kw_2a, Kw_2b;
  float dt, huber_a;
  float W[6][kD * kD];
  float Ast[3][kD * kD];
  float bsp[4][kD];
  float Bb[kN][kD];
  int8_t nb[12][kN];
  float hvec[kD], om[kHs], gam[kHs];
  float on_Wpp[kM * kP], on_Wpm[kM * kP], on_Wmp[kM * 2 * kP], on_Wmm[kM * 2 * kP];
  float on_bocc[kM], on_bemp[kM], on_bsgn[kM], on_al[kM];
  float st_Wpp[kDeh * kFpp], st_bpp[kDeh], st_Wpm[kDeh * kFpm], st_Wmp[kDoh * kFmp], st_Wmm[kDoh * kFmm];
  Stage2 stg[2];
  float gf[kDtot], h_wv[2 * kDe], h_bv, h_wm[2 * kDe], h_bm;
  float p_w[kDe], p_U[kPr * kDe], p_V[kPr * kZ], p_b;
  bool loaded;
};

static uint8_t g_wire_buf[262144];
static Model g_mdl;

// Scratch buffers for CPU eval (1 board at a time)
static float g_S[kN][kD], g_Bf[kN][kD];
static float g_U[kN][kDtot], g_XA[kN][kDtot], g_XB[kN][kDtot];
static float g_x0[kN][kDtot], g_nx[kN][kDtot], g_x1[kN][kDtot], g_x2[kN][kDtot];
static float g_cv[kN][kDtot], g_gmp[kN][kDtot], g_gmm[kN][kDtot];
static float g_qa[kHp][kN][kDh], g_qb[kHp][kN][kDh], g_ka[kHp][kN][kDh], g_kb[kHp][kN][kDh];
static float g_va[kHp][kN][kDve], g_vb[kHp][kN][kDve];
static float g_osum[kN][kHp * kDve], g_odif[kN][kHp * kDve];

static void QtMQ(const double Q[kD * kD], const double M[kD * kD], double Out[kD * kD]) {
  static double T[kD * kD];
  for (int i = 0; i < kD * kD; ++i) { T[i] = 0.0; Out[i] = 0.0; }
  for (int i = 0; i < kD; ++i)
    for (int k = 0; k < kD; ++k) {
      double m = M[i * kD + k];
      if (m == 0.0) continue;
      for (int j = 0; j < kD; ++j) T[i * kD + j] += m * Q[k * kD + j];
    }
  for (int i = 0; i < kD; ++i)
    for (int k = 0; k < kD; ++k) {
      double q = Q[k * kD + i];
      if (q == 0.0) continue;
      for (int j = 0; j < kD; ++j) Out[i * kD + j] += q * T[k * kD + j];
    }
}

static void PsMat(const double Rs[kD * kD], const double X[kD * kD], double Out[kD * kD]) {
  static double T[kD * kD];
  for (int i = 0; i < kD * kD; ++i) { T[i] = 0.0; Out[i] = 0.0; }
  for (int i = 0; i < kD; ++i)
    for (int k = 0; k < kD; ++k) {
      double r = Rs[i * kD + k];
      if (r == 0.0) continue;
      for (int j = 0; j < kD; ++j) T[i * kD + j] += r * X[k * kD + j];
    }
  for (int i = 0; i < kD; ++i)
    for (int k = 0; k < kD; ++k) {
      double t = T[i * kD + k];
      if (t == 0.0) continue;
      for (int j = 0; j < kD; ++j) Out[i * kD + j] += t * Rs[k * kD + j];
    }
}

static void UnpackSym(const float* v, int n, int r0, int c0, double M[kD * kD]) {
  int idx = 0;
  for (int r = 0; r < n; ++r)
    for (int c = r; c < n; ++c) {
      double val = double(v[idx++]);
      M[(r0 + r) * kD + (c0 + c)] = val;
      M[(r0 + c) * kD + (c0 + r)] = val;
    }
}

static int LoadPdec4(const uint8_t* raw, int len) {
  if (len < 256 || memcmp(raw, "PDEC1\0\0\0", 8) != 0) return -1;
  size_t off = 8;
  auto rd = [&](void* dst, size_t n) -> bool {
    if (off + n > size_t(len)) return false;
    memcpy(dst, raw + off, n);
    off += n;
    return true;
  };
  uint32_t ver = 0, ncfg = 0;
  if (!rd(&ver, 4) || !rd(&ncfg, 4) || ver != 4 || ncfg < 55) return -2;
  int32_t iv[64] = {};
  float fc[8] = {};
  if (ncfg > 64 || !rd(iv, ncfg * 4) || !rd(fc, 32)) return -3;

  g_mdl.K_pde = iv[1]; g_mdl.Kw_pde = iv[2];
  g_mdl.K_2a = iv[51]; g_mdl.K_2b = iv[52];
  g_mdl.Kw_2a = iv[53]; g_mdl.Kw_2b = iv[54];
  const int nf4_g = (iv[48] > 0) ? iv[48] : 32;
  g_mdl.dt = fc[0];
  const double eta_min = fc[1], eta_max = fc[2], ls2_cap = fc[3];
  g_mdl.huber_a = fc[4];

  int n_params = 0;
  auto rd_t = [&](float* dst, size_t expect) -> bool {
    uint32_t kind = 0, rows = 0, cols = 0;
    if (!rd(&kind, 4) || !rd(&rows, 4) || !rd(&cols, 4)) return false;
    size_t n = size_t(rows) * cols;
    if (n != expect) return false;
    if (kind == 0) {
      if (!rd(dst, n * 4)) return false;
    } else if (kind == 2) {
      for (size_t i = 0; i < n; ++i) {
        uint16_t h = 0;
        if (!rd(&h, 2)) return false;
        dst[i] = hmath::Fp16ToF32(h);
      }
    } else if (kind == 1) {
      if (off + size_t(rows) * 2 + n > size_t(len)) return false;
      const uint8_t* sh_p = raw + off;
      off += size_t(rows) * 2;
      const int8_t* q_p = reinterpret_cast<const int8_t*>(raw + off);
      off += n;
      for (uint32_t r = 0; r < rows; ++r) {
        uint16_t h; memcpy(&h, sh_p + r * 2, 2);
        float s = hmath::Fp16ToF32(h);
        for (uint32_t c = 0; c < cols; ++c) dst[size_t(r) * cols + c] = float(q_p[size_t(r) * cols + c]) * s;
      }
    } else if (kind == 3) {
      size_t ng = n / size_t(nf4_g), nb = n / 2;
      if (off + ng * 2 + nb > size_t(len)) return false;
      const uint8_t* sh_p = raw + off; off += ng * 2;
      const uint8_t* pk_p = raw + off; off += nb;
      for (size_t g = 0; g < ng; ++g) {
        uint16_t h; memcpy(&h, sh_p + g * 2, 2);
        float s = hmath::Fp16ToF32(h);
        size_t base = g * size_t(nf4_g);
        for (size_t k = 0; k < size_t(nf4_g); ++k) {
          size_t idx = base + k;
          uint8_t b = pk_p[idx >> 1];
          uint8_t nib = (idx & 1u) ? (b >> 4) : (b & 0x0Fu);
          dst[idx] = kNf4[nib] * s;
        }
      }
    } else {
      return false;
    }
    n_params += int(n);
    return true;
  };

  static double Qir[kD * kD], Rs[kD * kD], sg[kD];
  for (int i = 0; i < kD * kD; ++i) { Qir[i] = 0.0; Rs[i] = 0.0; }
  for (int a = 0; a < kHs; ++a) { sg[3*a] = -1.0; sg[3*a+1] = -1.0; sg[3*a+2] = 1.0; }
  const double is2 = 0.70710678118654752440;
  int qr = 0;
  for (int k = 0; k < kP; ++k) {
    int a = 2*k, b = 2*k+1;
    Rs[(3*a+0)*kD+3*b+1]=1; Rs[(3*a+1)*kD+3*b+0]=1; Rs[(3*a+2)*kD+3*b+2]=-1;
    Rs[(3*b+0)*kD+3*a+1]=1; Rs[(3*b+1)*kD+3*a+0]=1; Rs[(3*b+2)*kD+3*a+2]=-1;
    Qir[qr*kD+3*a+2]=is2; Qir[qr*kD+3*b+2]=-is2; ++qr;
  }
  for (int k = 0; k < kP; ++k) { int a=2*k, b=2*k+1; Qir[qr*kD+3*a+2]=is2; Qir[qr*kD+3*b+2]=is2; ++qr; }
  for (int k = 0; k < kP; ++k) {
    int a=2*k, b=2*k+1;
    Qir[qr*kD+3*a+0]=is2; Qir[qr*kD+3*b+1]=is2; ++qr;
    Qir[qr*kD+3*a+1]=is2; Qir[qr*kD+3*b+0]=is2; ++qr;
  }
  for (int k = 0; k < kP; ++k) {
    int a=2*k, b=2*k+1;
    Qir[qr*kD+3*a+0]=is2; Qir[qr*kD+3*b+1]=-is2; ++qr;
    Qir[qr*kD+3*a+1]=is2; Qir[qr*kD+3*b+0]=-is2; ++qr;
  }

  auto symC2 = [&](const float* vEE, const float* vOO, double Out[kD * kD]) {
    static double M[kD * kD];
    for (int i = 0; i < kD * kD; ++i) M[i] = 0.0;
    UnpackSym(vEE, 2*kP, 0, 0, M);
    UnpackSym(vOO, 4*kP, 2*kP, 2*kP, M);
    QtMQ(Qir, M, Out);
  };
  auto symC2S = [&](const float* vpp, const float* vpm, const float* vmp, const float* vmm, double Out[kD * kD]) {
    static double M[kD * kD];
    for (int i = 0; i < kD * kD; ++i) M[i] = 0.0;
    UnpackSym(vpp, kP, 0, 0, M);
    UnpackSym(vpm, kP, kP, kP, M);
    UnpackSym(vmp, 2*kP, 2*kP, 2*kP, M);
    UnpackSym(vmm, 2*kP, 4*kP, 4*kP, M);
    QtMQ(Qir, M, Out);
  };
  auto asmDM = [&](const float* Kraw, bool s_odd, double Out[kD * kD]) {
    static double M[kD * kD];
    for (int i = 0; i < kD * kD; ++i) M[i] = 0.0;
    int w = 2 * kP;
    for (int r = 0; r < kP; ++r)
      for (int c = 0; c < w; ++c) {
        double v0 = Kraw[r * w + c], v1 = Kraw[(kP + r) * w + c];
        if (!s_odd) {
          M[r*kD+(2*kP+c)]=v0; M[(2*kP+c)*kD+r]=-v0;
          M[(kP+r)*kD+(4*kP+c)]=v1; M[(4*kP+c)*kD+(kP+r)]=-v1;
        } else {
          M[r*kD+(4*kP+c)]=v0; M[(4*kP+c)*kD+r]=-v0;
          M[(kP+r)*kD+(2*kP+c)]=v1; M[(2*kP+c)*kD+(kP+r)]=-v1;
        }
      }
    QtMQ(Qir, M, Out);
  };

  float t78[78], t300[300], t21a[21], t21b[21], t78a[78], t78b[78], tdm1[144], tdm2[144];
  static double SA[kD*kD], SB[kD*kD], SC[kD*kD], SD[kD*kD], AR1[kD*kD], BB2[kD*kD], tmpM[kD*kD];
  if (!rd_t(t78, 78) || !rd_t(t300, 300)) return -10;
  symC2(t78, t300, SA);
  if (!rd_t(t21a, 21) || !rd_t(t21b, 21) || !rd_t(t78a, 78) || !rd_t(t78b, 78)) return -11;
  symC2S(t21a, t21b, t78a, t78b, SB);
  if (!rd_t(t21a, 21) || !rd_t(t21b, 21) || !rd_t(t78a, 78) || !rd_t(t78b, 78)) return -12;
  symC2S(t21a, t21b, t78a, t78b, SC);
  if (!rd_t(t78, 78) || !rd_t(t300, 300)) return -13;
  symC2(t78, t300, SD);
  if (!rd_t(tdm1, 144) || !rd_t(tdm2, 144)) return -14;
  asmDM(tdm1, false, AR1);
  asmDM(tdm2, true, BB2);

  for (int i = 0; i < kD*kD; ++i) g_mdl.W[0][i] = float(SA[i] + AR1[i]);
  PsMat(Rs, SA, tmpM);
  for (int i = 0; i < kD*kD; ++i) g_mdl.W[1][i] = float(tmpM[i] + AR1[i]);
  for (int i = 0; i < kD*kD; ++i) { g_mdl.W[2][i] = float(SB[i]); g_mdl.W[3][i] = float(SC[i]); }
  for (int i = 0; i < kD*kD; ++i) g_mdl.W[4][i] = float(SD[i] + BB2[i]);
  PsMat(Rs, SD, tmpM);
  for (int i = 0; i < kD*kD; ++i) g_mdl.W[5][i] = float(tmpM[i] + BB2[i]);

  if (!rd_t(t78, 78) || !rd_t(t300, 300)) return -15;
  symC2(t78, t300, SA);
  PsMat(Rs, SA, SB);
  if (!rd_t(t21a, 21) || !rd_t(t21b, 21) || !rd_t(t78a, 78) || !rd_t(t78b, 78)) return -16;
  symC2S(t21a, t21b, t78a, t78b, SC);
  for (int i = 0; i < kD*kD; ++i) {
    g_mdl.Ast[0][i] = float(SA[i]);
    g_mdl.Ast[1][i] = float(SB[i]);
    g_mdl.Ast[2][i] = float(SC[i]);
  }

  float pde_hz[kP], pde_bT[kHs*3], pde_om[kP], pde_gam[kP];
  if (!rd_t(pde_hz, kP) || !rd_t(pde_bT, kHs*3) || !rd_t(pde_om, kP) || !rd_t(pde_gam, kP)) return -17;
  if (!rd_t(g_mdl.on_Wpp, kM*kP) || !rd_t(g_mdl.on_Wpm, kM*kP) ||
      !rd_t(g_mdl.on_Wmp, kM*2*kP) || !rd_t(g_mdl.on_Wmm, kM*2*kP) ||
      !rd_t(g_mdl.on_bocc, kM) || !rd_t(g_mdl.on_bemp, kM) ||
      !rd_t(g_mdl.on_bsgn, kM) || !rd_t(g_mdl.on_al, kM)) return -18;

  double Tv[kD] = {};
  for (int a = 0; a < kHs; ++a) {
    double x = pde_bT[3*a], y = pde_bT[3*a+1], z = pde_bT[3*a+2];
    double inv = 1.0 / hmath::SqrtD(x*x + y*y + z*z + 1e-12);
    Tv[3*a] = x*inv; Tv[3*a+1] = y*inv; Tv[3*a+2] = z*inv;
  }
  for (int i = 0; i < kD; ++i) {
    g_mdl.bsp[0][i] = float(Tv[i]);
    g_mdl.bsp[1][i] = float(sg[i] * Tv[i]);
    double li = 0.0;
    for (int j = 0; j < kD; ++j) li += Rs[i*kD+j] * Tv[j];
    g_mdl.bsp[2][i] = float(li);
    g_mdl.bsp[3][i] = float(sg[i] * li);
    g_mdl.hvec[i] = 0.0f;
  }
  for (int k = 0; k < kP; ++k) {
    g_mdl.hvec[3*(2*k)+2] = pde_hz[k];
    g_mdl.hvec[3*(2*k+1)+2] = pde_hz[k];
    g_mdl.om[2*k] = g_mdl.om[2*k+1] = pde_om[k];
    float g = float(hmath::SoftplusD(double(pde_gam[k])) + 1e-4);
    g_mdl.gam[2*k] = g_mdl.gam[2*k+1] = g;
  }

  // Neighbors & Bb
  for (int d = 0; d < 12; ++d) for (int i = 0; i < kN; ++i) g_mdl.nb[d][i] = -1;
  for (int p = 0; p < 6; ++p)
    for (int r = 0; r < kS; ++r)
      for (int c = 0; c < kS; ++c) {
        int i = r * kS + c;
        int r2 = r + kDr[p], c2 = c + kDc[p];
        if (r2 >= 0 && r2 < kS && c2 >= 0 && c2 < kS) g_mdl.nb[p][i] = int8_t(r2 * kS + c2);
        r2 = r - kDr[p]; c2 = c - kDc[p];
        if (r2 >= 0 && r2 < kS && c2 >= 0 && c2 < kS) g_mdl.nb[6 + p][i] = int8_t(r2 * kS + c2);
      }
  auto bkind = [](int r, int c) -> int {
    if (r >= 0 && r < kS && c >= 0 && c < kS) return -1;
    if (c >= 0 && c < kS && r < 0) return 0;
    if (c >= 0 && c < kS && r >= kS) return 1;
    if (r >= 0 && r < kS && c < 0) return 2;
    if (r >= 0 && r < kS && c >= kS) return 3;
    return -1;
  };
  memset(g_mdl.Bb, 0, sizeof(g_mdl.Bb));
  for (int r = 0; r < kS; ++r)
    for (int c = 0; c < kS; ++c) {
      int i = r * kS + c;
      for (int p = 0; p < 6; ++p) {
        int k1 = bkind(r + kDr[p], c + kDc[p]);
        if (k1 >= 0) for (int a = 0; a < kD; ++a) {
          float acc = 0.0f;
          for (int b = 0; b < kD; ++b) acc += g_mdl.W[p][a*kD+b] * g_mdl.bsp[k1][b];
          g_mdl.Bb[i][a] += acc;
        }
        int k2 = bkind(r - kDr[p], c - kDc[p]);
        if (k2 >= 0) for (int a = 0; a < kD; ++a) {
          float acc = 0.0f;
          for (int b = 0; b < kD; ++b) acc += g_mdl.W[p][b*kD+a] * g_mdl.bsp[k2][b];
          g_mdl.Bb[i][a] += acc;
        }
      }
    }

  // Stem
  if (!rd_t(g_mdl.st_Wpp, kDeh*kFpp) || !rd_t(g_mdl.st_bpp, kDeh) ||
      !rd_t(g_mdl.st_Wpm, kDeh*kFpm) || !rd_t(g_mdl.st_Wmp, kDoh*kFmp) ||
      !rd_t(g_mdl.st_Wmm, kDoh*kFmm)) return -19;

  // Dual-stage Catcher
  const double axes_deg[2] = {150.0, 60.0};
  const double kPi = 3.14159265358979323846;
  const double sq3_2 = 0.8660254037844386;
  for (int si = 0; si < 2; ++si) {
    Stage2& st = g_mdl.stg[si];
    float cat_eta[kDtot], cat_dtc[kDtot], pw_diag[kDtot], ls1_raw[kDtot], ls3_raw[kDe], ls2_raw[kDtot];
    float yk_b[kHp], yk_xi[kHp], ke_raw[kMe], ko_raw[kMo];
    double dt_c[kDtot];
    if (!rd_t(cat_eta, kDtot) || !rd_t(cat_dtc, kDtot)) return -20;
    for (int c = 0; c < kDtot; ++c) {
      st.cat_alpha[c] = float(eta_min + (eta_max - eta_min) * hmath::SigmoidD(cat_eta[c]));
      dt_c[c] = 1.25 * hmath::SigmoidD(cat_dtc[c]);
    }
    if (!rd_t(st.cat_g1, kDtot)) return -21;
    if (!rd_t(&st.dw[0][0], kDeh*5) || !rd_t(&st.dw[kDeh][0], kDeh*5) ||
        !rd_t(&st.dw[kDe][0], kDoh*5) || !rd_t(&st.dw[kDe+kDoh][0], kDoh*5)) return -22;
    if (!rd_t(&st.dr_mp[0][0], kDe*3) || !rd_t(&st.dr_mm[0][0], kDe*3) ||
        !rd_t(&st.dr_mp[kDe][0], kDo*3) || !rd_t(&st.dr_mm[kDe][0], kDo*3)) return -23;
    if (!rd_t(st.pw_pp, kDeh*kInPwE) || !rd_t(st.pw_pm, kDeh*kInPwE) ||
        !rd_t(st.pw_mp, kDoh*kInPwO) || !rd_t(st.pw_mm, kDoh*kInPwO) ||
        !rd_t(pw_diag, kDtot) || !rd_t(ls1_raw, kDtot)) return -24;
    for (int c = 0; c < kDeh; ++c) { st.pw_pp[c*kInPwE+c] += pw_diag[c]; st.pw_pm[c*kInPwE+c] += pw_diag[kDeh+c]; }
    for (int c = 0; c < kDoh; ++c) { st.pw_mp[c*kInPwO+c] += pw_diag[kDe+c]; st.pw_mm[c*kInPwO+c] += pw_diag[kDe+kDoh+c]; }
    for (int c = 0; c < kDtot; ++c) st.ls1[c] = float(dt_c[c] * hmath::TanhD(ls1_raw[c]));

    if (!rd_t(st.cat_g3, kDe) || !rd_t(st.att_Wq, kHp*kDh*kDe) || !rd_t(st.att_Wk, kHp*kDh*kDe) ||
        !rd_t(st.att_Wve, kHp*kDve*kDe) || !rd_t(st.att_Woe_pp, kDeh*kHp*kDve) ||
        !rd_t(st.att_Woe_pm, kDeh*kHp*kDve) || !rd_t(yk_b, kHp) || !rd_t(yk_xi, kHp) ||
        !rd_t(ls3_raw, kDe)) return -25;
    for (int c = 0; c < kDe; ++c) st.ls3[c] = float(dt_c[c] * hmath::TanhD(ls3_raw[c]));
    for (int h = 0; h < kHp; ++h) {
      double bh = yk_b[h], xih = hmath::SoftplusD(yk_xi[h]) + 0.25;
      double tha = axes_deg[h] * (kPi / 180.0), thb = (60.0 - axes_deg[h]) * (kPi / 180.0);
      double c2a = hmath::SinCosApprox(2*tha, true), s2a = hmath::SinCosApprox(2*tha, false);
      double c2b = hmath::SinCosApprox(2*thb, true), s2b = hmath::SinCosApprox(2*thb, false);
      for (int i = 0; i < kN; ++i) for (int j = 0; j < kN; ++j) {
        double dr = double(i / kS - j / kS), dc = double(i % kS - j % kS);
        double x = dc + 0.5 * dr, y = sq3_2 * dr;
        double rr = hmath::SqrtD(x*x + y*y);
        double r2 = (x*x + y*y > 1e-12) ? (x*x + y*y) : 1e-12;
        double c2 = (rr > 1e-9) ? (x*x - y*y) / r2 : 0.0;
        double s2 = (rr > 1e-9) ? (2.0 * x * y) / r2 : 0.0;
        double env = bh * hmath::ExpD(-rr / xih);
        st.yk_bias[0][h][i*kN+j] = float(env * (c2*c2a + s2*s2a));
        st.yk_bias[1][h][i*kN+j] = float(env * (c2*c2b + s2*s2b));
      }
    }

    if (!rd_t(st.cat_g2, kDtot) || !rd_t(st.se_W1pp, kSeR*kCpp) || !rd_t(st.se_W2pp, kCpp*kSeR) ||
        !rd_t(st.se_bpp, kCpp) || !rd_t(st.se_W1pm, kSePmR*kDeh) || !rd_t(st.se_W2pm, kDeh*kSePmR)) return -26;
    if (!rd_t(st.cb_Wge, kMe*kDe) || !rd_t(st.cb_Wue, kMe*kDe) || !rd_t(st.cb_ce, kMe*2) ||
        !rd_t(st.cb_Wde_pp, kDeh*kMe) || !rd_t(st.cb_Wde_pm, kDeh*kMe) ||
        !rd_t(st.cb_Wgo, kMo*kDe) || !rd_t(st.cb_Wuo, kMo*kDo) || !rd_t(st.cb_co, kMo*2) ||
        !rd_t(st.cb_Wdo_mp, kDoh*kMo) || !rd_t(st.cb_Wdo_mm, kDoh*kMo) ||
        !rd_t(st.oo_W1, kMoo*kDo) || !rd_t(st.oo_W2, kMoo*kDo) ||
        !rd_t(st.oo_Wpp, kDeh*kMoo) || !rd_t(st.oo_Wpm, kDeh*kMoo) ||
        !rd_t(ls2_raw, kDtot) || !rd_t(ke_raw, kMe) || !rd_t(ko_raw, kMo)) return -27;
    for (int c = 0; c < kDtot; ++c) st.ls2[c] = float(ls2_cap * hmath::TanhD((dt_c[c] * ls2_raw[c]) / ls2_cap));
    for (int i = 0; i < kMe; ++i) st.cb_kap_e[i] = float(hmath::SoftplusD(ke_raw[i]));
    for (int i = 0; i < kMo; ++i) st.cb_kap_o[i] = float(hmath::SoftplusD(ko_raw[i]));
  }

  if (!rd_t(g_mdl.gf, kDtot) || !rd_t(g_mdl.h_wv, 2*kDe) || !rd_t(&g_mdl.h_bv, 1) ||
      !rd_t(g_mdl.h_wm, 2*kDe) || !rd_t(&g_mdl.h_bm, 1) ||
      !rd_t(g_mdl.p_w, kDe) || !rd_t(g_mdl.p_U, kPr*kDe) || !rd_t(g_mdl.p_V, kPr*kZ) ||
      !rd_t(&g_mdl.p_b, 1)) return -28;

  g_mdl.loaded = true;
  return n_params;
}

static void PdeField(const uint8_t* ct) {
  for (int i = 0; i < kN; ++i) {
    float* bf = g_Bf[i];
    for (int a = 0; a < kD; ++a) bf[a] = g_mdl.Bb[i][a];
    for (int p = 0; p < 6; ++p) {
      int j1 = g_mdl.nb[p][i];
      if (j1 >= 0) {
        const float* sb = g_S[j1];
        for (int a = 0; a < kD; ++a) {
          float acc = 0.0f;
          const float* wr = &g_mdl.W[p][a * kD];
          for (int b = 0; b < kD; ++b) acc += wr[b] * sb[b];
          bf[a] += acc;
        }
      }
      int j2 = g_mdl.nb[6 + p][i];
      if (j2 >= 0) {
        const float* sb = g_S[j2];
        for (int a = 0; a < kD; ++a) {
          float acc = 0.0f;
          for (int b = 0; b < kD; ++b) acc += g_mdl.W[p][b * kD + a] * sb[b];
          bf[a] += acc;
        }
      }
    }
    int t = ct[i];
    const float* A = g_mdl.Ast[t];
    const float* sc = g_S[i];
    float hs = (t == 0) ? 1.0f : (t == 1 ? -1.0f : 0.0f);
    for (int a = 0; a < kD; ++a) {
      float acc = hs * g_mdl.hvec[a];
      const float* ar = &A[a * kD];
      for (int b = 0; b < kD; ++b) acc += ar[b] * sc[b];
      bf[a] += acc;
    }

    float qpp[kP], qpm[kP], qmp[2*kP], qmm[2*kP];
    for (int k = 0; k < kP; ++k) {
      const float* sa = &sc[3*(2*k)];
      const float* sb = &sc[3*(2*k+1)];
      qpp[k] = kInvS2 * (sa[2] - sb[2]);
      qpm[k] = kInvS2 * (sa[2] + sb[2]);
      qmp[2*k]   = kInvS2 * (sa[0] + sb[1]); qmp[2*k+1] = kInvS2 * (sa[1] + sb[0]);
      qmm[2*k]   = kInvS2 * (sa[0] - sb[1]); qmm[2*k+1] = kInvS2 * (sa[1] - sb[0]);
    }
    float bpp[kP] = {}, bpm[kP] = {}, bmp[2*kP] = {}, bmm[2*kP] = {};
    for (int r = 0; r < kM; ++r) {
      float x0 = (t == 2) ? g_mdl.on_bemp[r] : g_mdl.on_bocc[r];
      float x1 = hs * g_mdl.on_bsgn[r], x2 = 0.0f, x3 = 0.0f;
      for (int k = 0; k < kP; ++k) { x0 += g_mdl.on_Wpp[r*kP+k] * qpp[k]; x1 += g_mdl.on_Wpm[r*kP+k] * qpm[k]; }
      for (int k = 0; k < 2*kP; ++k) { x2 += g_mdl.on_Wmp[r*2*kP+k] * qmp[k]; x3 += g_mdl.on_Wmm[r*2*kP+k] * qmm[k]; }
      float al4 = 0.25f * g_mdl.on_al[r];
      float g0 = al4 * hmath::TanhF(x0 + x1 + x2 + x3);
      float g1 = al4 * hmath::TanhF(x0 + x1 - x2 - x3);
      float g2 = al4 * hmath::TanhF(x0 - x1 + x2 - x3);
      float g3 = al4 * hmath::TanhF(x0 - x1 - x2 + x3);
      float gp = (g0+g1)+(g2+g3), gm = (g0+g1)-(g2+g3), gmp = (g0-g1)+(g2-g3), gmm = (g0-g1)-(g2-g3);
      for (int k = 0; k < kP; ++k) { bpp[k] += gp * g_mdl.on_Wpp[r*kP+k]; bpm[k] += gm * g_mdl.on_Wpm[r*kP+k]; }
      for (int k = 0; k < 2*kP; ++k) { bmp[k] += gmp * g_mdl.on_Wmp[r*2*kP+k]; bmm[k] += gmm * g_mdl.on_Wmm[r*2*kP+k]; }
    }
    for (int k = 0; k < kP; ++k) {
      int a = 2*k, b = 2*k+1;
      bf[3*a+2] += kInvS2 * (bpm[k] + bpp[k]); bf[3*b+2] += kInvS2 * (bpm[k] - bpp[k]);
      bf[3*a+0] += kInvS2 * (bmp[2*k] + bmm[2*k]); bf[3*b+1] += kInvS2 * (bmp[2*k] - bmm[2*k]);
      bf[3*a+1] += kInvS2 * (bmp[2*k+1] + bmm[2*k+1]); bf[3*b+0] += kInvS2 * (bmp[2*k+1] - bmm[2*k+1]);
    }
  }
}

static void RmsNorm(const float in[kN][kDtot], const float* g, int m_out, float out[kN][kDtot]) {
  for (int i = 0; i < kN; ++i) {
    float s = 0.0f;
    for (int c = 0; c < kDtot; ++c) s += in[i][c] * in[i][c];
    float ir = 1.0f / hmath::SqrtF(s * (1.0f / float(kDtot)) + 1e-6f);
    for (int c = 0; c < m_out; ++c) out[i][c] = in[i][c] * ir * g[c];
  }
}

static void CatcherTick(int si, float X[kN][kDtot], const float Anc[kN][kDtot]) {
  const Stage2& st = g_mdl.stg[si];
  for (int i = 0; i < kN; ++i)
    for (int c = 0; c < kDtot; ++c)
      g_x0[i][c] = (1.0f - st.cat_alpha[c]) * X[i][c] + st.cat_alpha[c] * Anc[i][c];

  RmsNorm(g_x0, st.cat_g1, kDtot, g_nx);
  for (int i = 0; i < kN; ++i) {
    for (int c = 0; c < kDtot; ++c) {
      auto ld = [&](int d) -> float { int j = g_mdl.nb[d][i]; return (j >= 0) ? g_nx[j][c] : 0.0f; };
      float a0=ld(0), b0=ld(6), a1=ld(1), b1=ld(7), a2=ld(2), b2=ld(8);
      float a3=ld(3), b3=ld(9), a4=ld(4), b4=ld(10), a5=ld(5), b5=ld(11);
      float S0=a0+b0, S1=a1+b1, S2=a2+b2, S3=a3+b3, S4=a4+b4, S5=a5+b5;
      float D0=a0-b0, D1=a1-b1, D2=a2-b2, D3=a3-b3, D4=a4-b4, D5=a5-b5;
      g_cv[i][c] = st.dw[c][0]*g_nx[i][c] + st.dw[c][1]*(S0+S1) + st.dw[c][2]*S2 + st.dw[c][3]*S3 + st.dw[c][4]*(S4+S5);
      g_gmp[i][c] = st.dr_mp[c][0]*(D0+D1) + st.dr_mp[c][1]*D3 + st.dr_mp[c][2]*(D4-D5);
      g_gmm[i][c] = st.dr_mm[c][0]*(D0-D1) + st.dr_mm[c][1]*D2 + st.dr_mm[c][2]*(D4+D5);
    }
    float in_pp[kInPwE], in_pm[kInPwE], in_mp[kInPwO], in_mm[kInPwO];
    for (int c = 0; c < 40; ++c) { in_pp[c] = g_cv[i][c]; in_pm[c] = g_cv[i][40+c]; in_mp[16+c] = g_gmp[i][c]; in_mm[56+c] = g_gmm[i][c]; in_mm[16+c] = g_gmp[i][40+c]; in_mp[56+c] = g_gmm[i][40+c]; }
    for (int c = 0; c < 16; ++c) { in_mp[c] = g_cv[i][80+c]; in_mm[c] = g_cv[i][96+c]; in_pp[40+c] = g_gmp[i][80+c]; in_pm[56+c] = g_gmm[i][80+c]; in_pm[40+c] = g_gmp[i][96+c]; in_pp[56+c] = g_gmm[i][96+c]; }
    for (int o = 0; o < 40; ++o) {
      float sp = 0.0f, sm = 0.0f;
      for (int k = 0; k < kInPwE; ++k) { sp += st.pw_pp[o*kInPwE+k] * in_pp[k]; sm += st.pw_pm[o*kInPwE+k] * in_pm[k]; }
      g_x1[i][o] = g_x0[i][o] + sp * st.ls1[o];
      g_x1[i][40+o] = g_x0[i][40+o] + sm * st.ls1[40+o];
    }
    for (int o = 0; o < 16; ++o) {
      float sp = 0.0f, sm = 0.0f;
      for (int k = 0; k < kInPwO; ++k) { sp += st.pw_mp[o*kInPwO+k] * in_mp[k]; sm += st.pw_mm[o*kInPwO+k] * in_mm[k]; }
      g_x1[i][80+o] = g_x0[i][80+o] + sp * st.ls1[80+o];
      g_x1[i][96+o] = g_x0[i][96+o] + sm * st.ls1[96+o];
    }
  }

  // Attention
  RmsNorm(g_x1, st.cat_g3, kDe, g_nx);
  for (int i = 0; i < kN; ++i) {
    const float *xp = &g_nx[i][0], *xm = &g_nx[i][40];
    for (int h = 0; h < kHp; ++h) {
      for (int d = 0; d < kDh; ++d) {
        int r = h * kDh + d;
        float qp=0, qm=0, kp=0, km=0;
        for (int c = 0; c < 40; ++c) {
          qp += st.att_Wq[r*kDe+c]*xp[c]; qm += st.att_Wq[r*kDe+40+c]*xm[c];
          kp += st.att_Wk[r*kDe+c]*xp[c]; km += st.att_Wk[r*kDe+40+c]*xm[c];
        }
        g_qa[h][i][d] = (qp+qm)*0.5f; g_qb[h][i][d] = (qp-qm)*0.5f;
        g_ka[h][i][d] = kp+km; g_kb[h][i][d] = kp-km;
      }
      for (int d = 0; d < kDve; ++d) {
        int r = h * kDve + d;
        float vp=0, vm=0;
        for (int c = 0; c < 40; ++c) { vp += st.att_Wve[r*kDe+c]*xp[c]; vm += st.att_Wve[r*kDe+40+c]*xm[c]; }
        g_va[h][i][d] = vp+vm; g_vb[h][i][d] = vp-vm;
      }
    }
  }
  for (int h = 0; h < kHp; ++h) {
    for (int i = 0; i < kN; ++i) {
      float mxa = -1e30f, mxb = -1e30f, sa[kN], sb[kN];
      for (int j = 0; j < kN; ++j) {
        float da = st.yk_bias[0][h][i*kN+j], db = st.yk_bias[1][h][i*kN+j];
        for (int d = 0; d < kDh; ++d) { da += g_qa[h][i][d]*g_ka[h][j][d]; db += g_qb[h][i][d]*g_kb[h][j][d]; }
        sa[j] = da; sb[j] = db;
        if (da > mxa) mxa = da; if (db > mxb) mxb = db;
      }
      float suma = 0, sumb = 0, oa[kDve] = {}, ob[kDve] = {};
      for (int j = 0; j < kN; ++j) {
        float wa = hmath::ExpF(sa[j] - mxa), wb = hmath::ExpF(sb[j] - mxb);
        suma += wa; sumb += wb;
        for (int d = 0; d < kDve; ++d) { oa[d] += wa * g_va[h][j][d]; ob[d] += wb * g_vb[h][j][d]; }
      }
      float ia = 1.0f / suma, ib = 1.0f / sumb;
      for (int d = 0; d < kDve; ++d) {
        float va = oa[d]*ia, vb = ob[d]*ib;
        g_osum[i][h*kDve+d] = va + vb;
        g_odif[i][h*kDve+d] = va - vb;
      }
    }
  }
  for (int i = 0; i < kN; ++i) {
    for (int o = 0; o < 40; ++o) {
      float sp = 0, sm = 0;
      for (int k = 0; k < 32; ++k) { sp += st.att_Woe_pp[o*32+k]*g_osum[i][k]; sm += st.att_Woe_pm[o*32+k]*g_odif[i][k]; }
      g_x2[i][o] = g_x1[i][o] + sp * st.ls3[o];
      g_x2[i][40+o] = g_x1[i][40+o] + sm * st.ls3[40+o];
    }
    for (int c = 80; c < kDtot; ++c) g_x2[i][c] = g_x1[i][c];
  }

  // SE + MLP
  RmsNorm(g_x2, st.cat_g2, kDtot, g_nx);
  float ctx_pp[kCpp] = {}, ctx_pm[kDeh] = {};
  for (int c = 0; c < kDtot; ++c) {
    float sm = 0, sq = 0;
    for (int i = 0; i < kN; ++i) { float v = g_nx[i][c]; sm += v; sq += v*v; }
    float mn = sm * (1.0f / float(kN)), rms = hmath::SqrtF(sq * (1.0f / float(kN)) + 1e-6f);
    if (c < 40) { ctx_pp[c] = mn; ctx_pp[40+c] = rms; }
    else if (c < 80) { ctx_pm[c-40] = mn; ctx_pp[80+(c-40)] = rms; }
    else ctx_pp[120+(c-80)] = rms;
  }
  float se_h[kSeR], se_pp[kCpp], se_hpm[kSePmR], se_pm[kDeh];
  for (int r = 0; r < kSeR; ++r) { float s=0; for (int k=0;k<kCpp;++k) s+=st.se_W1pp[r*kCpp+k]*ctx_pp[k]; se_h[r]=s; }
  for (int o = 0; o < kCpp; ++o) { float s=st.se_bpp[o]; for (int r=0;r<kSeR;++r) s+=st.se_W2pp[o*kSeR+r]*se_h[r]; se_pp[o]=s; }
  for (int r = 0; r < kSePmR; ++r) { float s=0; for (int k=0;k<kDeh;++k) s+=st.se_W1pm[r*kDeh+k]*ctx_pm[k]; se_hpm[r]=s; }
  for (int o = 0; o < kDeh; ++o) { float s=0; for (int r=0;r<kSePmR;++r) s+=st.se_W2pm[o*kSePmR+r]*se_hpm[r]; se_pm[o]=s; }

  for (int i = 0; i < kN; ++i) {
    float xs[kDtot];
    for (int c = 0; c < 40; ++c) xs[c] = g_nx[i][c]*(1.0f+se_pp[c]) + se_pp[80+c];
    for (int c = 0; c < 40; ++c) xs[40+c] = g_nx[i][40+c]*(1.0f+se_pp[40+c]) + se_pm[c];
    for (int c = 80; c < kDtot; ++c) xs[c] = g_nx[i][c]*(1.0f+se_pp[40+c]);

    float y[kDtot] = {};
    const float *ep = &xs[0], *em = &xs[40], *op = &xs[80], *om = &xs[96];
    for (int m = 0; m < kMe; ++m) {
      float gp=0, gm=0, up=0, um=0;
      for (int c = 0; c < 40; ++c) {
        gp += st.cb_Wge[m*kDe+c]*ep[c]; gm += st.cb_Wge[m*kDe+40+c]*em[c];
        up += st.cb_Wue[m*kDe+c]*ep[c]; um += st.cb_Wue[m*kDe+40+c]*em[c];
      }
      float ga=gp+gm, gb=gp-gm, ua=up+um, ub=up-um;
      float c1=st.cb_ce[2*m], c2=st.cb_ce[2*m+1], kap=st.cb_kap_e[m], ak=g_mdl.huber_a*kap;
      float ha=(c1*ga+c2*ga*ga)*ua, hb=(c1*gb+c2*gb*gb)*ub;
      float wea=1.0f/hmath::SqrtF(1.0f+ak*ga*ga*ua*ua), web=1.0f/hmath::SqrtF(1.0f+ak*gb*gb*ub*ub);
      float mk4=-0.25f*kap;
      float eua=wea*ga*ga*ua, eub=web*gb*gb*ub, ega=wea*ua*ua*ga, egb=web*ub*ub*gb;
      float hp=ha+hb, hm=ha-hb, eup=mk4*(eua+eub), eum=mk4*(eua-eub), egp=mk4*(ega+egb), egm=mk4*(ega-egb);
      for (int o = 0; o < 40; ++o) {
        y[o]    += st.cb_Wde_pp[o*kMe+m]*hp + st.cb_Wue[m*kDe+o]*eup + st.cb_Wge[m*kDe+o]*egp;
        y[40+o] += st.cb_Wde_pm[o*kMe+m]*hm + st.cb_Wue[m*kDe+40+o]*eum + st.cb_Wge[m*kDe+40+o]*egm;
      }
    }
    for (int m = 0; m < kMo; ++m) {
      float gop=0, gom=0, uop=0, uom=0;
      for (int c = 0; c < 40; ++c) { gop += st.cb_Wgo[m*kDe+c]*ep[c]; gom += st.cb_Wgo[m*kDe+40+c]*em[c]; }
      for (int c = 0; c < 16; ++c) { uop += st.cb_Wuo[m*kDo+c]*op[c]; uom += st.cb_Wuo[m*kDo+16+c]*om[c]; }
      float goa=gop+gom, gob=gop-gom, uoa=uop+uom, uob=uop-uom;
      float c1=st.cb_co[2*m], c2=st.cb_co[2*m+1], kap=st.cb_kap_o[m], ak=g_mdl.huber_a*kap;
      float hoa=(c1*goa+c2*goa*goa)*uoa, hob=(c1*gob+c2*gob*gob)*uob;
      float woa=1.0f/hmath::SqrtF(1.0f+ak*goa*goa*uoa*uoa), wob=1.0f/hmath::SqrtF(1.0f+ak*gob*gob*uob*uob);
      float mk4=-0.25f*kap;
      float oua=woa*goa*goa*uoa, oub=wob*gob*gob*uob, oga=woa*uoa*uoa*goa, ogb=wob*uob*uob*gob;
      float hp=hoa+hob, hm=hoa-hob, oup=mk4*(oua+oub), oum=mk4*(oua-oub), ogp=mk4*(oga+ogb), ogm=mk4*(oga-ogb);
      for (int o = 0; o < 40; ++o) { y[o] += st.cb_Wgo[m*kDe+o]*ogp; y[40+o] += st.cb_Wgo[m*kDe+40+o]*ogm; }
      for (int o = 0; o < 16; ++o) {
        y[80+o] += st.cb_Wdo_mp[o*kMo+m]*hp + st.cb_Wuo[m*kDo+o]*oup;
        y[96+o] += st.cb_Wdo_mm[o*kMo+m]*hm + st.cb_Wuo[m*kDo+16+o]*oum;
      }
    }
    for (int m = 0; m < kMoo; ++m) {
      float p1p=0, p1m=0, p2p=0, p2m=0;
      for (int c = 0; c < 16; ++c) {
        p1p += st.oo_W1[m*kDo+c]*op[c]; p1m += st.oo_W1[m*kDo+16+c]*om[c];
        p2p += st.oo_W2[m*kDo+c]*op[c]; p2m += st.oo_W2[m*kDo+16+c]*om[c];
      }
      float ooa = (p1p+p1m)*(p2p+p2m), oob = (p1p-p1m)*(p2p-p2m);
      float oop = ooa+oob, oom = ooa-oob;
      for (int o = 0; o < 40; ++o) { y[o] += st.oo_Wpp[o*kMoo+m]*oop; y[40+o] += st.oo_Wpm[o*kMoo+m]*oom; }
    }
    for (int c = 0; c < kDtot; ++c) X[i][c] = g_x2[i][c] + y[c] * st.ls2[c];
  }
}

static void EvalColdCpu(const uint8_t* ct, float* out_lg, float* out_v, float* out_m) {
  if (!g_mdl.loaded) {
    for (int i = 0; i < kN; ++i) out_lg[i] = 0.0f;
    *out_v = 0.0f; *out_m = 0.0f;
    return;
  }
  memset(g_S, 0, sizeof(g_S));
  for (int i = 0; i < kN; ++i) {
    for (int a = 0; a < kHs; ++a) {
      g_S[i][3*a+2] = (ct[i] == 0) ? 1.0f : (ct[i] == 1 ? -1.0f : ((a & 1) == 0 ? 1.0f : -1.0f));
    }
  }
  for (int t = 0; t < g_mdl.K_pde; ++t) {
    PdeField(ct);
    for (int i = 0; i < kN; ++i) {
      for (int a = 0; a < kHs; ++a) {
        float *s = &g_S[i][3*a], *b = &g_Bf[i][3*a];
        float wa = g_mdl.dt * g_mdl.om[a], ga = g_mdl.dt * g_mdl.gam[a];
        float x = s[0], y = s[1], z = s[2], Bx = b[0], By = b[1], Bz = b[2];
        float Ox = wa*Bx + ga*(y*Bz - z*By), Oy = wa*By + ga*(z*Bx - x*Bz), Oz = wa*Bz + ga*(x*By - y*Bx);
        float On2 = Ox*Ox + Oy*Oy + Oz*Oz, inv = 1.0f / (1.0f + 0.25f*On2), Os = Ox*x + Oy*y + Oz*z, k1 = 1.0f - 0.25f*On2;
        s[0] = (k1*x + (Oy*z - Oz*y) + 0.5f*Os*Ox) * inv;
        s[1] = (k1*y + (Oz*x - Ox*z) + 0.5f*Os*Oy) * inv;
        s[2] = (k1*z + (Ox*y - Oy*x) + 0.5f*Os*Oz) * inv;
      }
    }
  }
  PdeField(ct);

  // Stem
  for (int i = 0; i < kN; ++i) {
    float fpp[kFpp], fpm[kFpm], fmp[kFmp], fmm[kFmm];
    for (int k = 0; k < kP; ++k) {
      const float *sa = &g_S[i][3*(2*k)], *sb = &g_S[i][3*(2*k+1)];
      const float *ba = &g_Bf[i][3*(2*k)], *bb = &g_Bf[i][3*(2*k+1)];
      float tax=sa[1]*ba[2]-sa[2]*ba[1], tay=sa[2]*ba[0]-sa[0]*ba[2], taz=sa[0]*ba[1]-sa[1]*ba[0];
      float tbx=sb[1]*bb[2]-sb[2]*bb[1], tby=sb[2]*bb[0]-sb[0]*bb[2], tbz=sb[0]*bb[1]-sb[1]*bb[0];
      float sba=sa[0]*ba[0]+sa[1]*ba[1]+sa[2]*ba[2], sbb=sb[0]*bb[0]+sb[1]*bb[1]+sb[2]*bb[2];
      float q1a=sa[0]*sa[0]-sa[1]*sa[1], q1b=sb[0]*sb[0]-sb[1]*sb[1];
      float q2a=2*sa[0]*sa[1], q2b=2*sb[0]*sb[1];
      float tn2a=tax*tax+tay*tay+taz*taz, tn2b=tbx*tbx+tby*tby+tbz*tbz;
      fpp[0*kP+k]=kInvS2*(sa[2]-sb[2]); fpp[1*kP+k]=kInvS2*(ba[2]-bb[2]); fpp[2*kP+k]=kInvS2*(sba+sbb);
      fpp[3*kP+k]=kInvS2*(q1a-q1b);     fpp[4*kP+k]=kInvS2*(q2a+q2b);     fpp[5*kP+k]=kInvS2*(tn2a+tn2b);
      fpm[0*kP+k]=kInvS2*(sa[2]+sb[2]); fpm[1*kP+k]=kInvS2*(ba[2]+bb[2]); fpm[2*kP+k]=kInvS2*(sba-sbb);
      fpm[3*kP+k]=kInvS2*(q1a+q1b);     fpm[4*kP+k]=kInvS2*(q2a-q2b);     fpm[5*kP+k]=kInvS2*(tn2a-tn2b);
      fmp[0*kP+k]=kInvS2*(sa[0]+sb[1]); fmp[1*kP+k]=kInvS2*(sa[1]+sb[0]); fmp[2*kP+k]=kInvS2*(ba[0]+bb[1]);
      fmp[3*kP+k]=kInvS2*(ba[1]+bb[0]); fmp[4*kP+k]=kInvS2*(tax+tby);     fmp[5*kP+k]=kInvS2*(tay+tbx);
      fmm[0*kP+k]=kInvS2*(sa[0]-sb[1]); fmm[1*kP+k]=kInvS2*(sa[1]-sb[0]); fmm[2*kP+k]=kInvS2*(ba[0]-bb[1]);
      fmm[3*kP+k]=kInvS2*(ba[1]-bb[0]); fmm[4*kP+k]=kInvS2*(tax-tby);     fmm[5*kP+k]=kInvS2*(tay-tbx);
    }
    int r = i / kS, c = i % kS, t = ct[i];
    float etb = (r==0||r==kS-1)?1.0f:0.0f, elr = (c==0||c==kS-1)?1.0f:0.0f;
    float otb = float(r==0)-float(r==kS-1), olr = float(c==0)-float(c==kS-1);
    fpp[36]=(t!=2)?1.0f:0.0f; fpp[37]=(t==2)?1.0f:0.0f; fpp[38]=etb+elr;
    fpm[36]=(t==0)?1.0f:(t==1?-1.0f:0.0f); fpm[37]=etb-elr;
    fmp[36]=otb+olr; fmm[36]=otb-olr;
    for (int o = 0; o < kDeh; ++o) {
      float s0 = g_mdl.st_bpp[o], s1 = 0.0f;
      for (int k = 0; k < kFpp; ++k) s0 += g_mdl.st_Wpp[o*kFpp+k]*fpp[k];
      for (int k = 0; k < kFpm; ++k) s1 += g_mdl.st_Wpm[o*kFpm+k]*fpm[k];
      g_U[i][o] = s0; g_U[i][kDeh+o] = s1;
    }
    for (int o = 0; o < kDoh; ++o) {
      float s0 = 0.0f, s1 = 0.0f;
      for (int k = 0; k < kFmp; ++k) { s0 += g_mdl.st_Wmp[o*kFmp+k]*fmp[k]; s1 += g_mdl.st_Wmm[o*kFmm+k]*fmm[k]; }
      g_U[i][kDe+o] = s0; g_U[i][kDe+kDoh+o] = s1;
    }
  }

  memcpy(g_XA, g_U, sizeof(g_U));
  for (int t = 0; t < g_mdl.K_2a; ++t) CatcherTick(0, g_XA, g_U);
  memcpy(g_XB, g_XA, sizeof(g_XA));
  for (int t = 0; t < g_mdl.K_2b; ++t) CatcherTick(1, g_XB, g_XA);

  // Readout
  RmsNorm(g_XB, g_mdl.gf, kDtot, g_nx);
  float z[kZ] = {};
  const float invN = 1.0f / float(kN);
  for (int c = 0; c < kDe; ++c) {
    float sm = 0, sq = 0;
    for (int i = 0; i < kN; ++i) { float v = g_nx[i][c]; sm += v; sq += v*v; }
    z[c] = sm * invN; z[kDe+c] = hmath::SqrtF(sq * invN + 1e-6f);
  }
  for (int c = 0; c < kDo; ++c) {
    float sq = 0;
    for (int i = 0; i < kN; ++i) { float v = g_nx[i][kDe+c]; sq += v*v; }
    z[2*kDe+c] = hmath::SqrtF(sq * invN + 1e-6f);
  }
  int cnt[3] = {};
  for (int i = 0; i < kN; ++i) cnt[ct[i]]++;
  for (int q = 0; q < 3; ++q) z[2*kDe+kDo+q] = float(cnt[q]) * invN;

  float vz[kPr];
  for (int r = 0; r < kPr; ++r) {
    float s = 0; for (int c = 0; c < kZ; ++c) s += g_mdl.p_V[r*kZ+c]*z[c];
    vz[r] = s;
  }
  float weff[kDe];
  for (int c = 0; c < kDe; ++c) {
    float s = g_mdl.p_w[c]; for (int r = 0; r < kPr; ++r) s += g_mdl.p_U[r*kDe+c]*vz[r];
    weff[c] = s;
  }
  bool any_emp = (cnt[2] > 0);
  float mx = -1e30f;
  for (int i = 0; i < kN; ++i) {
    float s = g_mdl.p_b;
    for (int c = 0; c < kDe; ++c) s += weff[c] * g_nx[i][c];
    out_lg[i] = s;
    if ((!any_emp || ct[i] == 2) && s > mx) mx = s;
  }
  float pp[kN], smw = 0.0f;
  for (int i = 0; i < kN; ++i) {
    float w = (!any_emp || ct[i] == 2) ? hmath::ExpF(out_lg[i] - mx) : 0.0f;
    pp[i] = w; smw += w;
  }
  float invw = 1.0f / (smw > 1e-12f ? smw : 1e-12f);
  float sv = g_mdl.h_bv, sm = g_mdl.h_bm;
  for (int c = 0; c < kDe; ++c) {
    float pe = 0.0f;
    for (int i = 0; i < kN; ++i) pe += (pp[i] * invw) * g_nx[i][c];
    sv += z[c] * g_mdl.h_wv[c] + pe * g_mdl.h_wv[kDe + c];
    sm += z[c] * g_mdl.h_wm[c] + pe * g_mdl.h_wm[kDe + c];
  }
  *out_v = hmath::TanhF(sv);
  *out_m = hmath::TanhF(sm);
}

}  // namespace s7cpu

// =============================================================================
// 2. Live Game State + MoHex-Grade Exact Solvers + 3-Wave ExactXAXB PUCT MCTS
// =============================================================================
namespace {

struct LiveGame {
  hexm::HexBoard b;
  uint8_t ply;
  int16_t last_move;
};

static LiveGame g_live;
static bool g_live_inited = false;
static int32_t g_state_out[8 + 2 * kN];
static uint32_t g_hash_out[2];
static hexm::DfpnSolverWasm g_dfpn;

static inline uint64_t HexMix64(uint64_t x) {
  x += 0x9E3779B97F4A7C15ULL;
  x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
  x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
  return x ^ (x >> 31);
}

static void LiveReset() {
  g_live.b.Reset();
  g_live.ply = 0;
  g_live.last_move = -1;
  g_live_inited = true;
}

static inline void EnsureLive() {
  if (!g_live_inited || (g_live.b.to_move != hexm::kBlack && g_live.b.to_move != hexm::kWhite)) {
    LiveReset();
  }
}

static int LivePlay(int sq) {
  EnsureLive();
  if (!g_live.b.Play(sq)) return 0;
  ++g_live.ply;
  g_live.last_move = int16_t(sq);
  return 1;
}

static int LiveSwap() {
  EnsureLive();
  if (g_live.b.winner != 0 || g_live.ply != 1 || g_live.last_move < 0 || g_live.last_move >= kN) return 0;
  int tsq = hexm::Transpose(g_live.last_move);
  g_live.b.Reset();
  g_live.b.to_move = hexm::kWhite;
  g_live.b.Play(tsq);
  g_live.ply = 2;
  g_live.last_move = int16_t(tsq);
  return 1;
}

// ---- MCTS State & 3-Wave Batch I/O Buffers ----
static constexpr int kMaxNodes = 48000;
static constexpr int kMaxEdges = 768000;
static constexpr int kTtSize = 16384;
static constexpr int kTtMask = kTtSize - 1;
static constexpr int kMaxDepth = 124;

struct MctsEdge {
  uint32_t move;
  float prior;
  float w;
  int32_t n;
  int32_t child;
  uint16_t vl;
  uint16_t flags;
};

struct MctsNode {
  uint64_t hash;
  float node_w;
  float node_v;
  float node_mar;
  float vis_pol;
  int32_t edge_off;
  int32_t node_n;
  int32_t node_done;
  int32_t warm_slot;
  uint16_t num_moves;
  uint8_t state;  // 0=unexpanded, 1=in-flight, 2=expanded
  uint8_t is_term;
};

struct TtEntry {
  uint64_t hash;
  float val;
  float mar;
  uint16_t n_legal;
  uint16_t n_saved;
  uint8_t moves[kN];
  uint16_t prior_q16[kN];
};

static MctsNode g_nodes[kMaxNodes];
static MctsEdge g_edges[kMaxEdges];
static TtEntry g_tt[kTtSize];

// 1,024-slot GPU Warm-State Ring Allocator (slot 0 pinned to root!)
static int32_t g_slot_owner[HEXODE_WARM_SLOTS];
static int32_t g_slot_cursor = 1;

static uint8_t g_batch_planes[kWaveSlots][kMaxB * 3 * kN];
static int32_t g_batch_parent_slot[kWaveSlots][kMaxB];
static int32_t g_batch_dst_slot[kWaveSlots][kMaxB];
static float g_batch_logits[kWaveSlots][kMaxB * (kN + 1)];
static float g_batch_vals[kWaveSlots][kMaxB];
static float g_batch_mars[kWaveSlots][kMaxB];

static hexm::HexBoard g_root_board;
static int g_root_id = -1;
static int g_node_cnt = 0;
static int g_edge_cnt = 0;
static int g_total_sims = 0;
static int g_cache_hits = 0;
static int g_neural_evals = 0;
static int g_in_flight = 0;
static uint32_t g_mcts_gen = 1;

static uint32_t g_slot_gen[kWaveSlots];
static int g_leaf_node[kWaveSlots][kMaxB];
static hexm::HexBoard g_leaf_board[kWaveSlots][kMaxB];
static int g_path_len[kWaveSlots][kMaxB];
static int g_path_node[kWaveSlots][kMaxB][kMaxDepth];
static uint16_t g_path_edge[kWaveSlots][kMaxB][kMaxDepth];

// Root Must-Play + Inferior-Cell Pruning Mask (refreshed on root reset!)
static uint8_t g_root_allowed[kN];
static bool g_root_has_filter = false;

static struct {
  int32_t best_move;
  int32_t total_sims;
  int32_t cache_hits;
  int32_t neural_evals;
  int32_t nodes;
  int32_t root_done;
  int32_t pv_len;
  int32_t pv_moves[8];
  float root_q;
  float root_mar;
  int32_t num_root_moves;
  uint32_t move_id[kMaxLegal];
  int32_t move_n[kMaxLegal];
  float move_q[kMaxLegal];
  float move_prior[kMaxLegal];
} g_mcts_res;

static inline uint64_t BoardHash64(const hexm::HexBoard& b) {
  hexm::Hash128 h = hexm::ComputeBoardHash(b);
  uint64_t v = h.h0 ^ (h.h1 * 0x9E3779B97F4A7C15ULL);
  return v ? v : 1ULL;
}

static void ResetWarmRing() {
  for (int i = 0; i < HEXODE_WARM_SLOTS; ++i) g_slot_owner[i] = -1;
  g_slot_cursor = 1;
}

static int AllocWarmSlot(int nid, bool is_root) {
  if (is_root) {
    g_slot_owner[0] = nid;
    g_nodes[nid].warm_slot = 0;
    return 0;
  }
  int slot = g_slot_cursor++;
  if (g_slot_cursor >= HEXODE_WARM_SLOTS) g_slot_cursor = 1;
  g_slot_owner[slot] = nid;
  g_nodes[nid].warm_slot = slot;
  return slot;
}

static int AllocNode(const hexm::HexBoard& b) {
  if (g_node_cnt >= kMaxNodes) return -1;
  int nid = g_node_cnt++;
  MctsNode& nd = g_nodes[nid];
  nd.hash = BoardHash64(b);
  nd.node_w = 0.0f; nd.node_v = 0.0f; nd.node_mar = 0.0f; nd.vis_pol = 0.0f;
  nd.edge_off = 0; nd.node_n = 0; nd.node_done = 0; nd.warm_slot = -1;
  nd.num_moves = 0; nd.state = 0; nd.is_term = 0;
  return nid;
}

static void EncodePlanes(const hexm::HexBoard& b, uint8_t* out) {
  memset(out, 0, 3 * kN);
  uint8_t ct[kN];
  b.Canon(ct);
  for (int sq = 0; sq < kN; ++sq) {
    if (ct[sq] == 0) out[sq] = 1;
    else if (ct[sq] == 1) out[kN + sq] = 1;
    else out[2 * kN + sq] = 1;
  }
}

static int GenMoves(const hexm::HexBoard& b, uint32_t* out, bool is_root) {
  if (b.winner != 0) return 0;
  int n = 0;
  if (is_root && g_root_has_filter) {
    for (int sq = 0; sq < kN; ++sq) {
      if (b.cell[sq] == hexm::kEmpty && g_root_allowed[sq]) out[n++] = uint32_t(sq);
    }
    if (n > 0) return n;
  }
  for (int sq = 0; sq < kN; ++sq) {
    if (b.cell[sq] == hexm::kEmpty) out[n++] = uint32_t(sq);
  }
  return n;
}

static void ComputeRootFilter(const hexm::HexBoard& b) {
  g_root_has_filter = false;
  if (b.winner != 0 || b.n_stones < 4) return;
  uint8_t cand[kN];
  bool has_must = false;
  hexm::VcResult vr;
  hexm::AnalyzeVc(b, vr, true);
  if (vr.status == hexm::kVcMustPlay && vr.n_must > 0) {
    memcpy(cand, vr.must_play, kN);
    has_must = true;
  }
  if (b.n_stones >= 8) {
    hexm::HSearchConfig hcfg;
    hcfg.max_carrier = 20;
    hcfg.max_ops = 24000;
    hcfg.use_3or = true;
    hcfg.use_inferior_fill = true;
    hexm::HSearchResult hr;
    hexm::AnalyzeHSearch(b, hr, hcfg);
    if (hr.status == hexm::kHsMustPlay && hr.n_must > 0) {
      if (!has_must) {
        memcpy(cand, hr.must_play, kN);
        has_must = true;
      } else {
        int cnt = 0;
        for (int sq = 0; sq < kN; ++sq) { cand[sq] &= hr.must_play[sq]; cnt += cand[sq]; }
        if (cnt == 0) has_must = false;
      }
    }
  }
  if (!has_must) {
    for (int sq = 0; sq < kN; ++sq) cand[sq] = (b.cell[sq] == hexm::kEmpty) ? 1 : 0;
  }
  uint8_t pruned[kN] = {};
  hexm::FindInferiorPrunableCells(b, has_must ? cand : nullptr, pruned);
  int keep = 0;
  for (int sq = 0; sq < kN; ++sq) {
    g_root_allowed[sq] = (cand[sq] && !pruned[sq]) ? 1 : 0;
    keep += g_root_allowed[sq];
  }
  if (keep > 0) g_root_has_filter = true;
}

static bool ExpandNode(int nid, const hexm::HexBoard& b, const uint32_t* moves, const float* priors, int nm) {
  if (g_edge_cnt + nm > kMaxEdges) return false;
  MctsNode& nd = g_nodes[nid];
  nd.edge_off = g_edge_cnt;
  nd.num_moves = uint16_t(nm);
  nd.state = 2;
  g_edge_cnt += nm;
  for (int i = 0; i < nm; ++i) {
    MctsEdge& e = g_edges[nd.edge_off + i];
    e.move = moves[i];
    e.prior = priors[i];
    e.w = 0.0f; e.n = 0; e.child = -1; e.vl = 0; e.flags = 0;
  }
  return true;
}

static void BackpropPath(const int* pnode, const uint16_t* pedge, int plen, float leaf_v, bool dec_vl) {
  float v = leaf_v;
  for (int d = plen - 1; d >= 0; --d) {
    v = -v;
    int pn = pnode[d];
    MctsEdge& e = g_edges[g_nodes[pn].edge_off + pedge[d]];
    if (dec_vl && e.vl > 0) e.vl--;
    if (e.n == 0) g_nodes[pn].vis_pol += e.prior;
    e.n++;
    e.w += v;
    g_nodes[pn].node_n++;
    g_nodes[pn].node_w += v;
    g_nodes[pn].node_done++;
  }
  ++g_total_sims;
}

static int SelectBatchSlot(int slot, int max_b, int goal, float c_puct, float /*root_temp*/, float fpu_red) {
  if (slot < 0 || slot >= kWaveSlots) slot = 0;
  if (max_b > kMaxB) max_b = kMaxB;
  if (g_root_id < 0) return 0;
  g_slot_gen[slot] = g_mcts_gen;

  int bn = 0;
  int attempts = 0;
  const int max_attempts = max_b * 6 + 16;

  while (bn < max_b && (g_total_sims + g_in_flight) < goal && attempts < max_attempts) {
    ++attempts;
    hexm::HexBoard cur = g_root_board;
    int nid = g_root_id;
    int parent_id = -1;
    int plen = 0;
    bool collision = false;

    while (true) {
      MctsNode& nd = g_nodes[nid];
      if (nd.is_term) {
        if (plen == 0) return bn;
        BackpropPath(g_path_node[slot][bn], g_path_edge[slot][bn], plen, nd.node_v, false);
        break;
      }
      if (nd.state == 1) {
        collision = true;
        break;
      }
      if (nd.state == 0) {
        // Check terminal
        if (cur.winner != 0 || cur.n_stones >= kN) {
          nd.is_term = 1; nd.state = 2;
          nd.node_v = (cur.winner == 0) ? 0.0f : ((cur.winner == cur.to_move) ? 1.0f : -1.0f);
          nd.node_mar = nd.node_v;
          nd.node_n++; nd.node_w += nd.node_v; nd.node_done++;
          if (plen > 0) BackpropPath(g_path_node[slot][bn], g_path_edge[slot][bn], plen, nd.node_v, false);
          else ++g_total_sims;
          break;
        }
        // Check TT cache (only skip TT for root if warm slot not yet populated? No, TT hit is instant!)
        const TtEntry& te = g_tt[nd.hash & kTtMask];
        if (te.hash == nd.hash && te.n_saved > 0 && nid != g_root_id) {
          uint32_t mvs[kN];
          float prs[kN];
          int nm = te.n_saved;
          float sum_p = 0.0f;
          for (int i = 0; i < nm; ++i) {
            mvs[i] = te.moves[i];
            prs[i] = float(te.prior_q16[i]) * (1.0f / 65535.0f);
            sum_p += prs[i];
          }
          if (sum_p > 1e-6f) {
            float inv = 1.0f / sum_p;
            for (int i = 0; i < nm; ++i) prs[i] *= inv;
          }
          if (ExpandNode(nid, cur, mvs, prs, nm)) {
            nd.node_v = te.val; nd.node_mar = te.mar;
            nd.node_n++; nd.node_w += te.val; nd.node_done++;
            ++g_cache_hits;
            BackpropPath(g_path_node[slot][bn], g_path_edge[slot][bn], plen, te.val, false);
            break;
          }
        }
        // Queue for neural evaluation (with ExactXAXB parent warm slot!)
        nd.state = 1;
        for (int d = 0; d < plen; ++d) {
          g_edges[g_nodes[g_path_node[slot][bn][d]].edge_off + g_path_edge[slot][bn][d]].vl++;
        }
        g_leaf_node[slot][bn] = nid;
        g_leaf_board[slot][bn] = cur;
        g_path_len[slot][bn] = plen;
        EncodePlanes(cur, &g_batch_planes[slot][bn * 3 * kN]);

        int ps = -1;
        if (parent_id >= 0) {
          int cand_s = g_nodes[parent_id].warm_slot;
          if (cand_s >= 0 && cand_s < HEXODE_WARM_SLOTS && g_slot_owner[cand_s] == parent_id) {
            ps = cand_s;
          }
        }
        g_batch_parent_slot[slot][bn] = ps;
        g_batch_dst_slot[slot][bn] = AllocWarmSlot(nid, nid == g_root_id);

        ++bn;
        ++g_in_flight;
        break;
      }

      // Expanded node: PUCT selection
      const int nm = nd.num_moves;
      if (nm <= 0) {
        nd.is_term = 1; nd.node_v = 0.0f;
        if (plen > 0) BackpropPath(g_path_node[slot][bn], g_path_edge[slot][bn], plen, 0.0f, false);
        break;
      }
      int tot_n = nd.node_n;
      for (int i = 0; i < nm; ++i) tot_n += g_edges[nd.edge_off + i].vl;
      const float sqN = hmath::SqrtF(float(tot_n > 1 ? tot_n : 1));
      const float parent_q = (nd.node_n > 0) ? (nd.node_w / float(nd.node_n)) : nd.node_v;
      const float fpu = parent_q - fpu_red * hmath::SqrtF(nd.vis_pol > 0.0f ? nd.vis_pol : 0.0f);

      int best_i = 0;
      float best_u = -1e30f;
      for (int i = 0; i < nm; ++i) {
        const MctsEdge& e = g_edges[nd.edge_off + i];
        int eff_n = e.n + int(e.vl);
        float q = (eff_n > 0) ? ((e.w - float(e.vl)) / float(eff_n)) : fpu;
        float u = q + c_puct * e.prior * sqN / float(1 + eff_n);
        if (u > best_u) { best_u = u; best_i = i; }
      }
      MctsEdge& chosen = g_edges[nd.edge_off + best_i];
      if (plen >= kMaxDepth) { collision = true; break; }
      g_path_node[slot][bn][plen] = nid;
      g_path_edge[slot][bn][plen] = uint16_t(best_i);
      ++plen;
      cur.Play(int(chosen.move));
      parent_id = nid;
      if (chosen.child < 0) {
        int cid = AllocNode(cur);
        if (cid < 0) { collision = true; break; }
        chosen.child = cid;
      }
      nid = chosen.child;
    }
    if (collision && bn > 0) break;
  }
  return bn;
}

static void ExpandBackpropSlot(int slot, int bn, float inv_t) {
  if (slot < 0 || slot >= kWaveSlots || bn <= 0) return;
  if (g_slot_gen[slot] != g_mcts_gen) return;
  for (int b = 0; b < bn; ++b) {
    if (g_in_flight > 0) --g_in_flight;
    int nid = g_leaf_node[slot][b];
    MctsNode& nd = g_nodes[nid];
    const hexm::HexBoard& cur = g_leaf_board[slot][b];
    const float* lg = &g_batch_logits[slot][b * (kN + 1)];
    float val = g_batch_vals[slot][b];
    float mar = g_batch_mars[slot][b];
    if (val > 1.0f) val = 1.0f; else if (val < -1.0f) val = -1.0f;

    uint32_t mvs[kN];
    float prs[kN];
    int nm = GenMoves(cur, mvs, nid == g_root_id);
    float mx = -1e30f;
    for (int i = 0; i < nm; ++i) {
      int raw = int(mvs[i]);
      int csq = (cur.to_move == hexm::kBlack) ? raw : hexm::Transpose(raw);
      float sc = lg[csq] * inv_t;
      prs[i] = sc;
      if (sc > mx) mx = sc;
    }
    float sm = 0.0f;
    for (int i = 0; i < nm; ++i) { prs[i] = hmath::ExpF(prs[i] - mx); sm += prs[i]; }
    float inv = (sm > 1e-12f) ? (1.0f / sm) : (1.0f / float(nm > 0 ? nm : 1));
    for (int i = 0; i < nm; ++i) prs[i] *= inv;

    if (nm > 0 && ExpandNode(nid, cur, mvs, prs, nm)) {
      nd.node_v = val; nd.node_mar = mar;
      nd.node_n++; nd.node_w += val; nd.node_done++;
      // Store in TT (non-root or full legal list)
      if (nid != g_root_id || !g_root_has_filter) {
        TtEntry& te = g_tt[nd.hash & kTtMask];
        te.hash = nd.hash; te.val = val; te.mar = mar;
        te.n_legal = uint16_t(nm); te.n_saved = uint16_t(nm);
        for (int i = 0; i < nm; ++i) {
          te.moves[i] = uint8_t(mvs[i]);
          int q16 = int(prs[i] * 65535.0f + 0.5f);
          if (q16 < 0) q16 = 0; else if (q16 > 65535) q16 = 65535;
          te.prior_q16[i] = uint16_t(q16);
        }
      }
    } else {
      nd.state = 2; nd.node_v = val; nd.node_mar = mar;
      nd.node_n++; nd.node_w += val; nd.node_done++;
    }
    ++g_neural_evals;
    BackpropPath(g_path_node[slot][b], g_path_edge[slot][b], g_path_len[slot][b], val, true);
  }
}

}  // namespace

// =============================================================================
// 3. Exported WASM API (100% compatible with BoardPack shell_app.js & board.js)
// =============================================================================
BP_EXPORT uintptr_t wasm_get_wire_ptr(void) { return reinterpret_cast<uintptr_t>(s7cpu::g_wire_buf); }
BP_EXPORT int wasm_init_hexode(int len) { return s7cpu::LoadPdec4(s7cpu::g_wire_buf, len); }

BP_EXPORT uintptr_t wasm_get_batch_planes_ptr_slot(int s) { return reinterpret_cast<uintptr_t>(g_batch_planes[(s >= 0 && s < kWaveSlots) ? s : 0]); }
BP_EXPORT uintptr_t wasm_get_batch_parent_slot_ptr(int s) { return reinterpret_cast<uintptr_t>(g_batch_parent_slot[(s >= 0 && s < kWaveSlots) ? s : 0]); }
BP_EXPORT uintptr_t wasm_get_batch_dst_slot_ptr(int s)    { return reinterpret_cast<uintptr_t>(g_batch_dst_slot[(s >= 0 && s < kWaveSlots) ? s : 0]); }
BP_EXPORT uintptr_t wasm_get_batch_logits_ptr_slot(int s) { return reinterpret_cast<uintptr_t>(g_batch_logits[(s >= 0 && s < kWaveSlots) ? s : 0]); }
BP_EXPORT uintptr_t wasm_get_batch_vals_ptr_slot(int s)   { return reinterpret_cast<uintptr_t>(g_batch_vals[(s >= 0 && s < kWaveSlots) ? s : 0]); }
BP_EXPORT uintptr_t wasm_get_batch_mars_ptr_slot(int s)   { return reinterpret_cast<uintptr_t>(g_batch_mars[(s >= 0 && s < kWaveSlots) ? s : 0]); }

BP_EXPORT uintptr_t wasm_get_ptr(int id) {
  if (id == 103) return reinterpret_cast<uintptr_t>(g_batch_logits[0]);
  if (id == 104) return reinterpret_cast<uintptr_t>(g_batch_vals[0]);
  if (id == 105) return reinterpret_cast<uintptr_t>(g_batch_mars[0]);
  return 0;
}

BP_EXPORT void wasm_eval_batch_cpu(int bn) {
  if (bn <= 0) return;
  if (bn > kMaxB) bn = kMaxB;
  for (int b = 0; b < bn; ++b) {
    uint8_t ct[kN];
    const uint8_t* pl = &g_batch_planes[0][b * 3 * kN];
    for (int i = 0; i < kN; ++i) ct[i] = pl[i] ? 0 : (pl[kN + i] ? 1 : 2);
    s7cpu::EvalColdCpu(ct, &g_batch_logits[0][b * (kN + 1)], &g_batch_vals[0][b], &g_batch_mars[0][b]);
  }
}

BP_EXPORT void wasm_game_reset(void) { LiveReset(); }
BP_EXPORT int  wasm_game_play(int sq) { return LivePlay(sq); }
BP_EXPORT int  wasm_game_swap(void)   { return LiveSwap(); }

BP_EXPORT uintptr_t wasm_game_hash(void) {
  EnsureLive();
  uint64_t h = HexMix64(BoardHash64(g_live.b) ^ (uint64_t(g_live.ply) * 0x9E3779B97F4A7C15ULL));
  g_hash_out[0] = uint32_t(h & 0xFFFFFFFFULL);
  g_hash_out[1] = uint32_t(h >> 32);
  return reinterpret_cast<uintptr_t>(g_hash_out);
}

BP_EXPORT uintptr_t wasm_game_get_state(void) {
  EnsureLive();
  g_state_out[0] = int32_t(g_live.b.to_move);
  g_state_out[1] = int32_t(g_live.ply);
  g_state_out[2] = int32_t(g_live.b.winner);
  g_state_out[3] = int32_t(g_live.last_move);
  g_state_out[4] = int32_t(g_live.b.n_stones);
  g_state_out[5] = (g_live.b.winner == 0 && g_live.ply == 1) ? 1 : 0;
  g_state_out[6] = 0;
  g_state_out[7] = (g_live.b.winner != 0 || g_live.b.n_stones >= kN) ? 1 : 0;

  for (int sq = 0; sq < kN; ++sq) {
    g_state_out[8 + sq] = int32_t(g_live.b.cell[sq]);
    g_state_out[8 + kN + sq] = 0;
  }
  if (g_live.b.winner != 0) {
    const uint8_t w = g_live.b.winner;
    const int e1 = (w == hexm::kBlack) ? hexm::HexBoard::kT : hexm::HexBoard::kL;
    const int rw = g_live.b.FindConst(e1);
    for (int sq = 0; sq < kN; ++sq) {
      if (g_live.b.cell[sq] == w && g_live.b.FindConst(sq) == rw) g_state_out[8 + kN + sq] = 1;
    }
  }
  return reinterpret_cast<uintptr_t>(g_state_out);
}

// Authentic MoHex-grade Exact Solver Pipeline:
//   returns:
//     0..120   -> 1-Ply Immediate Win
//     121..241 -> Forced Single Must-Play Block (VC / H-Search)
//     242..362 -> 184-Template H-Search / VC Exact Winning Connection!
//     363..483 -> MoveCache df-pn Exact Winning Proof!
//     -1       -> No forced proof (defer to MCTS with Root Must-Play pruning)
BP_EXPORT int wasm_game_try_solver(int mode) {
  EnsureLive();
  if (mode <= 0 || g_live.b.winner != 0) return -1;

  // 1) Exact 1-ply immediate win
  int w1 = g_live.b.FindWinningMove();
  if (w1 >= 0) return w1;

  // 2) Fast sound inferior-fill win check
  int inf_wm = -1;
  if (hexm::CheckInferiorWinLoss(g_live.b, inf_wm) > 0 && inf_wm >= 0) return 2 * kN + inf_wm;

  // 3) 2-Bridge VC + Must-Play
  hexm::VcResult vr;
  hexm::AnalyzeVc(g_live.b, vr, true);
  if (vr.status == hexm::kVcMeWin && vr.win_move >= 0) return 2 * kN + vr.win_move;
  int single_must = -1;
  if (vr.status == hexm::kVcMustPlay && vr.n_must == 1) {
    for (int sq = 0; sq < kN; ++sq) if (vr.must_play[sq]) { single_must = sq; break; }
  }

  // 4) 184-Template Bit128 MoHex H-Search
  if (g_live.b.n_stones >= 6) {
    hexm::HSearchConfig hcfg;
    hcfg.max_carrier = 22;
    hcfg.max_ops = 36000;
    hcfg.use_3or = true;
    hcfg.use_inferior_fill = true;
    hexm::HSearchResult hr;
    hexm::AnalyzeHSearch(g_live.b, hr, hcfg);
    if (hr.status == hexm::kHsMeWin && hr.win_move >= 0) return 2 * kN + hr.win_move;
    if (hr.status == hexm::kHsMustPlay && hr.n_must == 1) {
      for (int sq = 0; sq < kN; ++sq) if (hr.must_play[sq]) return kN + sq;
    }
  }
  if (single_must >= 0) return kN + single_must;

  // 5) Mode >= 2: Full MoveCache Negamax df-pn Exact Endgame Prover (up to 14,000 nodes!)
  if (mode >= 2 && g_live.b.n_stones >= 12) {
    hexm::DfpnResult dr = g_dfpn.Solve(g_live.b, 14000);
    if (dr.outcome == hexm::kDfpnWin && dr.win_move >= 0) return 3 * kN + dr.win_move;
  }
  return -1;
}

BP_EXPORT int wasm_game_reset_mcts(int /*reuse*/) {
  EnsureLive();
  ++g_mcts_gen;
  g_root_board = g_live.b;
  g_node_cnt = 0;
  g_edge_cnt = 0;
  g_total_sims = 0;
  g_cache_hits = 0;
  g_neural_evals = 0;
  g_in_flight = 0;
  ResetWarmRing();
  ComputeRootFilter(g_root_board);
  g_root_id = AllocNode(g_root_board);
  return 0;
}

BP_EXPORT void wasm_game_prepare_root_eval(void) {
  EnsureLive();
  EncodePlanes(g_live.b, g_batch_planes[0]);
  g_batch_parent_slot[0][0] = -1;
  g_batch_dst_slot[0][0] = -1;
}

BP_EXPORT void wasm_mcts_clear_cache(void) {
  memset(g_tt, 0, sizeof(g_tt));
  g_dfpn.ClearTT();
  ResetWarmRing();
  g_root_id = -1;
  g_node_cnt = 0;
  g_edge_cnt = 0;
  g_in_flight = 0;
  ++g_mcts_gen;
}

BP_EXPORT int wasm_mcts_select_batch_slot(int slot, int max_b, int goal, float c_puct, float root_temp, float fpu_red, float /*val_scale*/) {
  return SelectBatchSlot(slot, max_b, goal, c_puct, root_temp, fpu_red);
}
BP_EXPORT void wasm_mcts_expand_backprop_slot(int slot, int bn, float inv_t) {
  ExpandBackpropSlot(slot, bn, inv_t);
}
BP_EXPORT int wasm_mcts_select_batch(int max_b, int goal, float c_puct, float root_temp, float fpu_red, float val_scale) {
  return SelectBatchSlot(0, max_b, goal, c_puct, root_temp, fpu_red);
}
BP_EXPORT void wasm_mcts_expand_backprop(int bn, float inv_t) {
  ExpandBackpropSlot(0, bn, inv_t);
}
BP_EXPORT int wasm_mcts_get_total_sims(void) { return g_total_sims; }
BP_EXPORT int wasm_mcts_get_max_legal(void) { return kMaxLegal; }

static uintptr_t FillMctsResultFromNode(int nid, int use_lcb) {
  g_mcts_res.best_move = -1;
  g_mcts_res.total_sims = g_total_sims;
  g_mcts_res.cache_hits = g_cache_hits;
  g_mcts_res.neural_evals = g_neural_evals;
  g_mcts_res.nodes = g_node_cnt;
  g_mcts_res.root_done = (nid >= 0 && nid < g_node_cnt) ? g_nodes[nid].node_done : 0;
  g_mcts_res.pv_len = 0;
  g_mcts_res.root_q = 0.0f;
  g_mcts_res.root_mar = 0.0f;
  g_mcts_res.num_root_moves = 0;

  if (nid >= 0 && nid < g_node_cnt) {
    const MctsNode& r = g_nodes[nid];
    g_mcts_res.root_q = (r.node_n > 0) ? (r.node_w / float(r.node_n)) : r.node_v;
    g_mcts_res.root_mar = r.node_mar;
    const int nm = r.num_moves;
    g_mcts_res.num_root_moves = nm;
    int best_i = -1;
    float best_sc = -1e30f;
    for (int i = 0; i < nm; ++i) {
      const MctsEdge& e = g_edges[r.edge_off + i];
      float q = (e.n > 0) ? (e.w / float(e.n)) : g_mcts_res.root_q;
      g_mcts_res.move_id[i] = e.move;
      g_mcts_res.move_n[i] = e.n;
      g_mcts_res.move_q[i] = q;
      g_mcts_res.move_prior[i] = e.prior;
      float sc = (e.n > 0)
                     ? (use_lcb ? (float(e.n) + 0.01f * q) : float(e.n))
                     : (e.prior - 10.0f);
      if (sc > best_sc) { best_sc = sc; best_i = i; }
    }
    if (best_i >= 0) {
      g_mcts_res.best_move = int32_t(g_edges[r.edge_off + best_i].move);
      // Extract PV up to 8 plies
      int cur_id = nid;
      for (int p = 0; p < 8 && cur_id >= 0; ++p) {
        const MctsNode& nd = g_nodes[cur_id];
        if (nd.state != 2 || nd.num_moves == 0) break;
        int bi = -1, bn = -1;
        float bp = -1.0f;
        for (int i = 0; i < nd.num_moves; ++i) {
          const MctsEdge& e = g_edges[nd.edge_off + i];
          if (e.n > bn || (e.n == bn && e.prior > bp)) { bn = e.n; bp = e.prior; bi = i; }
        }
        if (bi < 0 || (p > 0 && bn <= 0)) break;
        const MctsEdge& be = g_edges[nd.edge_off + bi];
        g_mcts_res.pv_moves[g_mcts_res.pv_len++] = int32_t(be.move);
        cur_id = be.child;
      }
    }
  }
  return reinterpret_cast<uintptr_t>(&g_mcts_res);
}

BP_EXPORT uintptr_t wasm_mcts_get_result(int use_lcb) {
  return FillMctsResultFromNode(g_root_id, use_lcb);
}

// Strictly read-only peek into existing MCTS tree (zero mutation to tree, TT, or warm ring!)
BP_EXPORT uintptr_t wasm_game_peek_mcts(int use_lcb) {
  EnsureLive();
  if (g_in_flight != 0 || g_root_id < 0 || g_root_id >= g_node_cnt || g_node_cnt <= 0) return 0;
  uint64_t target_h = BoardHash64(g_live.b);
  uint8_t target_term = (g_live.b.winner != 0 || g_live.b.n_stones >= kN) ? 1 : 0;
  int r = g_root_id;
  int hit = -1;
  if (g_nodes[r].hash == target_h && g_nodes[r].state == 2 && g_nodes[r].is_term == target_term) {
    hit = r;
  } else if (g_nodes[r].state == 2) {
    int nm = g_nodes[r].num_moves;
    for (int k = 0; k < nm && hit < 0; ++k) {
      int c1 = g_edges[g_nodes[r].edge_off + k].child;
      if (c1 < 0 || c1 >= g_node_cnt) continue;
      if (g_nodes[c1].hash == target_h && g_nodes[c1].state == 2 && g_nodes[c1].is_term == target_term) {
        hit = c1; break;
      }
      if (g_nodes[c1].state == 2) {
        int nm2 = g_nodes[c1].num_moves;
        for (int j = 0; j < nm2 && hit < 0; ++j) {
          int c2 = g_edges[g_nodes[c1].edge_off + j].child;
          if (c2 >= 0 && c2 < g_node_cnt && g_nodes[c2].hash == target_h &&
              g_nodes[c2].state == 2 && g_nodes[c2].is_term == target_term) {
            hit = c2; break;
          }
        }
      }
    }
  }
  if (hit < 0) return 0;
  if (!target_term && g_nodes[hit].num_moves == 0) return 0;
  return FillMctsResultFromNode(hit, use_lcb);
}

// Strictly read-only 0-ply root priors from batch slot 0 outputs (zero mutation to tree, TT, or warm ring!)
BP_EXPORT uintptr_t wasm_game_eval_root_priors(void) {
  EnsureLive();
  const float* lg = g_batch_logits[0];
  float val = g_batch_vals[0][0];
  float mar = g_batch_mars[0][0];
  if (val > 1.0f) val = 1.0f; else if (val < -1.0f) val = -1.0f;

  uint32_t mvs[kN];
  float prs[kN];
  int nm = GenMoves(g_live.b, mvs, false);
  float mx = -1e30f;
  for (int i = 0; i < nm; ++i) {
    int raw = int(mvs[i]);
    int csq = (g_live.b.to_move == hexm::kBlack) ? raw : hexm::Transpose(raw);
    float sc = lg[csq];
    prs[i] = sc;
    if (sc > mx) mx = sc;
  }
  float sm = 0.0f;
  for (int i = 0; i < nm; ++i) { prs[i] = hmath::ExpF(prs[i] - mx); sm += prs[i]; }
  float inv = (sm > 1e-12f) ? (1.0f / sm) : (1.0f / float(nm > 0 ? nm : 1));
  for (int i = 0; i < nm; ++i) prs[i] *= inv;

  g_mcts_res.total_sims = 0;
  g_mcts_res.cache_hits = 0;
  g_mcts_res.neural_evals = 0;
  g_mcts_res.nodes = 0;
  g_mcts_res.root_done = 0;
  g_mcts_res.root_q = val;
  g_mcts_res.root_mar = mar;
  g_mcts_res.num_root_moves = nm;
  int best_i = -1;
  float best_p = -1e30f;
  for (int i = 0; i < nm; ++i) {
    g_mcts_res.move_id[i] = mvs[i];
    g_mcts_res.move_n[i] = 0;
    g_mcts_res.move_q[i] = val;
    g_mcts_res.move_prior[i] = prs[i];
    if (prs[i] > best_p) { best_p = prs[i]; best_i = i; }
  }
  if (best_i >= 0) {
    g_mcts_res.best_move = int32_t(mvs[best_i]);
    g_mcts_res.pv_moves[0] = int32_t(mvs[best_i]);
    g_mcts_res.pv_len = 1;
  } else {
    g_mcts_res.best_move = -1;
    g_mcts_res.pv_len = 0;
  }
  return reinterpret_cast<uintptr_t>(&g_mcts_res);
}
