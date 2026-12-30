#pragma once
// =============================================================================
// BoardPack :: Unified Zero-Import Freestanding `.ctrl1` WASM Engine Header
// Supports:
//   - type 13: poincare_h3 (3D Poincare Ball B^3_{c_h}, 0 RMSNorm/Rot3/Tether)
//   - type 12: mobius_s2   (Pure Hyperbolic SO^+(3,1) Mobius on S^2)
//   - type  7: hybrid_conv_vit (Euclidean Pre-RMSNorm + LayerScale twin)
// Across ALL board games & budgets (16 KiB .. 256 KiB):
//   - Go 9x9, Hex 9x9, Hex 11x11, Chess 8x8
//   - E_rel & 2D Loxo-Rel attention, PerSite / PerSitePass / Bilinear+Promo
//   - Value heads: tanh (0), WDL3A (1), WDL3B hidden-16 (2)
// Exports zero-copy RGBA32F static/dynamic buffers for WebGL2 GPU + exact CPU fallback.
// =============================================================================

#include <stdint.h>
#include <stddef.h>
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif

#ifdef __wasm__
#define BP_EXPORT __attribute__((visibility("default")))
#else
#define BP_EXPORT
#endif

// Max capacities: tightened to exact AOT model geometry when BP_FUSED_ACTIVE is defined!
#ifdef BP_FUSED_ACTIVE
#define BP_MAX_PARAMS   (BP_FUSED_TOTAL_PARAMS + 64)
#define BP_MAX_WIRE     (BP_FUSED_TOTAL_PARAMS * 2 + 4096)
#define BP_MAX_B        BP_FUSED_MAX_B
#define BP_MAX_N        BP_FUSED_N
#define BP_MAX_N4       BP_FUSED_N4
#define BP_MAX_CIN      BP_FUSED_CIN
#define BP_MAX_CIN4     BP_FUSED_CIN4
#define BP_MAX_D        BP_FUSED_D
#define BP_MAX_HS       BP_FUSED_HS
#define BP_MAX_H        BP_FUSED_H
#define BP_MAX_DH       BP_FUSED_DH
#define BP_MAX_DA       BP_FUSED_DA
#define BP_MAX_DA4      BP_FUSED_DA4
#define BP_MAX_DFF      BP_FUSED_DFF
#define BP_MAX_DFF4     BP_FUSED_DFF4
#define BP_MAX_SER      BP_FUSED_SER
#define BP_MAX_SER4     BP_FUSED_SER4
#define BP_MAX_K        BP_FUSED_K
#define BP_MAX_PRANK    16
#define BP_MAX_PROMO    4
#define BP_MAX_VAL_HID  16
#else
// Generic capacities covering Chess 256K (D=144, Hs=48, H=12, d_ff=316, se_r=32) & Hex 11x11 (N=121)
#define BP_MAX_PARAMS   270000
#define BP_MAX_WIRE     280000
#define BP_MAX_B        96
#define BP_MAX_N        121
#define BP_MAX_N4       31
#define BP_MAX_CIN      18
#define BP_MAX_CIN4     5
#define BP_MAX_D        144
#define BP_MAX_HS       48
#define BP_MAX_H        12
#define BP_MAX_DH       12
#define BP_MAX_DA       96
#define BP_MAX_DA4      24
#define BP_MAX_DFF      384
#define BP_MAX_DFF4     96
#define BP_MAX_SER      32
#define BP_MAX_SER4     8
#define BP_MAX_K        8
#define BP_MAX_PRANK    16
#define BP_MAX_PROMO    4
#define BP_MAX_VAL_HID  16
#endif

// Poincare H3 v2 physical constants (exact match to ctrl_spec.h)
#define POINCARE_CMAX   0.25f
#define POINCARE_DAMP   0.15f
#define POINCARE_INVR2  (25.0f / 9.0f)

// -----------------------------------------------------------------------------
// Freestanding Memory & Math Helpers (ZERO external imports!)
// -----------------------------------------------------------------------------
static inline void bp_zero(void* dst, size_t n) {
    uint8_t* p = (uint8_t*)dst;
    for (size_t i = 0; i < n; ++i) p[i] = 0;
}
static inline void bp_copy(void* dst, const void* src, size_t n) {
    uint8_t* d = (uint8_t*)dst;
    const uint8_t* s = (const uint8_t*)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
}
static inline float bp_sqrtf(float x) { return __builtin_sqrtf(x); }
static inline float bp_fabsf(float x) { return x < 0.0f ? -x : x; }
static inline int   bp_popcnt64(uint64_t x) { return __builtin_popcountll(x); }
static inline int   bp_ctz64(uint64_t x)    { return __builtin_ctzll(x); }

static inline float bp_expf(float x) {
    if (x > 88.0f) x = 88.0f;
    if (x < -88.0f) return 0.0f;
    const float LOG2E = 1.4426950408889634f;
    const float LN2_HI = 0.693145751953125f;
    const float LN2_LO = 1.428606765330187e-6f;
    float kf = x * LOG2E;
    int k = (int)(kf >= 0.0f ? (kf + 0.5f) : (kf - 0.5f));
    float fk = (float)k;
    float r = (x - fk * LN2_HI) - fk * LN2_LO;
    float p = 1.0f + r * (1.0f + r * (0.5f + r * (0.16666667f + r * (0.041666668f + r * (0.008333334f + r * 0.0013888889f)))));
    union { uint32_t u; float f; } sc;
    int e = k + 127;
    if (e <= 0) return 0.0f;
    if (e >= 255) return 3.4e38f;
    sc.u = (uint32_t)e << 23;
    return p * sc.f;
}

static inline float bp_logf(float x) {
    if (x <= 0.0f) return -88.0f;
    union { float f; uint32_t u; } v;
    v.f = x;
    int e = (int)((v.u >> 23) & 0xFFu) - 127;
    v.u = (v.u & 0x007FFFFFu) | 0x3F800000u;
    float m = v.f;
    if (m > 1.41421356f) { m *= 0.5f; ++e; }
    float y = (m - 1.0f) / (m + 1.0f);
    float y2 = y * y;
    float lnm = 2.0f * y * (1.0f + y2 * (0.33333334f + y2 * (0.2f + y2 * (0.14285715f + y2 * 0.11111111f))));
    return lnm + (float)e * 0.6931471805599453f;
}

#ifdef __wasm_simd128__
// 4-wide WASM SIMD128 fast accurate expf (< 1 ULP on [-80, 80]), bit-compatible with bp_expf
static inline v128_t bp_expf4(v128_t x) {
    x = wasm_f32x4_min(x, wasm_f32x4_splat(88.0f));
    x = wasm_f32x4_max(x, wasm_f32x4_splat(-88.0f));
    v128_t kf = wasm_f32x4_nearest(wasm_f32x4_mul(x, wasm_f32x4_splat(1.4426950408889634f)));
    v128_t r  = wasm_f32x4_sub(wasm_f32x4_sub(x, wasm_f32x4_mul(kf, wasm_f32x4_splat(0.693145751953125f))),
                               wasm_f32x4_mul(kf, wasm_f32x4_splat(1.428606765330187e-6f)));
    v128_t p  = wasm_f32x4_add(wasm_f32x4_splat(0.008333334f), wasm_f32x4_mul(r, wasm_f32x4_splat(0.0013888889f)));
    p = wasm_f32x4_add(wasm_f32x4_splat(0.041666668f), wasm_f32x4_mul(r, p));
    p = wasm_f32x4_add(wasm_f32x4_splat(0.16666667f),  wasm_f32x4_mul(r, p));
    p = wasm_f32x4_add(wasm_f32x4_splat(0.5f),         wasm_f32x4_mul(r, p));
    p = wasm_f32x4_add(wasm_f32x4_splat(1.0f),         wasm_f32x4_mul(r, p));
    p = wasm_f32x4_add(wasm_f32x4_splat(1.0f),         wasm_f32x4_mul(r, p));
    v128_t e  = wasm_i32x4_add(wasm_i32x4_trunc_sat_f32x4(kf), wasm_i32x4_splat(127));
    v128_t ok = wasm_i32x4_gt(e, wasm_i32x4_splat(0));
    v128_t sc = wasm_v128_and(ok, wasm_i32x4_shl(e, 23));
    return wasm_f32x4_mul(p, sc);
}
#endif

static inline void bp_softmax_inplace(float* vals, int n, float mx) {
    float sm = 0.0f;
    int i = 0;
#ifdef __wasm_simd128__
    v128_t vmx = wasm_f32x4_splat(mx);
    v128_t vsm = wasm_f32x4_splat(0.0f);
    for (; i + 4 <= n; i += 4) {
        v128_t e = bp_expf4(wasm_f32x4_sub(wasm_v128_load(vals + i), vmx));
        wasm_v128_store(vals + i, e);
        vsm = wasm_f32x4_add(vsm, e);
    }
    sm = wasm_f32x4_extract_lane(vsm, 0) + wasm_f32x4_extract_lane(vsm, 1)
       + wasm_f32x4_extract_lane(vsm, 2) + wasm_f32x4_extract_lane(vsm, 3);
#endif
    for (; i < n; ++i) {
        float e = bp_expf(vals[i] - mx);
        vals[i] = e;
        sm += e;
    }
    float inv = 1.0f / (sm > 1e-12f ? sm : 1.0f);
    i = 0;
#ifdef __wasm_simd128__
    v128_t vinv = wasm_f32x4_splat(inv);
    for (; i + 4 <= n; i += 4) {
        wasm_v128_store(vals + i, wasm_f32x4_mul(wasm_v128_load(vals + i), vinv));
    }
#endif
    for (; i < n; ++i) vals[i] *= inv;
}

static inline float bp_sigf(float x) {
    if (x >= 0.0f) { float e = bp_expf(-x); return 1.0f / (1.0f + e); }
    float e = bp_expf(x); return e / (1.0f + e);
}
static inline float bp_spf(float x) {
    if (x > 20.0f) return x;
    if (x < -20.0f) return bp_expf(x);
    return bp_logf(1.0f + bp_expf(x));
}
static inline float bp_siluf(float x) { return x * bp_sigf(x); }
static inline float bp_tanhf(float x) {
    if (x > 10.0f) return 1.0f;
    if (x < -10.0f) return -1.0f;
    float e2 = bp_expf(-2.0f * (x >= 0.0f ? x : -x));
    float t = (1.0f - e2) / (1.0f + e2);
    return x >= 0.0f ? t : -t;
}

static inline float bp_fp16_to_f32(uint16_t h) {
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp  = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    union { uint32_t u; float f; } out;
    if (exp == 0) {
        if (mant == 0) { out.u = sign; return out.f; }
        float v = (float)mant * (1.0f / 16777216.0f);
        return sign ? -v : v;
    } else if (exp == 31) {
        out.u = sign | 0x7F800000u | (mant << 13);
        return out.f;
    }
    out.u = sign | ((exp + 112u) << 23) | (mant << 13);
    return out.f;
}

// -----------------------------------------------------------------------------
// Ctrl1 Runtime Specification & Offsets
// -----------------------------------------------------------------------------
typedef struct {
    int32_t game_id, R, C, N, C_in, sym_mode;
    int32_t rel_bins, policy_mode, pol_rank, n_promo;
    int32_t ctrl_type, D, H, d_h, d_ff;
    int32_t L, K, se_r, val_head_mode, val_hid, promo_mode;
    int32_t use_loxo_rel, stem_3x3;
    int32_t total_params;
    int32_t Hs, Da, Da4, dff4, ser4, C_in4, N4;
    float   margin_scale;
    int32_t has_own_head;
} CtrlSpecC;

typedef struct {
    int w_in, b_in;
    int g_a, w_dw5, w_pw, w_qkv, e_rel, loxo_a, loxo_b, w_o;
    int w_se1, b_se1, w_se2, b_se2;
    int g_m, w_gu, w_dn, a_teth, b_mix;
    int alpha_a, alpha_m, g_fin, flq_a, flq_m, kap, sa, sm;
    int wfrom, wto, wbf, wbt;
    int wpol, upol, vpol, vgap, bpol, wpass, wpass_gap, bpass;
    int wval, bval, wmar, bmar, wvh, bvh, wwdl, bwdl;
    int wpromo, bpromo, wpromo_from, wpromo_to;
    int wown, bown;
} CtrlOffC;

static uint8_t   g_wire_buf[BP_MAX_WIRE];
static float     g_params[BP_MAX_PARAMS];
static CtrlSpecC g_sp;
static CtrlOffC  g_off;
static uint16_t  g_rel_lut[BP_MAX_N * BP_MAX_N];
static float     g_dist_lut[BP_MAX_N * BP_MAX_N];

// -----------------------------------------------------------------------------
// Pre-Packed GPU Static Textures (RGBA32F, zero-copy to WebGL2!)
// -----------------------------------------------------------------------------
static float tex_win[BP_MAX_HS * (BP_MAX_CIN4 + 1) * 3 * 4]; // W=(Cin4+1)*3, H=Hs? Simpler: W=Cin4+1, H=D (row=d)
static float tex_dw5[BP_MAX_HS * 25 * 4];                     // W=25, H=Hs (xyz = 3 channels of head h at tap t!)
static float tex_wpw[BP_MAX_HS * BP_MAX_HS * 3 * 4];          // W=Hs*3, H=Hs (for head h_out, col h_in*3+q = W_pw[3*h_out+0..2, 3*h_in+q]!)
static float tex_wqkv[3 * BP_MAX_DA4 * BP_MAX_HS * 4 * 4];    // Wait: let's size precisely!
// Let's keep texture layouts crystal-clear and compact:
//   0: tex_win   : W = Cin4 + 1, H = D        (col 0..Cin4-1 = W_in[d, 4c..+3], col Cin4 = (b_in[d], 0, 0, 0))
//   1: tex_dw5   : W = 25,       H = Hs       (pixel (tap, h) = (w_dw5[3h+0, tap], w_dw5[3h+1, tap], w_dw5[3h+2, tap], 0))
//   2: tex_wpw   : W = Hs * 3,   H = Hs       (pixel (h_in*3 + q, h_out) = (W_pw[3*h_out+0, 3*h_in+q], W_pw[3*h_out+1, ...], W_pw[3*h_out+2, ...], 0))
//   3: tex_wqkv  : W = Hs * 4,   H = 3*Da4    (pixel (h_in*4 + q4, r4) = wait: even cleaner -> W = Hs, H = 3*Da! pixel (h_in, row) = vec3 W_qkv[row, 3*h_in + 0..2]!)
//      WAIT: W=Hs (<=48), H=3*Da (<=288) -> 48*288*4 = 55,296 floats (221 KB)!! SO CLEAN!
//   4: tex_wo    : W = Da4 * 3,  H = Hs       (pixel (a4*3 + q, h_out) = vec4 W_o[3*h_out+q, 4*a4..+3]!) -> 24*3*48*4 = 13,824 floats!
//   5: tex_rel   : W = N4,       H = H * N    (if !loxo: precomputed E_rel[h, rel_lut[i,j]]; if loxo: dist_lut[i,j] in H=N!)
//   6: tex_loxo  : W = H,        H = 1        ((eta_h, delta_h, 0, 0))
//   7: tex_se1   : W = Hs * 2,   H = se_r     (col 0..Hs-1 = W_se1_mean[r, 3h..+2], col Hs..2Hs-1 = W_se1_std[r, 3h..+2], plus b_se1 in col 2*Hs!)
//   8: tex_se2   : W = ser4 + 1, H = 2 * D    (col 0..ser4-1 = W_se2[row, 4r..+3], col ser4 = b_se2[row])
//   9: tex_wgu   : W = Hs,       H = 2 * d_ff (pixel (h_in, row) = vec3 W_gu[row, 3*h_in + 0..2]!) -> 48*768*4 = 147,456 floats!
//  10: tex_wdn   : W = dff4 * 3, H = Hs       (pixel (j4*3 + q, h_out) = vec4 W_dn[3*h_out+q, 4*j4..+3]!) -> 96*3*48*4 = 55,296 floats!
//  11: tex_sched : W = Hs,       H = 4*K + 5  (rows 0..K-1: flq_a/alpha_a.xyz, rows K..2K-1: flq_m/alpha_m.xyz,
//                                              row 2K: g_a.xyz + c_h, row 2K+1: g_m.xyz, row 2K+2: g_fin.xyz,
//                                              row 2K+3: a_teth.xyz, row 2K+4: b_mix.xyz,
//                                              rows 2K+5..3K+4 col 0: (s_a[k], s_m[k], 0, 0))
//  12: tex_polw  : W = Hs,       H = 48       (Bilinear: 0..15 W_from, 16..31 W_to, 32 w_bf, 33 w_bt, 34..37 W_pr_f, 38..41 W_pr_t;
//                                              PerSite:  0 w_pol, 1..8 U_pol, 9..16 V_pol, 17 w_pass)
//  13: tex_valw  : W = 2*Hs + Cin4 + 1, H = 32 (rows: val/mar OR wdl OR wvh(16)+wwdl(3), plus wpromo(4), vgap(8), wpass_gap(1)!)
//  14: tex_vwdl2 : W = 5,        H = 3        (for val_head_mode==2: W_wdl[3, val_hid<=16] in cols 0..3, col 4 = b_wdl[k])

static float g_tex_win[BP_MAX_D * (BP_MAX_CIN4 + 1) * 4];
static float g_tex_dw5[BP_MAX_HS * 25 * 4];
static float g_tex_wpw[BP_MAX_HS * BP_MAX_HS * 3 * 4];
#ifdef BP_FUSED_TRANSPOSED_W
// Transposed 4-row dense RGBA32F weight buffers (zero wasted .w channel, pure vec4 FMA!)
//   tex_wqkv : W = D, H = 3 * Da4
//   tex_wgu  : W = D, H = 2 * (dff16 * 4)  (zero-padded to dff16*4 for 100% branch-free SwiGLU!)
#define BP_MAX_DFF16 (((BP_MAX_DFF4) + 3) / 4)
static float g_tex_wqkv[3 * BP_MAX_DA4 * BP_MAX_D * 4];
static float g_tex_wgu[2 * (BP_MAX_DFF16 * 4) * BP_MAX_D * 4];
#else
static float g_tex_wqkv[3 * BP_MAX_DA * BP_MAX_HS * 4];
static float g_tex_wgu[2 * BP_MAX_DFF * BP_MAX_HS * 4];
#endif
static float g_tex_wo[BP_MAX_HS * BP_MAX_DA4 * 3 * 4];
#if defined(BP_FUSED_ACTIVE) && BP_FUSED_USE_LOXO
// BoardPack-Fusion-3.1 synthesizes the tiny L1-resident (dr, dc) Loxo2D LUT directly in JS!
static float g_tex_rel[4];
#else
static float g_tex_rel[BP_MAX_H * BP_MAX_N * BP_MAX_N4 * 4];
#endif
static float g_tex_loxo[BP_MAX_H * 4];
static float g_tex_se1[BP_MAX_SER * (2 * BP_MAX_HS + 1) * 4];
static float g_tex_se2[2 * BP_MAX_D * (BP_MAX_SER4 + 1) * 4];
static float g_tex_wdn[BP_MAX_HS * BP_MAX_DFF4 * 3 * 4];
static float g_tex_sched[(3 * BP_MAX_K + 6) * BP_MAX_HS * 4];
static float g_tex_polw[48 * BP_MAX_HS * 4];
static float g_tex_valw[32 * (2 * BP_MAX_HS + BP_MAX_CIN4 + 1) * 4];
static float g_tex_vwdl2[3 * 5 * 4];

// Dynamic Batch I/O Buffers
static uint8_t g_batch_planes_u8[BP_MAX_B * BP_MAX_CIN * BP_MAX_N];
static float   g_gpu_planes[BP_MAX_B * BP_MAX_CIN4 * BP_MAX_N * 4];
#if defined(BP_FUSED_ACTIVE) && BP_FUSED_POL_MODE != 2
static float   g_gpu_readback[BP_MAX_B * (BP_MAX_N4 + 1) * 4];
#else
static float   g_gpu_readback[BP_MAX_B * 64 * 12 * 4]; // covers both PerSite & Chess Bilinear (12*64*B*4)
#endif

// Unpacked neural outputs consumed by MCTS & JS parity verifier
static float g_batch_val[BP_MAX_B];
static float g_batch_mar[BP_MAX_B];
static float g_batch_logits[BP_MAX_B * (BP_MAX_N + 1)];          // PerSite / PerSitePass (Go, Hex, Tak, etc.)
static float g_batch_own[BP_MAX_N];                              // Single-board live neural ownership [-1, +1] (b==0)
#if defined(BP_FUSED_ACTIVE) && BP_FUSED_POL_MODE != 2
static float g_batch_qf[4];
static float g_batch_kt[4];
static float g_batch_bf[4];
static float g_batch_bt[4];
static float g_batch_promo[4];
#else
static float g_batch_qf[BP_MAX_B * 64 * BP_MAX_PRANK];           // Bilinear Chess
static float g_batch_kt[BP_MAX_B * 64 * BP_MAX_PRANK];           // Bilinear Chess
static float g_batch_bf[BP_MAX_B * 64];                          // Bilinear Chess
static float g_batch_bt[BP_MAX_B * 64];                          // Bilinear Chess
static float g_batch_promo[BP_MAX_B * 2 * 64 * BP_MAX_PROMO];    // Site-conditioned Chess promo
#endif

// -----------------------------------------------------------------------------
// Geometry LUTs (bit-identical to ctrl_spec.h)
// -----------------------------------------------------------------------------
static int ctrl_rel_bin(int sym_mode, int R, int C, int ri, int ci, int rj, int cj) {
    int dr = ri - rj, dc = ci - cj;
    if (sym_mode == 0) {
        int adr = dr < 0 ? -dr : dr, adc = dc < 0 ? -dc : dc;
        int a = adr < adc ? adr : adc, b = adr < adc ? adc : adr;
        return ((a * (2 * R - 1 - a)) >> 1) + b;
    } else if (sym_mode == 1) {
        int sdr = dr, sdc = dc;
        if (sdr < 0 || (sdr == 0 && sdc < 0)) { sdr = -sdr; sdc = -sdc; }
        if (sdr == 0) return sdc;
        return C + (sdr - 1) * (2 * C - 1) + (sdc + C - 1);
    } else {
        int adc = dc < 0 ? -dc : dc;
        return (dr + (R - 1)) * C + adc;
    }
}

static void ctrl_build_luts(void) {
    int R = g_sp.R, C = g_sp.C, N = g_sp.N, sym = g_sp.sym_mode;
    for (int i = 0; i < N; ++i) {
        int ri = i / C, ci = i % C;
        for (int j = 0; j < N; ++j) {
            int rj = j / C, cj = j % C;
            g_rel_lut[i * N + j] = (uint16_t)ctrl_rel_bin(sym, R, C, ri, ci, rj, cj);
            int dr = ri - rj, dc = ci - cj;
            if (dr == 0 && dc == 0) g_dist_lut[i * N + j] = 0.0f;
            else if (sym == 1) g_dist_lut[i * N + j] = bp_sqrtf((float)(dr*dr + dc*dc + dr*dc));
            else g_dist_lut[i * N + j] = bp_sqrtf((float)(dr*dr + dc*dc));
        }
    }
}

// -----------------------------------------------------------------------------
// Unpack Native Per-Row INT8 + FP16-scale + FP16-1D Wire Format -> g_params[]
// -----------------------------------------------------------------------------
static int ctrl_build_layout_and_unpack(int wire_len) {
    if (wire_len < 80) return -1;
    const uint32_t* h32 = (const uint32_t*)g_wire_buf;
    const float*    hf  = (const float*)g_wire_buf;
    bp_zero(&g_sp, sizeof(g_sp));
    g_sp.game_id     = (int32_t)h32[0];
    g_sp.R           = (int32_t)h32[1];
    g_sp.C           = (int32_t)h32[2];
    g_sp.N           = g_sp.R * g_sp.C;
    g_sp.C_in        = (int32_t)h32[3];
    g_sp.sym_mode    = (int32_t)h32[4];
    g_sp.rel_bins    = (int32_t)h32[5];
    g_sp.policy_mode = (int32_t)h32[6];
    g_sp.pol_rank    = (int32_t)h32[7];
    g_sp.n_promo     = (int32_t)h32[8];
    g_sp.ctrl_type   = (int32_t)h32[9];
    g_sp.D           = (int32_t)h32[10];
    g_sp.H           = (int32_t)h32[11];
    g_sp.d_h         = (int32_t)h32[12];
    g_sp.d_ff        = (int32_t)h32[13];
    uint32_t pk      = h32[14];
    g_sp.L           = (int32_t)(pk & 0xFFu);
    g_sp.K           = (int32_t)((pk >> 8) & 0xFFu);
    g_sp.se_r        = (int32_t)((pk >> 16) & 0xFFu);
    g_sp.val_head_mode = (int32_t)((pk >> 24) & 0x3u);
    g_sp.promo_mode    = (int32_t)((pk >> 26) & 0x3u);
    g_sp.use_loxo_rel  = (int32_t)((pk >> 28) & 0x1u);
    g_sp.stem_3x3      = (int32_t)((pk >> 29) & 0x1u);
    g_sp.has_own_head  = (int32_t)((pk >> 30) & 0x1u);
    g_sp.margin_scale  = hf[15];
    g_sp.val_hid       = (int32_t)h32[16];
    g_sp.total_params  = (int32_t)h32[17];
    uint32_t n_fp16    = h32[18];
    uint32_t n_int8    = h32[19];

    if (wire_len < 80 || wire_len > BP_MAX_WIRE) return -1;
    if (g_sp.L != 1 || (g_sp.ctrl_type != 13 && g_sp.ctrl_type != 12 && g_sp.ctrl_type != 7)) return -2;
    if (g_sp.stem_3x3 != 0) return -2;
    if (g_sp.R <= 0 || g_sp.C <= 0 || g_sp.N <= 0 || g_sp.N != g_sp.R * g_sp.C || g_sp.N > BP_MAX_N) return -3;
    if (g_sp.C_in <= 0 || g_sp.C_in > BP_MAX_CIN) return -3;
    if (g_sp.D <= 0 || g_sp.D % 3 != 0 || g_sp.D > BP_MAX_D) return -3;
    if (g_sp.H <= 0 || g_sp.H > BP_MAX_H || g_sp.d_h <= 0 || g_sp.d_h > BP_MAX_DH) return -3;
    if (g_sp.H * g_sp.d_h > BP_MAX_DA || g_sp.d_ff <= 0 || g_sp.d_ff > BP_MAX_DFF) return -3;
    if (g_sp.se_r <= 0 || g_sp.se_r > BP_MAX_SER || g_sp.K <= 0 || g_sp.K > BP_MAX_K) return -3;
    if (g_sp.val_head_mode == 2 && (g_sp.val_hid <= 0 || g_sp.val_hid > BP_MAX_VAL_HID)) return -3;
    if (g_sp.n_promo < 0 || g_sp.n_promo > BP_MAX_PROMO) return -3;
    if (g_sp.pol_rank < 0 || g_sp.pol_rank > (g_sp.policy_mode == 2 ? BP_MAX_PRANK : 8)) return -3;
    if (g_sp.total_params <= 0 || g_sp.total_params > BP_MAX_PARAMS) return -3;
    if (n_fp16 > (uint32_t)BP_MAX_PARAMS || n_int8 > (uint32_t)BP_MAX_PARAMS) return -4;
    if (80u + n_fp16 * 2u + n_int8 > (uint32_t)wire_len) return -4;

    g_sp.Hs    = g_sp.D / 3;
    g_sp.Da    = g_sp.H * g_sp.d_h;
    g_sp.Da4   = (g_sp.Da + 3) / 4;
    g_sp.dff4  = (g_sp.d_ff + 3) / 4;
    g_sp.ser4  = (g_sp.se_r + 3) / 4;
    g_sp.C_in4 = (g_sp.C_in + 3) / 4;
    g_sp.N4    = (g_sp.N + 3) / 4;

    // Decode shuffled FP16 stream -> temp array & point to INT8 stream
    static uint16_t fp16_tmp[BP_MAX_PARAMS];
    const uint8_t* fp16_lo = g_wire_buf + 80;
    const uint8_t* fp16_hi = fp16_lo + n_fp16;
    for (uint32_t i = 0; i < n_fp16; ++i) {
        fp16_tmp[i] = (uint16_t)fp16_lo[i] | ((uint16_t)fp16_hi[i] << 8);
    }
    const int8_t* i8_src = (const int8_t*)(g_wire_buf + 80 + n_fp16 * 2u);

    int cur = 0;
    uint32_t fi = 0, qi = 0;
    #define UNPACK_FP16(dst_off, n_el) do { \
        dst_off = cur; \
        for (int _i = 0; _i < (n_el); ++_i) g_params[cur++] = bp_fp16_to_f32(fp16_tmp[fi++]); \
    } while (0)
    #define UNPACK_VEC_I8(dst_off, n_el) do { \
        dst_off = cur; \
        float _sc = bp_fp16_to_f32(fp16_tmp[fi++]); \
        for (int _i = 0; _i < (n_el); ++_i) g_params[cur++] = (float)i8_src[qi++] * _sc; \
    } while (0)
    #define UNPACK_MAT(dst_off, Rr, Cc) do { \
        dst_off = cur; \
        if ((Rr) > 1 && (Cc) >= 4) { \
            for (int _r = 0; _r < (Rr); ++_r) { \
                float _sc = bp_fp16_to_f32(fp16_tmp[fi++]); \
                for (int _c = 0; _c < (Cc); ++_c) g_params[cur++] = (float)i8_src[qi++] * _sc; \
            } \
        } else { \
            float _sc = bp_fp16_to_f32(fp16_tmp[fi++]); \
            int _tot = (Rr) * (Cc); \
            for (int _i = 0; _i < _tot; ++_i) g_params[cur++] = (float)i8_src[qi++] * _sc; \
        } \
    } while (0)

    int D = g_sp.D, Da = g_sp.Da, Hs = g_sp.Hs, K = g_sp.K;
    int fd = 2 * D + g_sp.C_in;

    // 1. Stem (1x1 for all hybrid/poincare/mobius)
    UNPACK_MAT(g_off.w_in, D, g_sp.C_in);
    UNPACK_FP16(g_off.b_in, D);

    // 2. Single weight-tied block (L=1)
    UNPACK_FP16(g_off.g_a, D);
    UNPACK_MAT(g_off.w_dw5, D, 25);
    UNPACK_MAT(g_off.w_pw, D, D);
    UNPACK_MAT(g_off.w_qkv, 3 * Da, D);
    if (g_sp.use_loxo_rel) {
        g_off.e_rel = -1;
        UNPACK_FP16(g_off.loxo_a, g_sp.H);
        UNPACK_FP16(g_off.loxo_b, g_sp.H);
    } else {
        UNPACK_MAT(g_off.e_rel, g_sp.H, g_sp.rel_bins);
        g_off.loxo_a = g_off.loxo_b = -1;
    }
    UNPACK_MAT(g_off.w_o, D, Da);
    UNPACK_MAT(g_off.w_se1, g_sp.se_r, 2 * D);
    UNPACK_FP16(g_off.b_se1, g_sp.se_r);
    UNPACK_MAT(g_off.w_se2, 2 * D, g_sp.se_r);
    UNPACK_FP16(g_off.b_se2, 2 * D);
    UNPACK_FP16(g_off.g_m, D);
    UNPACK_MAT(g_off.w_gu, 2 * g_sp.d_ff, D);
    UNPACK_MAT(g_off.w_dn, D, g_sp.d_ff);
    if (g_sp.ctrl_type == 12) {
        UNPACK_FP16(g_off.a_teth, D);
        UNPACK_FP16(g_off.b_mix, D);
    } else {
        g_off.a_teth = g_off.b_mix = -1;
    }

    // 3. Per-tick schedules
    g_off.alpha_a = g_off.alpha_m = g_off.g_fin = -1;
    g_off.flq_a = g_off.flq_m = g_off.kap = g_off.sa = g_off.sm = -1;
    if (g_sp.ctrl_type == 7) {
        UNPACK_FP16(g_off.alpha_a, K * D);
        UNPACK_FP16(g_off.alpha_m, K * D);
        UNPACK_FP16(g_off.g_fin, D);
    } else {
        UNPACK_FP16(g_off.flq_a, K * D);
        UNPACK_FP16(g_off.flq_m, K * D);
        UNPACK_FP16(g_off.g_fin, D);
        if (g_sp.ctrl_type == 13) {
            UNPACK_FP16(g_off.kap, Hs);
            UNPACK_FP16(g_off.sa, K);
            UNPACK_FP16(g_off.sm, K);
        }
    }

    // 4. Policy readout
    if (g_sp.policy_mode == 2) {
        UNPACK_MAT(g_off.wfrom, g_sp.pol_rank, D);
        UNPACK_MAT(g_off.wto, g_sp.pol_rank, D);
        UNPACK_VEC_I8(g_off.wbf, D);
        UNPACK_VEC_I8(g_off.wbt, D);
    } else {
        UNPACK_VEC_I8(g_off.wpol, D);
        UNPACK_MAT(g_off.upol, g_sp.pol_rank, D);
        UNPACK_MAT(g_off.vpol, g_sp.pol_rank, D);
        UNPACK_VEC_I8(g_off.vgap, g_sp.pol_rank * g_sp.C_in);
        UNPACK_VEC_I8(g_off.bpol, 1);
        if (g_sp.policy_mode == 1) {
            UNPACK_VEC_I8(g_off.wpass, D);
            UNPACK_VEC_I8(g_off.wpass_gap, g_sp.C_in);
            UNPACK_VEC_I8(g_off.bpass, 1);
        }
    }

    // 5. Value readout
    if (g_sp.val_head_mode == 0) {
        int tmp_off;
        g_off.wval = cur;
        UNPACK_VEC_I8(tmp_off, D);
        UNPACK_VEC_I8(tmp_off, D);
        UNPACK_VEC_I8(tmp_off, g_sp.C_in);
        UNPACK_VEC_I8(g_off.bval, 1);
        g_off.wmar = cur;
        UNPACK_VEC_I8(tmp_off, D);
        UNPACK_VEC_I8(tmp_off, D);
        UNPACK_VEC_I8(tmp_off, g_sp.C_in);
        UNPACK_VEC_I8(g_off.bmar, 1);
    } else if (g_sp.val_head_mode == 1) {
        UNPACK_MAT(g_off.wwdl, 3, fd);
        UNPACK_VEC_I8(g_off.bwdl, 3);
    } else {
        UNPACK_MAT(g_off.wvh, g_sp.val_hid, fd);
        UNPACK_VEC_I8(g_off.bvh, g_sp.val_hid);
        UNPACK_MAT(g_off.wwdl, 3, g_sp.val_hid);
        UNPACK_VEC_I8(g_off.bwdl, 3);
    }

    // 6. Promotion readout (Chess)
    if (g_sp.n_promo > 0) {
        UNPACK_MAT(g_off.wpromo, g_sp.n_promo, fd);
        UNPACK_VEC_I8(g_off.bpromo, g_sp.n_promo);
        if (g_sp.promo_mode == 1) {
            UNPACK_MAT(g_off.wpromo_from, g_sp.n_promo, D);
            UNPACK_MAT(g_off.wpromo_to, g_sp.n_promo, D);
        }
    }

    // 7. Optional per-site neural ownership head (flags bit 4 / pk bit 30)
    g_off.wown = g_off.bown = -1;
    if (g_sp.has_own_head) {
        UNPACK_VEC_I8(g_off.wown, D);
        UNPACK_VEC_I8(g_off.bown, 1);
    }

    #undef UNPACK_FP16
    #undef UNPACK_VEC_I8
    #undef UNPACK_MAT

    if (cur != g_sp.total_params || fi != n_fp16 || qi != n_int8) return -5;
    return cur;
}

// -----------------------------------------------------------------------------
// Pack Precomputed Static Textures for WebGL2 GPU
// -----------------------------------------------------------------------------
static void ctrl_pack_gpu_textures(void) {
    const float* P = g_params;
    int D = g_sp.D, Hs = g_sp.Hs, H = g_sp.H, Da = g_sp.Da, Da4 = g_sp.Da4;
    int dff = g_sp.d_ff, dff4 = g_sp.dff4, ser = g_sp.se_r, ser4 = g_sp.ser4;
    int Cin = g_sp.C_in, Cin4 = g_sp.C_in4, N = g_sp.N, N4 = g_sp.N4, K = g_sp.K;
    int fd = 2 * D + Cin;

    // 0: tex_win (W = Cin4 + 1, H = D)
    int w_win = Cin4 + 1;
    bp_zero(g_tex_win, (size_t)(D * w_win * 4) * 4);
    for (int d = 0; d < D; ++d) {
        float* row = &g_tex_win[d * w_win * 4];
        for (int c = 0; c < Cin; ++c) row[c] = P[g_off.w_in + d * Cin + c];
        row[Cin4 * 4] = P[g_off.b_in + d];
    }

    // 1: tex_dw5 (W = 25, H = Hs)
    bp_zero(g_tex_dw5, (size_t)(Hs * 25 * 4) * 4);
    for (int h = 0; h < Hs; ++h) {
        for (int t = 0; t < 25; ++t) {
            float* dst = &g_tex_dw5[(h * 25 + t) * 4];
            dst[0] = P[g_off.w_dw5 + (h * 3 + 0) * 25 + t];
            dst[1] = P[g_off.w_dw5 + (h * 3 + 1) * 25 + t];
            dst[2] = P[g_off.w_dw5 + (h * 3 + 2) * 25 + t];
        }
    }

    // 2: tex_wpw (W = Hs * 3, H = Hs)
    bp_zero(g_tex_wpw, (size_t)(Hs * Hs * 3 * 4) * 4);
    for (int ho = 0; ho < Hs; ++ho) {
        for (int hi = 0; hi < Hs; ++hi) {
            for (int q = 0; q < 3; ++q) {
                float* dst = &g_tex_wpw[(ho * (Hs * 3) + hi * 3 + q) * 4];
                dst[0] = P[g_off.w_pw + (ho * 3 + 0) * D + hi * 3 + q];
                dst[1] = P[g_off.w_pw + (ho * 3 + 1) * D + hi * 3 + q];
                dst[2] = P[g_off.w_pw + (ho * 3 + 2) * D + hi * 3 + q];
            }
        }
    }

    // 3: tex_wqkv
#ifdef BP_FUSED_TRANSPOSED_W
    // Transposed 4-row dense RGBA32F: W = D, H = 3 * Da4 (rows 0..Da4-1=Q, Da4..2Da4-1=K, 2Da4..3Da4-1=V)
    bp_zero(g_tex_wqkv, (size_t)(3 * Da4 * D * 4) * 4);
    for (int part = 0; part < 3; ++part) {
        for (int a4 = 0; a4 < Da4; ++a4) {
            int row_y = part * Da4 + a4;
            for (int d = 0; d < D; ++d) {
                float* dst = &g_tex_wqkv[(row_y * D + d) * 4];
                for (int t = 0; t < 4; ++t) {
                    int a = a4 * 4 + t;
                    dst[t] = (a < Da) ? P[g_off.w_qkv + (part * Da + a) * D + d] : 0.0f;
                }
            }
        }
    }
#else
    bp_zero(g_tex_wqkv, (size_t)(3 * Da * Hs * 4) * 4);
    for (int r = 0; r < 3 * Da; ++r) {
        for (int hi = 0; hi < Hs; ++hi) {
            float* dst = &g_tex_wqkv[(r * Hs + hi) * 4];
            dst[0] = P[g_off.w_qkv + r * D + hi * 3 + 0];
            dst[1] = P[g_off.w_qkv + r * D + hi * 3 + 1];
            dst[2] = P[g_off.w_qkv + r * D + hi * 3 + 2];
        }
    }
#endif

    // 4: tex_wo (W = Da4 * 3, H = Hs)
    bp_zero(g_tex_wo, (size_t)(Hs * Da4 * 3 * 4) * 4);
    for (int ho = 0; ho < Hs; ++ho) {
        for (int a4 = 0; a4 < Da4; ++a4) {
            for (int q = 0; q < 3; ++q) {
                float* dst = &g_tex_wo[(ho * (Da4 * 3) + a4 * 3 + q) * 4];
                for (int k = 0; k < 4; ++k) {
                    int a = a4 * 4 + k;
                    dst[k] = (a < Da) ? P[g_off.w_o + (ho * 3 + q) * Da + a] : 0.0f;
                }
            }
        }
    }

    // 5 & 6: tex_rel & tex_loxo
    if (g_sp.use_loxo_rel) {
#if !defined(BP_FUSED_ACTIVE) || !BP_FUSED_USE_LOXO
        bp_zero(g_tex_rel, (size_t)(N * N4 * 4) * 4);
        for (int i = 0; i < N; ++i) {
            float* row = &g_tex_rel[i * N4 * 4];
            for (int j = 0; j < N; ++j) row[j] = g_dist_lut[i * N + j];
        }
#else
        (void)N; (void)N4;
#endif
        bp_zero(g_tex_loxo, (size_t)(H * 4) * 4);
        for (int h = 0; h < H; ++h) {
            g_tex_loxo[h * 4 + 0] = bp_spf(P[g_off.loxo_a + h]);
            g_tex_loxo[h * 4 + 1] = bp_spf(P[g_off.loxo_b + h]);
        }
    } else {
#if !defined(BP_FUSED_ACTIVE) || !BP_FUSED_USE_LOXO
        bp_zero(g_tex_rel, (size_t)(H * N * N4 * 4) * 4);
        for (int h = 0; h < H; ++h) {
            const float* er = &P[g_off.e_rel + h * g_sp.rel_bins];
            for (int i = 0; i < N; ++i) {
                float* row = &g_tex_rel[(h * N + i) * N4 * 4];
                for (int j = 0; j < N; ++j) row[j] = er[g_rel_lut[i * N + j]];
            }
        }
#endif
    }

    // 7: tex_se1 (W = 2*Hs + 1, H = se_r)
    int w_se1 = 2 * Hs + 1;
    bp_zero(g_tex_se1, (size_t)(ser * w_se1 * 4) * 4);
    for (int r = 0; r < ser; ++r) {
        const float* wr = &P[g_off.w_se1 + r * 2 * D];
        for (int h = 0; h < Hs; ++h) {
            float* dm = &g_tex_se1[(r * w_se1 + h) * 4];
            float* ds = &g_tex_se1[(r * w_se1 + Hs + h) * 4];
            for (int q = 0; q < 3; ++q) { dm[q] = wr[h*3 + q]; ds[q] = wr[D + h*3 + q]; }
        }
        g_tex_se1[(r * w_se1 + 2 * Hs) * 4] = P[g_off.b_se1 + r];
    }

    // 8: tex_se2 (W = ser4 + 1, H = 2 * D)
    int w_se2 = ser4 + 1;
    bp_zero(g_tex_se2, (size_t)(2 * D * w_se2 * 4) * 4);
    for (int j = 0; j < 2 * D; ++j) {
        float* row = &g_tex_se2[j * w_se2 * 4];
        for (int r = 0; r < ser; ++r) row[r] = P[g_off.w_se2 + j * ser + r];
        row[ser4 * 4] = P[g_off.b_se2 + j];
    }

    // 9: tex_wgu
#ifdef BP_FUSED_TRANSPOSED_W
    // Transposed 4-row dense RGBA32F: W = D, H = 2 * dff4_pad (gate in 0..dff4_pad-1, up in dff4_pad..2*dff4_pad-1)
    {
        int dff4_pad = ((dff4 + 3) / 4) * 4;
        bp_zero(g_tex_wgu, (size_t)(2 * dff4_pad * D * 4) * 4);
        for (int j4 = 0; j4 < dff4; ++j4) {
            for (int d = 0; d < D; ++d) {
                float* dg = &g_tex_wgu[(j4 * D + d) * 4];
                float* du = &g_tex_wgu[((dff4_pad + j4) * D + d) * 4];
                for (int t = 0; t < 4; ++t) {
                    int j = j4 * 4 + t;
                    if (j < dff) {
                        dg[t] = P[g_off.w_gu + j * D + d];
                        du[t] = P[g_off.w_gu + (dff + j) * D + d];
                    }
                }
            }
        }
    }
#else
    bp_zero(g_tex_wgu, (size_t)(2 * dff * Hs * 4) * 4);
    for (int r = 0; r < 2 * dff; ++r) {
        for (int hi = 0; hi < Hs; ++hi) {
            float* dst = &g_tex_wgu[(r * Hs + hi) * 4];
            dst[0] = P[g_off.w_gu + r * D + hi * 3 + 0];
            dst[1] = P[g_off.w_gu + r * D + hi * 3 + 1];
            dst[2] = P[g_off.w_gu + r * D + hi * 3 + 2];
        }
    }
#endif

    // 10: tex_wdn (W = dff4 * 3, H = Hs)
    bp_zero(g_tex_wdn, (size_t)(Hs * dff4 * 3 * 4) * 4);
    for (int ho = 0; ho < Hs; ++ho) {
        for (int j4 = 0; j4 < dff4; ++j4) {
            for (int q = 0; q < 3; ++q) {
                float* dst = &g_tex_wdn[(ho * (dff4 * 3) + j4 * 3 + q) * 4];
                for (int t = 0; t < 4; ++t) {
                    int j = j4 * 4 + t;
                    dst[t] = (j < dff) ? P[g_off.w_dn + (ho * 3 + q) * dff + j] : 0.0f;
                }
            }
        }
    }

    // 11: tex_sched (W = Hs, H = 3*K + 6)
    int h_sch = 3 * K + 6;
    bp_zero(g_tex_sched, (size_t)(h_sch * Hs * 4) * 4);
    for (int k = 0; k < K; ++k) {
        const float* fa = (g_sp.ctrl_type == 7) ? &P[g_off.alpha_a + k*D] : &P[g_off.flq_a + k*D];
        const float* fm = (g_sp.ctrl_type == 7) ? &P[g_off.alpha_m + k*D] : &P[g_off.flq_m + k*D];
        for (int h = 0; h < Hs; ++h) {
            float* da = &g_tex_sched[(k * Hs + h) * 4];
            float* dm = &g_tex_sched[((K + k) * Hs + h) * 4];
            for (int q = 0; q < 3; ++q) { da[q] = fa[h*3 + q]; dm[q] = fm[h*3 + q]; }
        }
        float sak = (g_sp.ctrl_type == 13) ? P[g_off.sa + k] : 1.0f;
        float smk = (g_sp.ctrl_type == 13) ? P[g_off.sm + k] : 1.0f;
        g_tex_sched[((2 * K + 5 + k) * Hs + 0) * 4 + 0] = sak;
        g_tex_sched[((2 * K + 5 + k) * Hs + 0) * 4 + 1] = smk;
    }
    for (int h = 0; h < Hs; ++h) {
        float* r0 = &g_tex_sched[((2 * K + 0) * Hs + h) * 4];
        float* r1 = &g_tex_sched[((2 * K + 1) * Hs + h) * 4];
        float* r2 = &g_tex_sched[((2 * K + 2) * Hs + h) * 4];
        for (int q = 0; q < 3; ++q) {
            r0[q] = P[g_off.g_a + h*3 + q];
            r1[q] = P[g_off.g_m + h*3 + q];
            r2[q] = P[g_off.g_fin + h*3 + q];
        }
        r0[3] = (g_sp.ctrl_type == 13) ? (POINCARE_CMAX * bp_sigf(P[g_off.kap + h])) : 0.0f;
        if (g_sp.ctrl_type == 12) {
            float* r3 = &g_tex_sched[((2 * K + 3) * Hs + h) * 4];
            float* r4 = &g_tex_sched[((2 * K + 4) * Hs + h) * 4];
            for (int q = 0; q < 3; ++q) {
                r3[q] = P[g_off.a_teth + h*3 + q];
                r4[q] = P[g_off.b_mix + h*3 + q];
            }
        }
    }

    // 12: tex_polw (W = Hs, H = 48)
    bp_zero(g_tex_polw, (size_t)(48 * Hs * 4) * 4);
    #define PACK_POL_ROW(row_idx, src_ptr) do { \
        for (int _h = 0; _h < Hs; ++_h) { \
            float* _d = &g_tex_polw[((row_idx) * Hs + _h) * 4]; \
            _d[0] = (src_ptr)[_h*3 + 0]; _d[1] = (src_ptr)[_h*3 + 1]; _d[2] = (src_ptr)[_h*3 + 2]; \
        } \
    } while (0)
    if (g_sp.policy_mode == 2) {
        for (int r = 0; r < g_sp.pol_rank; ++r) {
            PACK_POL_ROW(r,      &P[g_off.wfrom + r * D]);
            PACK_POL_ROW(16 + r, &P[g_off.wto   + r * D]);
        }
        PACK_POL_ROW(32, &P[g_off.wbf]);
        PACK_POL_ROW(33, &P[g_off.wbt]);
        if (g_sp.n_promo > 0 && g_sp.promo_mode == 1) {
            for (int pr = 0; pr < g_sp.n_promo; ++pr) {
                PACK_POL_ROW(34 + pr, &P[g_off.wpromo_from + pr * D]);
                PACK_POL_ROW(38 + pr, &P[g_off.wpromo_to   + pr * D]);
            }
        }
    } else {
        PACK_POL_ROW(0, &P[g_off.wpol]);
        for (int r = 0; r < g_sp.pol_rank; ++r) {
            PACK_POL_ROW(1 + r, &P[g_off.upol + r * D]);
            PACK_POL_ROW(9 + r, &P[g_off.vpol + r * D]);
        }
        if (g_sp.policy_mode == 1) {
            PACK_POL_ROW(17, &P[g_off.wpass]);
            g_tex_polw[(18 * Hs + 0) * 4 + 0] = P[g_off.bpol];
            g_tex_polw[(18 * Hs + 0) * 4 + 1] = P[g_off.bpass];
        } else {
            g_tex_polw[(18 * Hs + 0) * 4 + 0] = P[g_off.bpol];
        }
    }
    #undef PACK_POL_ROW

    // 13: tex_valw (W = 2*Hs + Cin4 + 1, H = 32)
    // Rows 0..15: val/mar (mode 0: row0=wval, row1=wmar), WDL3A (mode 1: rows 0..2), WDL3B (mode 2: wvh rows 0..val_hid-1)
    // Rows 16..19: wpromo[0..3] (Chess)
    // Rows 20..27: vgap[0..7] (Go9/Hex: gap weights in cols 2*Hs..2*Hs+Cin4-1)
    // Row 28: wpass_gap (Go9: gap weights in cols 2*Hs..2*Hs+Cin4-1)
    int w_vw = 2 * Hs + Cin4 + 1;
    bp_zero(g_tex_valw, (size_t)(32 * w_vw * 4) * 4);
    #define PACK_FEAT_ROW(ridx, wptr, bias_val) do { \
        for (int _h = 0; _h < Hs; ++_h) { \
            float* _dm = &g_tex_valw[((ridx) * w_vw + _h) * 4]; \
            float* _ds = &g_tex_valw[((ridx) * w_vw + Hs + _h) * 4]; \
            for (int _q = 0; _q < 3; ++_q) { _dm[_q] = (wptr)[_h*3 + _q]; _ds[_q] = (wptr)[D + _h*3 + _q]; } \
        } \
        float* _dg = &g_tex_valw[((ridx) * w_vw + 2 * Hs) * 4]; \
        for (int _c = 0; _c < Cin; ++_c) _dg[_c] = (wptr)[2 * D + _c]; \
        g_tex_valw[((ridx) * w_vw + 2 * Hs + Cin4) * 4] = (bias_val); \
    } while (0)

    if (g_sp.val_head_mode == 0) {
        PACK_FEAT_ROW(0, &P[g_off.wval], P[g_off.bval]);
        PACK_FEAT_ROW(1, &P[g_off.wmar], P[g_off.bmar]);
    } else if (g_sp.val_head_mode == 1) {
        for (int k = 0; k < 3; ++k) PACK_FEAT_ROW(k, &P[g_off.wwdl + k * fd], P[g_off.bwdl + k]);
    } else {
        for (int j = 0; j < g_sp.val_hid; ++j) PACK_FEAT_ROW(j, &P[g_off.wvh + j * fd], P[g_off.bvh + j]);
        bp_zero(g_tex_vwdl2, sizeof(g_tex_vwdl2));
        for (int k = 0; k < 3; ++k) {
            float* row = &g_tex_vwdl2[k * 5 * 4];
            for (int j = 0; j < g_sp.val_hid; ++j) row[j] = P[g_off.wwdl + k * g_sp.val_hid + j];
            row[16] = P[g_off.bwdl + k];
        }
    }
    if (g_sp.n_promo > 0) {
        for (int pr = 0; pr < g_sp.n_promo; ++pr) {
            PACK_FEAT_ROW(16 + pr, &P[g_off.wpromo + pr * fd], P[g_off.bpromo + pr]);
        }
    }
    if (g_sp.policy_mode != 2) {
        for (int r = 0; r < g_sp.pol_rank; ++r) {
            float* dg = &g_tex_valw[((20 + r) * w_vw + 2 * Hs) * 4];
            for (int c = 0; c < Cin; ++c) dg[c] = P[g_off.vgap + r * Cin + c];
        }
        if (g_sp.policy_mode == 1) {
            float* dg = &g_tex_valw[(28 * w_vw + 2 * Hs) * 4];
            for (int c = 0; c < Cin; ++c) dg[c] = P[g_off.wpass_gap + c];
        }
    }
    #undef PACK_FEAT_ROW
}

// -----------------------------------------------------------------------------
// Fused L1-Hot Single-Leaf & Batch Plane Packer (u8 [B, C_in, N] -> GPU RGBA32F)
// Specialized with compile-time geometry & WASM SIMD128 when BP_FUSED_ACTIVE=1!
// -----------------------------------------------------------------------------
static inline void ctrl_pack_one_plane_gpu(int b) {
#ifdef BP_FUSED_ACTIVE
    const int N = BP_FUSED_N, Cin = BP_FUSED_CIN, Cin4 = BP_FUSED_CIN4;
#else
    const int N = g_sp.N, Cin = g_sp.C_in, Cin4 = g_sp.C_in4;
#endif
    const uint8_t* pb = &g_batch_planes_u8[b * Cin * N];
    for (int c4 = 0; c4 < Cin4; ++c4) {
        float* dst = &g_gpu_planes[(b * Cin4 + c4) * N * 4];
        const int c0 = c4 * 4;
        const uint8_t* p0 = pb + (c0 + 0) * N;
        const uint8_t* p1 = (c0 + 1 < Cin) ? (pb + (c0 + 1) * N) : (const uint8_t*)0;
        const uint8_t* p2 = (c0 + 2 < Cin) ? (pb + (c0 + 2) * N) : (const uint8_t*)0;
        const uint8_t* p3 = (c0 + 3 < Cin) ? (pb + (c0 + 3) * N) : (const uint8_t*)0;
        if (p3) {
            for (int sq = 0; sq < N; ++sq) {
#ifdef __wasm_simd128__
                v128_t v = wasm_f32x4_make((float)p0[sq], (float)p1[sq], (float)p2[sq], (float)p3[sq]);
                wasm_v128_store(dst + sq * 4, v);
#else
                dst[sq * 4 + 0] = (float)p0[sq];
                dst[sq * 4 + 1] = (float)p1[sq];
                dst[sq * 4 + 2] = (float)p2[sq];
                dst[sq * 4 + 3] = (float)p3[sq];
#endif
            }
        } else {
            for (int sq = 0; sq < N; ++sq) {
                float v0 = (float)p0[sq];
                float v1 = p1 ? (float)p1[sq] : 0.0f;
                float v2 = p2 ? (float)p2[sq] : 0.0f;
#ifdef __wasm_simd128__
                wasm_v128_store(dst + sq * 4, wasm_f32x4_make(v0, v1, v2, 0.0f));
#else
                dst[sq * 4 + 0] = v0;
                dst[sq * 4 + 1] = v1;
                dst[sq * 4 + 2] = v2;
                dst[sq * 4 + 3] = 0.0f;
#endif
            }
        }
    }
}

static void ctrl_pack_batch_planes_gpu(int B) {
    for (int b = 0; b < B; ++b) ctrl_pack_one_plane_gpu(b);
}

// -----------------------------------------------------------------------------
// Exact Pure-WASM FP32 CPU Forward Pass (Bit-Exact Mirror of CtrlReferenceForward)
// -----------------------------------------------------------------------------
static inline void poincare_stem_3(const float z[3], float c, float xo[3]) {
    float z2 = z[0]*z[0] + z[1]*z[1] + z[2]*z[2];
    float sc = 1.0f / bp_sqrtf(1.0f + POINCARE_INVR2 * c * z2);
    xo[0] = sc * z[0]; xo[1] = sc * z[1]; xo[2] = sc * z[2];
}
static inline void poincare_upd_3(const float x[3], const float B[3], float c, float xo[3]) {
    float b2 = B[0]*B[0] + B[1]*B[1] + B[2]*B[2];
    float sc = 1.0f / bp_sqrtf(1.0f + POINCARE_INVR2 * c * b2);
    float v0 = sc*B[0], v1 = sc*B[1], v2 = sc*B[2];
    float x2 = x[0]*x[0] + x[1]*x[1] + x[2]*x[2];
    float id = 1.0f / (1.0f + (POINCARE_DAMP * c) * x2);
    float xt0 = id*x[0], xt1 = id*x[1], xt2 = id*x[2];
    float cxt2 = c * x2 * id * id;
    float cv2  = c * (v0*v0 + v1*v1 + v2*v2);
    float tcxv = 2.0f * c * (xt0*v0 + xt1*v1 + xt2*v2);
    float c1 = 1.0f + tcxv + cv2;
    float c2 = 1.0f - cxt2;
    float iden = 1.0f / (1.0f + tcxv + cxt2 * cv2);
    xo[0] = (c1*xt0 + c2*v0) * iden;
    xo[1] = (c1*xt1 + c2*v1) * iden;
    xo[2] = (c1*xt2 + c2*v2) * iden;
}
static inline void mobius_upd_3(const float s[3], const float B[3], float so[3]) {
    float b2 = B[0]*B[0] + B[1]*B[1] + B[2]*B[2];
    float b  = bp_sqrtf(b2);
    float sig = (b < 1e-4f) ? (0.5f * (1.0f - (1.0f / 12.0f) * b2)) : (bp_tanhf(0.5f * b) / b);
    float px = sig*B[0], py = sig*B[1], pz = sig*B[2];
    float p2 = px*px + py*py + pz*pz;
    float p0 = 1.0f + 0.25f * p2;
    float ps = px*s[0] + py*s[1] + pz*s[2];
    float c1 = p0*p0 - p2, c2 = 2.0f * (ps + p0);
    float iden = 1.0f / ((p0*p0 + p2) + 2.0f * p0 * ps);
    so[0] = (c1*s[0] + c2*px) * iden;
    so[1] = (c1*s[1] + c2*py) * iden;
    so[2] = (c1*s[2] + c2*pz) * iden;
}

static inline float bp_dot(const float* a, const float* b, int n) {
#ifdef __wasm_simd128__
    v128_t acc0 = wasm_f32x4_splat(0.0f);
    v128_t acc1 = wasm_f32x4_splat(0.0f);
    int i = 0;
    for (; i + 8 <= n; i += 8) {
        acc0 = wasm_f32x4_add(acc0, wasm_f32x4_mul(wasm_v128_load(a + i),     wasm_v128_load(b + i)));
        acc1 = wasm_f32x4_add(acc1, wasm_f32x4_mul(wasm_v128_load(a + i + 4), wasm_v128_load(b + i + 4)));
    }
    acc0 = wasm_f32x4_add(acc0, acc1);
    for (; i + 4 <= n; i += 4) {
        acc0 = wasm_f32x4_add(acc0, wasm_f32x4_mul(wasm_v128_load(a + i), wasm_v128_load(b + i)));
    }
    float s = wasm_f32x4_extract_lane(acc0, 0) + wasm_f32x4_extract_lane(acc0, 1)
            + wasm_f32x4_extract_lane(acc0, 2) + wasm_f32x4_extract_lane(acc0, 3);
    for (; i < n; ++i) s += a[i] * b[i];
    return s;
#else
    float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f, s3 = 0.0f;
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        s0 += a[i]*b[i]; s1 += a[i+1]*b[i+1]; s2 += a[i+2]*b[i+2]; s3 += a[i+3]*b[i+3];
    }
    float s = (s0 + s1) + (s2 + s3);
    for (; i < n; ++i) s += a[i]*b[i];
    return s;
#endif
}

static void ctrl_eval_one_cpu(int b) {
    const float* P = g_params;
#ifdef BP_FUSED_ACTIVE
    const int R = BP_FUSED_R, C = BP_FUSED_C, N = BP_FUSED_N, Cin = BP_FUSED_CIN;
    const int D = BP_FUSED_D, Hs = BP_FUSED_HS, H = BP_FUSED_H, dh = BP_FUSED_DH, Da = BP_FUSED_DA;
    const int dff = BP_FUSED_DFF, ser = BP_FUSED_SER, K = BP_FUSED_K;
    const int ctrl_type = BP_FUSED_CTRL_TYPE;
    const int use_loxo = BP_FUSED_USE_LOXO;
    const int pol_mode = BP_FUSED_POL_MODE;
    const int val_mode = BP_FUSED_VAL_MODE;
#else
    const int R = g_sp.R, C = g_sp.C, N = g_sp.N, Cin = g_sp.C_in;
    const int D = g_sp.D, Hs = g_sp.Hs, H = g_sp.H, dh = g_sp.d_h, Da = g_sp.Da;
    const int dff = g_sp.d_ff, ser = g_sp.se_r, K = g_sp.K;
    const int ctrl_type = g_sp.ctrl_type;
    const int use_loxo = g_sp.use_loxo_rel;
    const int pol_mode = g_sp.policy_mode;
    const int val_mode = g_sp.val_head_mode;
#endif
    (void)ctrl_type; (void)use_loxo; (void)pol_mode; (void)val_mode;
    const float invN = 1.0f / (float)N;
    const uint8_t* pb = &g_batch_planes_u8[b * Cin * N];

    static float x[BP_MAX_N * BP_MAX_D];
    static float t0[BP_MAX_N * BP_MAX_D];
    static float u[BP_MAX_N * BP_MAX_D];
    static float tmp[BP_MAX_N * BP_MAX_D];
    static float ysp[BP_MAX_N * BP_MAX_D];
    static float qkv[BP_MAX_N * 3 * BP_MAX_DA];
    static float oraw[BP_MAX_N * BP_MAX_DA];
    static float hact[BP_MAX_N * BP_MAX_DFF];
    static float gap[BP_MAX_CIN];

    // 0. Global average pool of raw input planes
    for (int c = 0; c < Cin; ++c) {
        int sm = 0;
        const uint8_t* pc = pb + c * N;
        for (int sq = 0; sq < N; ++sq) sm += (int)pc[sq];
        gap[c] = (float)sm * invN;
    }

    // 1. 1x1 Stem + manifold projection
    const float* w_in = &P[g_off.w_in];
    const float* b_in = &P[g_off.b_in];
    for (int sq = 0; sq < N; ++sq) {
        float xin[BP_MAX_CIN];
        for (int c = 0; c < Cin; ++c) xin[c] = (float)pb[c * N + sq];
        float* xm = &x[sq * D];
        for (int d = 0; d < D; ++d) xm[d] = b_in[d] + bp_dot(&w_in[d * Cin], xin, Cin);
        if (g_sp.ctrl_type == 13) {
            for (int h = 0; h < Hs; ++h) {
                float ch = POINCARE_CMAX * bp_sigf(P[g_off.kap + h]);
                float xo[3]; poincare_stem_3(xm + h*3, ch, xo);
                xm[h*3+0]=xo[0]; xm[h*3+1]=xo[1]; xm[h*3+2]=xo[2];
            }
        } else if (g_sp.ctrl_type == 12) {
            for (int h = 0; h < Hs; ++h) {
                float z0=xm[h*3], z1=xm[h*3+1], z2=xm[h*3+2];
                float inv = 1.0f / bp_sqrtf(z0*z0 + z1*z1 + z2*z2 + 1e-8f);
                xm[h*3]=z0*inv; xm[h*3+1]=z1*inv; xm[h*3+2]=z2*inv;
            }
            for (int d = 0; d < D; ++d) t0[sq * D + d] = P[g_off.b_mix + d] + P[g_off.a_teth + d] * xm[d];
        }
    }

    // Precompute c_h and loxo eta/delta
    float c_h[BP_MAX_HS], eta_h[BP_MAX_H], del_h[BP_MAX_H];
    if (g_sp.ctrl_type == 13) for (int h = 0; h < Hs; ++h) c_h[h] = POINCARE_CMAX * bp_sigf(P[g_off.kap + h]);
    if (g_sp.use_loxo_rel) for (int h = 0; h < H; ++h) { eta_h[h] = bp_spf(P[g_off.loxo_a + h]); del_h[h] = bp_spf(P[g_off.loxo_b + h]); }

    const float inv_sdh = 1.0f / bp_sqrtf((float)dh);
    const float invD = 1.0f / (float)D;

    // 2. K ticks
    for (int k = 0; k < K; ++k) {
        // 2a. Input scaling / RMSNorm
        const float* ga = &P[g_off.g_a];
        if (g_sp.ctrl_type == 7) {
            for (int sq = 0; sq < N; ++sq) {
                const float* xm = &x[sq * D]; float* um = &u[sq * D];
                float s2 = bp_dot(xm, xm, D);
                float inv = 1.0f / bp_sqrtf(s2 * invD + 1e-6f);
                for (int d = 0; d < D; ++d) um[d] = xm[d] * inv * ga[d];
            }
        } else {
            float sak = (g_sp.ctrl_type == 13) ? P[g_off.sa + k] : 1.0f;
            for (int sq = 0; sq < N; ++sq) {
                const float* xm = &x[sq * D]; float* um = &u[sq * D];
                for (int d = 0; d < D; ++d) um[d] = xm[d] * (sak * ga[d]);
            }
        }

        // 2b. 5x5 DW + PW
        const float* wdw5 = &P[g_off.w_dw5];
        for (int r = 0; r < R; ++r) {
            for (int c = 0; c < C; ++c) {
                float* dst = &tmp[(r * C + c) * D];
                for (int d = 0; d < D; ++d) dst[d] = 0.0f;
                for (int ky = 0; ky < 5; ++ky) {
                    int nr = r + ky - 2; if (nr < 0 || nr >= R) continue;
                    for (int kx = 0; kx < 5; ++kx) {
                        int nc = c + kx - 2; if (nc < 0 || nc >= C) continue;
                        int tap = ky * 5 + kx;
                        const float* src = &u[(nr * C + nc) * D];
                        for (int d = 0; d < D; ++d) dst[d] += wdw5[d * 25 + tap] * src[d];
                    }
                }
            }
        }
        const float* wpw = &P[g_off.w_pw];
        for (int sq = 0; sq < N; ++sq) {
            const float* tm = &tmp[sq * D]; float* ym = &ysp[sq * D];
            for (int d = 0; d < D; ++d) ym[d] = bp_dot(&wpw[d * D], tm, D);
        }

        // 2c. RelPos / 2D-Loxo MHA
        const float* wqkv = &P[g_off.w_qkv];
        for (int sq = 0; sq < N; ++sq) {
            const float* um = &u[sq * D]; float* qm = &qkv[sq * 3 * Da];
            for (int a = 0; a < 3 * Da; ++a) qm[a] = bp_dot(&wqkv[a * D], um, D);
        }
        for (int h = 0; h < H; ++h) {
            const float* erh = g_sp.use_loxo_rel ? 0 : &P[g_off.e_rel + h * g_sp.rel_bins];
            float eta = g_sp.use_loxo_rel ? eta_h[h] : 0.0f;
            float del = g_sp.use_loxo_rel ? del_h[h] : 0.0f;
            for (int i = 0; i < N; ++i) {
                const float* qi = &qkv[i * 3 * Da + h * dh];
                float scs[BP_MAX_N], smx = -1e30f;
                for (int j = 0; j < N; ++j) {
                    const float* kj = &qkv[j * 3 * Da + Da + h * dh];
                    float sc;
                    if (g_sp.use_loxo_rel) {
                        float d2d = g_dist_lut[i * N + j];
                        float sdot = bp_dot(qi, kj, dh);
                        if (d2d == 0.0f) sc = sdot * inv_sdh;
                        else {
                            float n2 = 1e-12f + bp_dot(kj, kj, dh);
                            float Nj = bp_sqrtf(n2);
                            float uj = kj[0] / Nj;
                            if (uj > 0.999999f) uj = 0.999999f; else if (uj < -0.999999f) uj = -0.999999f;
                            float phi = eta * d2d; if (phi > 8.0f) phi = 8.0f;
                            float e1 = bp_expf(-phi), e2 = e1 * e1;
                            float i1pe2 = 1.0f / (1.0f + e2);
                            float tt = (1.0f - e2) * i1pe2, ss = (2.0f * e1) * i1pe2;
                            float id = 1.0f / (1.0f + uj * tt);
                            float Mv = ((uj + tt) * id) * (Nj * qi[0]) + (ss * id) * (sdot - qi[0] * kj[0]);
                            float Karg = 0.5f * ((1.0f + e2) + uj * (1.0f - e2));
                            sc = Mv * inv_sdh - del * d2d + bp_logf(Karg);
                        }
                    } else {
                        sc = bp_dot(qi, kj, dh) * inv_sdh + erh[g_rel_lut[i * N + j]];
                    }
                    scs[j] = sc;
                    if (sc > smx) smx = sc;
                }
                float esum = 0.0f;
                for (int j = 0; j < N; ++j) { float e = bp_expf(scs[j] - smx); scs[j] = e; esum += e; }
                float ie = 1.0f / esum;
                float* oi = &oraw[i * Da + h * dh];
                for (int c = 0; c < dh; ++c) oi[c] = 0.0f;
                for (int j = 0; j < N; ++j) {
                    float w = scs[j] * ie;
                    const float* vj = &qkv[j * 3 * Da + 2 * Da + h * dh];
                    for (int c = 0; c < dh; ++c) oi[c] += w * vj[c];
                }
            }
        }
        const float* wo = &P[g_off.w_o];
        for (int sq = 0; sq < N; ++sq) {
            const float* om = &oraw[sq * Da]; float* ym = &ysp[sq * D];
            for (int d = 0; d < D; ++d) ym[d] += bp_dot(&wo[d * Da], om, Da);
        }

        // 2d. GlobalPool-SE
        float sep[2 * BP_MAX_D], seh[BP_MAX_SER], segb[2 * BP_MAX_D];
        for (int d = 0; d < D; ++d) {
            float mu = 0.0f;
            for (int sq = 0; sq < N; ++sq) mu += ysp[sq * D + d];
            mu *= invN;
            float v = 0.0f;
            for (int sq = 0; sq < N; ++sq) { float df = ysp[sq * D + d] - mu; v += df * df; }
            sep[d] = mu; sep[D + d] = bp_sqrtf(v * invN + 1e-6f);
        }
        for (int r = 0; r < ser; ++r) seh[r] = bp_siluf(P[g_off.b_se1 + r] + bp_dot(&P[g_off.w_se1 + r * 2 * D], sep, 2 * D));
        for (int j = 0; j < 2 * D; ++j) segb[j] = P[g_off.b_se2 + j] + bp_dot(&P[g_off.w_se2 + j * ser], seh, ser);
        for (int d = 0; d < D; ++d) segb[d] = 2.0f * bp_sigf(segb[d]);
        for (int sq = 0; sq < N; ++sq) {
            float* ym = &ysp[sq * D];
            for (int d = 0; d < D; ++d) ym[d] = ym[d] * segb[d] + segb[D + d];
        }

        // 2e. Spatial manifold / residual update
        if (g_sp.ctrl_type == 13) {
            const float* flq = &P[g_off.flq_a + k * D];
            for (int sq = 0; sq < N; ++sq) {
                float* xm = &x[sq * D]; const float* ym = &ysp[sq * D];
                for (int h = 0; h < Hs; ++h) {
                    float bf[3] = {flq[h*3]*ym[h*3], flq[h*3+1]*ym[h*3+1], flq[h*3+2]*ym[h*3+2]};
                    float xo[3]; poincare_upd_3(xm + h*3, bf, c_h[h], xo);
                    xm[h*3]=xo[0]; xm[h*3+1]=xo[1]; xm[h*3+2]=xo[2];
                }
            }
        } else if (g_sp.ctrl_type == 12) {
            const float* flq = &P[g_off.flq_a + k * D];
            for (int sq = 0; sq < N; ++sq) {
                float* xm = &x[sq * D]; const float* ym = &ysp[sq * D];
                for (int h = 0; h < Hs; ++h) {
                    float bf[3] = {flq[h*3]*ym[h*3], flq[h*3+1]*ym[h*3+1], flq[h*3+2]*ym[h*3+2]};
                    float xo[3]; mobius_upd_3(xm + h*3, bf, xo);
                    xm[h*3]=xo[0]; xm[h*3+1]=xo[1]; xm[h*3+2]=xo[2];
                }
            }
        } else {
            const float* aa = &P[g_off.alpha_a + k * D];
            for (int sq = 0; sq < N; ++sq) {
                float* xm = &x[sq * D]; const float* ym = &ysp[sq * D];
                for (int d = 0; d < D; ++d) xm[d] += aa[d] * ym[d];
            }
        }

        // 2f. SwiGLU FFN
        const float* gm = &P[g_off.g_m];
        if (g_sp.ctrl_type == 7) {
            for (int sq = 0; sq < N; ++sq) {
                const float* xm = &x[sq * D]; float* um = &u[sq * D];
                float inv = 1.0f / bp_sqrtf(bp_dot(xm, xm, D) * invD + 1e-6f);
                for (int d = 0; d < D; ++d) um[d] = xm[d] * inv * gm[d];
            }
        } else {
            float smk = (g_sp.ctrl_type == 13) ? P[g_off.sm + k] : 1.0f;
            for (int sq = 0; sq < N; ++sq) {
                const float* xm = &x[sq * D]; float* um = &u[sq * D];
                for (int d = 0; d < D; ++d) um[d] = xm[d] * (smk * gm[d]);
            }
        }
        const float* wgu = &P[g_off.w_gu];
        const float* wdn = &P[g_off.w_dn];
        for (int sq = 0; sq < N; ++sq) {
            const float* um = &u[sq * D]; float* hm = &hact[sq * dff];
            for (int j = 0; j < dff; ++j) {
                float gv = bp_dot(&wgu[j * D], um, D);
                float uv = bp_dot(&wgu[(dff + j) * D], um, D);
                hm[j] = bp_siluf(gv) * uv;
            }
            float* mm = &tmp[sq * D];
            for (int d = 0; d < D; ++d) mm[d] = bp_dot(&wdn[d * dff], hm, dff);
        }

        // 2g. MLP manifold / residual update
        if (g_sp.ctrl_type == 13) {
            const float* flq = &P[g_off.flq_m + k * D];
            for (int sq = 0; sq < N; ++sq) {
                float* xm = &x[sq * D]; const float* mm = &tmp[sq * D];
                for (int h = 0; h < Hs; ++h) {
                    float bf[3] = {flq[h*3]*mm[h*3], flq[h*3+1]*mm[h*3+1], flq[h*3+2]*mm[h*3+2]};
                    float xo[3]; poincare_upd_3(xm + h*3, bf, c_h[h], xo);
                    xm[h*3]=xo[0]; xm[h*3+1]=xo[1]; xm[h*3+2]=xo[2];
                }
            }
        } else if (g_sp.ctrl_type == 12) {
            const float* flq = &P[g_off.flq_m + k * D];
            for (int sq = 0; sq < N; ++sq) {
                float* xm = &x[sq * D]; const float* mm = &tmp[sq * D]; const float* tm = &t0[sq * D];
                for (int h = 0; h < Hs; ++h) {
                    float bf[3] = {flq[h*3]*mm[h*3]+tm[h*3], flq[h*3+1]*mm[h*3+1]+tm[h*3+1], flq[h*3+2]*mm[h*3+2]+tm[h*3+2]};
                    float xo[3]; mobius_upd_3(xm + h*3, bf, xo);
                    xm[h*3]=xo[0]; xm[h*3+1]=xo[1]; xm[h*3+2]=xo[2];
                }
            }
        } else {
            const float* am = &P[g_off.alpha_m + k * D];
            for (int sq = 0; sq < N; ++sq) {
                float* xm = &x[sq * D]; const float* mm = &tmp[sq * D];
                for (int d = 0; d < D; ++d) xm[d] += am[d] * mm[d];
            }
        }
    }

    // 3. Final RMSNorm / ElemScale -> u = S_cur
    const float* gfin = &P[g_off.g_fin];
    if (g_sp.ctrl_type == 7) {
        for (int sq = 0; sq < N; ++sq) {
            const float* xm = &x[sq * D]; float* sm = &u[sq * D];
            float inv = 1.0f / bp_sqrtf(bp_dot(xm, xm, D) * invD + 1e-6f);
            for (int d = 0; d < D; ++d) sm[d] = xm[d] * inv * gfin[d];
        }
    } else {
        for (int sq = 0; sq < N; ++sq) {
            const float* xm = &x[sq * D]; float* sm = &u[sq * D];
            for (int d = 0; d < D; ++d) sm[d] = xm[d] * gfin[d];
        }
    }

    // 4. Global Mean & Std + Value/Margin/WDL
    float gmean[BP_MAX_D], gstd[BP_MAX_D];
    for (int d = 0; d < D; ++d) {
        float mu = 0.0f;
        for (int sq = 0; sq < N; ++sq) mu += u[sq * D + d];
        mu *= invN;
        float v = 0.0f;
        for (int sq = 0; sq < N; ++sq) { float df = u[sq * D + d] - mu; v += df * df; }
        gmean[d] = mu; gstd[d] = bp_sqrtf(v * invN + 1e-6f);
    }

    int fd = 2 * D + Cin;
    if (g_sp.val_head_mode == 0) {
        const float* wv = &P[g_off.wval]; const float* wm = &P[g_off.wmar];
        float vr = P[g_off.bval] + bp_dot(wv, gmean, D) + bp_dot(wv + D, gstd, D) + bp_dot(wv + 2*D, gap, Cin);
        float mr = P[g_off.bmar] + bp_dot(wm, gmean, D) + bp_dot(wm + D, gstd, D) + bp_dot(wm + 2*D, gap, Cin);
        g_batch_val[b] = bp_tanhf(vr);
        g_batch_mar[b] = bp_tanhf(mr);
    } else {
        float z[3];
        if (g_sp.val_head_mode == 1) {
            for (int k = 0; k < 3; ++k) {
                const float* wk = &P[g_off.wwdl + k * fd];
                z[k] = P[g_off.bwdl + k] + bp_dot(wk, gmean, D) + bp_dot(wk + D, gstd, D) + bp_dot(wk + 2*D, gap, Cin);
            }
        } else {
            float hv[BP_MAX_VAL_HID];
            for (int j = 0; j < g_sp.val_hid; ++j) {
                const float* wj = &P[g_off.wvh + j * fd];
                float a = P[g_off.bvh + j] + bp_dot(wj, gmean, D) + bp_dot(wj + D, gstd, D) + bp_dot(wj + 2*D, gap, Cin);
                hv[j] = bp_siluf(a);
            }
            for (int k = 0; k < 3; ++k) z[k] = P[g_off.bwdl + k] + bp_dot(&P[g_off.wwdl + k * g_sp.val_hid], hv, g_sp.val_hid);
        }
        float mx = z[0] > z[1] ? (z[0] > z[2] ? z[0] : z[2]) : (z[1] > z[2] ? z[1] : z[2]);
        float e0 = bp_expf(z[0] - mx), e1 = bp_expf(z[1] - mx), e2 = bp_expf(z[2] - mx);
        float inv = 1.0f / (e0 + e1 + e2);
        g_batch_val[b] = (e0 - e2) * inv;
        g_batch_mar[b] = e1 * inv;
    }

    // 4b. Optional per-site neural ownership readout (computed for b==0 live board)
    if (b == 0 && g_sp.has_own_head && g_off.wown >= 0 && g_off.bown >= 0) {
        const float* wown = &P[g_off.wown];
        float bown = P[g_off.bown];
        for (int sq = 0; sq < N; ++sq) {
            g_batch_own[sq] = bp_tanhf(bown + bp_dot(wown, &u[sq * D], D));
        }
    }

    // 5. Policy & Promo Readout
#if !defined(BP_FUSED_ACTIVE) || BP_FUSED_POL_MODE == 2
    if (g_sp.policy_mode == 2) {
        int rp = g_sp.pol_rank;
        float* qfb = &g_batch_qf[b * 64 * BP_MAX_PRANK];
        float* ktb = &g_batch_kt[b * 64 * BP_MAX_PRANK];
        float* bfb = &g_batch_bf[b * 64];
        float* btb = &g_batch_bt[b * 64];
        for (int sq = 0; sq < N; ++sq) {
            const float* s = &u[sq * D];
            for (int r = 0; r < rp; ++r) {
                qfb[sq * BP_MAX_PRANK + r] = bp_dot(&P[g_off.wfrom + r * D], s, D);
                ktb[sq * BP_MAX_PRANK + r] = bp_dot(&P[g_off.wto   + r * D], s, D);
            }
            bfb[sq] = bp_dot(&P[g_off.wbf], s, D);
            btb[sq] = bp_dot(&P[g_off.wbt], s, D);
        }
        if (g_sp.n_promo > 0) {
            float glob_p[BP_MAX_PROMO];
            for (int pr = 0; pr < g_sp.n_promo; ++pr) {
                const float* wp = &P[g_off.wpromo + pr * fd];
                glob_p[pr] = P[g_off.bpromo + pr] + bp_dot(wp, gmean, D) + bp_dot(wp + D, gstd, D) + bp_dot(wp + 2*D, gap, Cin);
            }
            float* prb = &g_batch_promo[b * 2 * 64 * BP_MAX_PROMO];
            for (int sq = 0; sq < N; ++sq) {
                const float* s = &u[sq * D];
                for (int pr = 0; pr < g_sp.n_promo; ++pr) {
                    if (g_sp.promo_mode == 1) {
                        prb[sq * BP_MAX_PROMO + pr]        = bp_dot(&P[g_off.wpromo_from + pr * D], s, D);
                        prb[(N + sq) * BP_MAX_PROMO + pr]  = glob_p[pr] + bp_dot(&P[g_off.wpromo_to + pr * D], s, D);
                    } else {
                        prb[sq * BP_MAX_PROMO + pr]        = 0.0f;
                        prb[(N + sq) * BP_MAX_PROMO + pr]  = glob_p[pr];
                    }
                }
            }
        }
    } else
#endif
    {
#if !defined(BP_FUSED_ACTIVE) || !BP_FUSED_ZERO_BILINEAR
        int rp = g_sp.pol_rank;
        float ctx[BP_MAX_PRANK];
        for (int r = 0; r < rp; ++r) {
            ctx[r] = bp_dot(&P[g_off.vgap + r * Cin], gap, Cin) + bp_dot(&P[g_off.vpol + r * D], gmean, D);
        }
#endif
        float* lg = &g_batch_logits[b * (BP_MAX_N + 1)];
        float bpol = P[g_off.bpol];
        for (int sq = 0; sq < N; ++sq) {
            const float* s = &u[sq * D];
            float v = bpol + bp_dot(&P[g_off.wpol], s, D);
#if !defined(BP_FUSED_ACTIVE) || !BP_FUSED_ZERO_BILINEAR
            for (int r = 0; r < rp; ++r) v += bp_dot(&P[g_off.upol + r * D], s, D) * ctx[r];
#endif
            lg[sq] = v;
        }
        if (g_sp.policy_mode == 1) {
            lg[N] = P[g_off.bpass] + bp_dot(&P[g_off.wpass_gap], gap, Cin) + bp_dot(&P[g_off.wpass], gmean, D);
        }
    }
}

// -----------------------------------------------------------------------------
// Unpack WebGL2 GPU Readback Buffer -> g_batch_*
// -----------------------------------------------------------------------------
BP_EXPORT void wasm_unpack_gpu_readback(int B) {
    if (B > BP_MAX_B) B = BP_MAX_B;
    int N = g_sp.N;
#if !defined(BP_FUSED_ACTIVE) || BP_FUSED_POL_MODE == 2
    if (g_sp.policy_mode == 2) {
        // Bilinear Chess: W = 12, H = B * 64 RGBA32F
        for (int b = 0; b < B; ++b) {
            float* qfb = &g_batch_qf[b * 64 * BP_MAX_PRANK];
            float* ktb = &g_batch_kt[b * 64 * BP_MAX_PRANK];
            float* bfb = &g_batch_bf[b * 64];
            float* btb = &g_batch_bt[b * 64];
            float* prb = &g_batch_promo[b * 2 * 64 * BP_MAX_PROMO];
            for (int sq = 0; sq < 64; ++sq) {
                const float* row = &g_gpu_readback[(b * 64 + sq) * 12 * 4];
                for (int r = 0; r < 16; ++r) {
                    qfb[sq * BP_MAX_PRANK + r] = row[r];
                    ktb[sq * BP_MAX_PRANK + r] = row[16 + r];
                }
                bfb[sq] = row[32];
                btb[sq] = row[33];
                if (sq == 0) {
                    g_batch_val[b] = row[34];
                    g_batch_mar[b] = row[35];
                }
                for (int p = 0; p < 4; ++p) {
                    prb[sq * BP_MAX_PROMO + p]       = row[36 + p];
                    prb[(64 + sq) * BP_MAX_PROMO + p] = row[40 + p];
                }
            }
        }
    } else
#endif
    {
        // PerSite / PerSitePass: W = N4 + 1, H = B RGBA32F
        // cols 0..N4-1 = logits[0..N-1], col N4 = (pass_logit, val, mar, 0)
        int W = g_sp.N4 + 1;
        for (int b = 0; b < B; ++b) {
            const float* src = &g_gpu_readback[b * W * 4];
            float* lg = &g_batch_logits[b * (BP_MAX_N + 1)];
            for (int sq = 0; sq < N; ++sq) lg[sq] = src[sq];
            if (g_sp.policy_mode == 1) lg[N] = src[g_sp.N4 * 4 + 0];
            g_batch_val[b] = src[g_sp.N4 * 4 + 1];
            g_batch_mar[b] = src[g_sp.N4 * 4 + 2];
        }
    }
}

// -----------------------------------------------------------------------------
// Standard WASM Neural & Pointer Exports
// -----------------------------------------------------------------------------
BP_EXPORT uint8_t* wasm_get_wire_ptr(void) { return g_wire_buf; }
BP_EXPORT uintptr_t wasm_get_spec_ptr(void) { return (uintptr_t)&g_sp; }

BP_EXPORT int wasm_init_ctrl1(int wire_len) {
    int n = ctrl_build_layout_and_unpack(wire_len);
    if (n < 0) return n;
    ctrl_build_luts();
    ctrl_pack_gpu_textures();
    return n;
}

BP_EXPORT void wasm_prepare_gpu_planes(int B) {
    if (B > BP_MAX_B) B = BP_MAX_B;
    ctrl_pack_batch_planes_gpu(B);
}

BP_EXPORT void wasm_eval_batch_cpu(int B) {
    if (B > BP_MAX_B) B = BP_MAX_B;
    for (int b = 0; b < B; ++b) ctrl_eval_one_cpu(b);
}

BP_EXPORT uintptr_t wasm_get_ptr(int id) {
    switch (id) {
        case 0:  return (uintptr_t)g_tex_win;
        case 1:  return (uintptr_t)g_tex_dw5;
        case 2:  return (uintptr_t)g_tex_wpw;
        case 3:  return (uintptr_t)g_tex_wqkv;
        case 4:  return (uintptr_t)g_tex_wo;
        case 5:  return (uintptr_t)g_tex_rel;
        case 6:  return (uintptr_t)g_tex_loxo;
        case 7:  return (uintptr_t)g_tex_se1;
        case 8:  return (uintptr_t)g_tex_se2;
        case 9:  return (uintptr_t)g_tex_wgu;
        case 10: return (uintptr_t)g_tex_wdn;
        case 11: return (uintptr_t)g_tex_sched;
        case 12: return (uintptr_t)g_tex_polw;
        case 13: return (uintptr_t)g_tex_valw;
        case 14: return (uintptr_t)g_tex_vwdl2;
        // Dynamic I/O buffers
        case 100: return (uintptr_t)g_batch_planes_u8;
        case 101: return (uintptr_t)g_gpu_planes;
        case 102: return (uintptr_t)g_gpu_readback;
        case 103: return (uintptr_t)g_batch_logits;
        case 104: return (uintptr_t)g_batch_val;
        case 105: return (uintptr_t)g_batch_mar;
        case 106: return (uintptr_t)g_batch_qf;
        case 107: return (uintptr_t)g_batch_kt;
        case 108: return (uintptr_t)g_batch_bf;
        case 109: return (uintptr_t)g_batch_bt;
        case 110: return (uintptr_t)g_batch_promo;
        case 111: return (uintptr_t)g_batch_own;
        default: return 0;
    }
}
