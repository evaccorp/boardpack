"""BoardPack Fusion Compiler :: Ahead-of-Time (AOT) `.ctrl1` WebGL2 + WASM Compiler.

Transforms a `.ctrl1` neural checkpoint (`poincare_h3`, `mobius_s2`, or `hybrid_conv_vit`)
into:
  1. Model-specialized, aggressively fused WebGL2 GLSL ES 3.00 shaders & zero-overhead
     dispatch runtime (`Ctrl1WebGL`) with:
       - Dual-Spinor 4-MRT Tensor Packing (`Hs/2` height -> 2x lower activation bandwidth
         across Stem, DW5, PW+Wo, PoolStats, SE2+SpatialUpd, and W_dn+MlpUpd)
       - Transposed 4-Row Dense RGBA32F Packing (`tWqkv`, `tWgu` zero-padded to `dff16*4`):
         eliminates wasted `.w` channels (25% fewer weight texture fetches, pure vec4 FMA,
         and 100% branch-free SwiGLU across ALL `d_ff` values!)
       - Vertical Operator Fusion: `PW + W_o -> SpatialMix` (-K passes, eliminates tPwOut)
       - Vertical Operator Fusion: `PoolStats + SE1 -> FusedPoolSE1` (-K passes, branchless when `se_r % 4 == 0`)
       - Vertical Operator Fusion: `SE2 + SpatialUpd + NextMlpScale` (-K passes, eliminates tSeGb)
       - Dual-Query Shared-KV 4-MRT Attention (`ceil(N/2)` width + `j4` rel-bias vectorization ->
         2x fewer K/V fetches, 4x fewer rel fetches, branch-free Loxo2D trig LUT)
       - Compile-Time Schedule & Parameter Constant Folding (`SA[K]`, `SM[K]`, `CH[Hs]`,
         `LOXO_ETA/DEL[H]`, `BPOL`, `BPASS` quantized identically to WASM FP16/INT8!)
       - Algebraic Dead-Op Elimination (strips bilinear `POL_RANK` when weights are zero,
         fuses `ValAux` directly into `pOut` when eligible, hoists odd/even branches)
       - 4-Row Fused Chess Readout (`dot_row4` -> 4x lower `u_scur` bandwidth)
       - Static Texture-Unit Register Allocation (units 6..15 pinned for weight textures +
         redundant bind/program/FBO/viewport state elision)
       - Dynamic Batch Scaling (`maxB = 256`, runtime-clamped to `gl.MAX_TEXTURE_SIZE`) +
         Triple-Buffered Async PBO 3-Wave Pipeline
  2. Model-specialized `bp_fused_config.h` enabling LLVM/Zig compile-time SIMD128 loop
     unrolling, transposed weight packing (`BP_FUSED_TRANSPOSED_W`), tight L1 static buffers,
     and fused leaf-to-GPU packing.
  3. Structured `FusionReport` JSON for Bazel build verification & UI diagnostics.

100% lossless FP32 numerical parity with the pure-WASM SIMD128 reference (`glErr=0`).
"""
from __future__ import annotations

import math
from typing import Any, Dict, List, Optional, Tuple

import numpy as np

from .ir import FusionArtifacts, FusionGraph, FusionPassRecord, FusionReport, KernelOp, TensorDesc
from engine.sdk.formats import _float_to_fp16_u16, _fp16_u16_to_float

COMPILER_VERSION = "BoardPack-Fusion-3.1"


def _f32_lit(v: float) -> str:
    """Format an exact float32 GLSL literal with guaranteed decimal point."""
    fv = float(np.float32(v))
    if not math.isfinite(fv):
        fv = 0.0
    s = f"{fv:.9g}"
    if "." not in s and "e" not in s and "E" not in s:
        s += ".0"
    return s


def _fp16_round_arr(arr: np.ndarray) -> np.ndarray:
    """Round array through IEEE-754 binary16 identically to pack_ctrl1_native_int8 + bp_fp16_to_f32."""
    flat = np.asarray(arr, dtype=np.float32).ravel()
    out = np.empty(flat.shape, dtype=np.float32)
    for i, x in enumerate(flat):
        out[i] = _fp16_u16_to_float(_float_to_fp16_u16(float(x)))
    return out.reshape(np.asarray(arr).shape)


def _int8_vec_round_scalar(val: float) -> float:
    """Round a 1-element UNPACK_VEC_I8 scalar bit-identically to pack_ctrl1_native_int8."""
    v = float(np.float32(val))
    mx = abs(v)
    if mx <= 1e-12:
        return 0.0
    s16 = _float_to_fp16_u16(mx / 127.0)
    sc = _fp16_u16_to_float(s16)
    if sc <= 0.0:
        s16 = 0x0001
        sc = _fp16_u16_to_float(s16)
    scaled = max(-127.0, min(127.0, float(v) / sc))
    q = int(math.floor(scaled + 0.5)) if scaled >= 0.0 else int(math.ceil(scaled - 0.5))
    return float(np.float32(q) * np.float32(sc))


def _sigf(x: float) -> float:
    if x >= 0.0:
        return float(np.float32(1.0 / (1.0 + math.exp(-min(x, 80.0)))))
    e = math.exp(max(x, -80.0))
    return float(np.float32(e / (1.0 + e)))


def _spf(x: float) -> float:
    if x > 20.0:
        return float(np.float32(x))
    if x < -20.0:
        return float(np.float32(math.exp(x)))
    return float(np.float32(math.log(1.0 + math.exp(x))))


def _detect_zero_bilinear(sp: Any, params: np.ndarray) -> bool:
    if sp.policy_mode == 2:
        return False
    if sp.pol_rank <= 0:
        return True
    u = params[sp.offsets["upol"] : sp.offsets["upol"] + sp.pol_rank * sp.D]
    v = params[sp.offsets["vpol"] : sp.offsets["vpol"] + sp.pol_rank * sp.D]
    vg = params[sp.offsets["vgap"] : sp.offsets["vgap"] + sp.pol_rank * sp.C_in]
    return float(np.max(np.abs(u))) == 0.0 and float(np.max(np.abs(v))) == 0.0 and float(np.max(np.abs(vg))) == 0.0


def _build_ctrl1_ir_and_passes(
    sp: Any,
    *,
    dual_spinor: bool,
    dual_query_attn: bool,
    zero_bilinear: bool,
    fused_val_into_out: bool,
    split_pool_se: bool,
    max_batch: int,
    game_name: str,
) -> Tuple[FusionGraph, FusionReport]:
    N = sp.N
    N4 = (N + 3) // 4
    N2 = (N + 1) // 2
    Hs = sp.D // 3
    Hs2 = Hs // 2 if dual_spinor else Hs
    H = sp.H
    Da = sp.attn_dim
    Da4 = (Da + 3) // 4
    dff4 = (sp.d_ff + 3) // 4
    dff16 = (dff4 + 3) // 4
    ser4 = (sp.se_r + 3) // 4
    Cin4 = (sp.C_in + 3) // 4
    K = sp.K

    # Construct unfused reference graph (1 draw per algebraic operator)
    g = FusionGraph(f"ctrl1_{game_name}")
    g.add_op(KernelOp("stem", "Stem", ["planes", "win"], ["X"], N, Hs, 1, 1))
    g.add_op(KernelOp("gap", "GAP", ["planes"], ["gap"], Cin4, 1, 1, 1))
    g.add_op(KernelOp("scale_a", "ElemScaleA", ["X", "sched"], ["U"], N, Hs, 1, K))
    g.add_op(KernelOp("dw5", "DWConv5x5", ["U", "dw5"], ["dw"], N, Hs, 1, K))
    g.add_op(KernelOp("pw", "PWConv1x1", ["dw", "wpw"], ["pw"], N, Hs, 1, K))
    g.add_op(KernelOp("q_proj", "ProjQ", ["U", "wqkv"], ["Q"], N, Da4, 1, K))
    g.add_op(KernelOp("k_proj", "ProjK", ["U", "wqkv"], ["K"], N, Da4, 1, K))
    g.add_op(KernelOp("v_proj", "ProjV", ["U", "wqkv"], ["V"], N, Da4, 1, K))
    g.add_op(KernelOp("attn_0", "AttnLo", ["Q", "K", "V", "rel"], ["A0"], N, H, 1, K))
    g.add_op(KernelOp("attn_1", "AttnHi", ["Q", "K", "V", "rel"], ["A1"], N, H, 1, K))
    g.add_op(KernelOp("wo_add", "WoAdd", ["A0", "A1", "pw", "wo"], ["Ysp"], N, Hs, 1, K))
    g.add_op(KernelOp("pool_mu", "PoolMean", ["Ysp"], ["mu"], 1, Hs, 1, K))
    g.add_op(KernelOp("pool_std", "PoolStd", ["Ysp", "mu"], ["std"], 1, Hs, 1, K))
    g.add_op(KernelOp("se1", "SE1", ["mu", "std", "se1"], ["seh"], ser4, 1, 1, K))
    g.add_op(KernelOp("se2", "SE2", ["seh", "se2"], ["segb"], 2, Hs, 1, K))
    g.add_op(KernelOp("sp_upd", "SpatialUpd", ["X", "Ysp", "segb", "sched"], ["X"], N, Hs, 1, K))
    g.add_op(KernelOp("scale_m", "ElemScaleM", ["X", "sched"], ["U"], N, Hs, 1, K))
    for i in range(4):
        g.add_op(KernelOp(f"swiglu_{i}", f"SwiGLU_{i}", ["U", "wgu"], [f"H{i}"], N, dff16, 1, K))
    g.add_op(KernelOp("wdn", "WdnProj", ["H0", "H1", "H2", "H3", "wdn"], ["mm"], N, Hs, 1, K))
    g.add_op(KernelOp("mlp_upd", "MlpUpd", ["X", "mm", "sched"], ["X"], N, Hs, 1, K))
    g.add_op(KernelOp("scale_fin", "FinalScale", ["X", "sched"], ["U"], N, Hs, 1, 1))
    g.add_op(KernelOp("fin_pool_mu", "FinPoolMean", ["U"], ["mu"], 1, Hs, 1, 1))
    g.add_op(KernelOp("fin_pool_std", "FinPoolStd", ["U", "mu"], ["std"], 1, Hs, 1, 1))
    g.add_op(KernelOp("val_aux", "ValAux", ["mu", "std", "gap", "valw"], ["aux"], 4, 1, 1, 1))
    out_w = 12 if sp.policy_mode == 2 else (N4 + 1)
    out_h = 64 if sp.policy_mode == 2 else 1
    g.add_op(KernelOp("out", "Readout", ["U", "polw", "aux"], ["out"], out_w, out_h, 1, 1))

    unfused_draws = g.total_draws()
    unfused_frags = g.total_frags_per_batch()
    passes: List[FusionPassRecord] = []

    def run_pass(name: str, desc: str, fn, tex_elim: int = 0, unif_elim: int = 0, applied: bool = True):
        db, fb = g.total_draws(), g.total_frags_per_batch()
        if applied:
            fn()
        da, fa = g.total_draws(), g.total_frags_per_batch()
        passes.append(
            FusionPassRecord(
                pass_name=name,
                description=desc,
                draws_before=db,
                draws_after=da,
                frags_before=fb,
                frags_after=fa,
                textures_eliminated=tex_elim if applied else 0,
                uniforms_eliminated=unif_elim if applied else 0,
                applied=applied,
            )
        )

    # Pass 1: Baseline MRT & Scale Fusion (QKV 3-MRT, SwiGLU 4-MRT, PoolStats 2-MRT, Scale Fusion)
    def _pass_mrt_base():
        g.replace_ops(("q_proj", "k_proj", "v_proj"), KernelOp("qkv", "FusedQKV_3MRT", ["U", "wqkv"], ["Q", "K", "V"], N, Da4, 3, K))
        g.replace_ops(("swiglu_0", "swiglu_1", "swiglu_2", "swiglu_3"), KernelOp("swiglu", "FusedSwiGLU_4MRT", ["U", "wgu"], ["H0..3"], N, dff16, 4, K))
        g.replace_ops(("pool_mu", "pool_std"), KernelOp("pool", "FusedPool_MRT", ["Ysp"], ["mu", "std"], 1, Hs, 2, K))
        g.replace_ops(("fin_pool_mu", "fin_pool_std"), KernelOp("fin_pool", "FusedFinPool_MRT", ["U"], ["mu", "std"], 1, Hs, 2, 1))
        g.replace_ops(("wdn", "mlp_upd"), KernelOp("mlp_upd", "FusedWdnMlpUpd", ["X", "H0..3", "wdn", "sched"], ["X", "U"], N, Hs, 2, K))
        g.replace_ops(("attn_0", "attn_1"), KernelOp("attn", "FusedAttn_2MRT", ["Q", "K", "V", "rel"], ["A0", "A1"], N, H, 2, K))
        if sp.ctrl_type in (12, 13):
            g.replace_ops(("scale_a",), None)
            g.replace_ops(("scale_m",), None)
            g.replace_ops(("scale_fin",), None)

    run_pass(
        "mrt_scale_fusion",
        "Fuse 3-MRT QKV, 4-MRT SwiGLU, 2-MRT PoolStats, W_dn+MlpUpd, and eliminate 2K+1 ElemScale passes",
        _pass_mrt_base,
        tex_elim=2 if sp.ctrl_type in (12, 13) else 0,
    )
    baseline_draws = g.total_draws()

    # Pass 2: Vertical Fusion PW + W_o -> SpatialMix (-K draws, removes tPwOut!)
    def _pass_pw_wo():
        g.replace_ops(
            ("pw", "wo_add"),
            KernelOp(
                "spatial_mix",
                "FusedSpatialMix_PW_Wo",
                ["dw", "A0", "A1", "wpw", "wo"],
                ["Ysp"],
                N,
                Hs,
                1,
                K,
                fused_from=["pw", "wo_add"],
            ),
        )

    run_pass(
        "fuse_pw_wo",
        "Vertically fuse Pointwise 1x1 into W_o projection (eliminates K draws & tPwOut VRAM round-trip)",
        _pass_pw_wo,
        tex_elim=1,
        applied=dual_spinor,
    )

    # Pass 3: Vertical Fusion SE2 + SpatialUpd (-K draws, removes tSeGb!)
    def _pass_se2_upd():
        g.replace_ops(
            ("se2", "sp_upd"),
            KernelOp(
                "sp_upd",
                "FusedSE2SpatialUpd",
                ["X", "Ysp", "seh", "se2", "sched"],
                ["X", "U"],
                N,
                Hs,
                2,
                K,
                fused_from=["se2", "sp_upd"],
            ),
        )

    run_pass(
        "fuse_se2_spatial_upd",
        "Fuse SE2 gating into SpatialUpd (eliminates K tiny FBO switches & tSeGb allocation)",
        _pass_se2_upd,
        tex_elim=1,
        applied=dual_spinor,
    )

    # Pass 3b: Vertical Fusion PoolStats + SE1 -> FusedPoolSE1 on compact boards (N < 160);
    # on large boards (13x13, 19x19), keep parallel PoolStats -> SE1 to avoid 4x redundant DRAM scans!
    def _pass_pool_se1():
        if not split_pool_se:
            g.replace_ops(
                ("pool", "se1"),
                KernelOp(
                    "se1",
                    "FusedPoolSE1",
                    ["Ysp", "se1"],
                    ["seh"],
                    ser4,
                    1,
                    1,
                    K,
                    fused_from=["pool", "se1"],
                ),
            )
        if fused_val_into_out:
            g.replace_ops(("fin_pool",), None)

    run_pass(
        "fuse_pool_se1",
        "Fuse PoolStats into SE1 on compact boards (N<160) or keep parallel PoolStats->SE1 on large boards (N>=160) to cut 4x DRAM traffic",
        _pass_pool_se1,
        tex_elim=4 if (fused_val_into_out and not split_pool_se) else 0,
        applied=dual_spinor and ((not split_pool_se) or fused_val_into_out),
    )

    # Pass 4: Dual-Query Shared-KV 4-MRT Attention + L1 (dr,dc) Loxo2D LUT + Branchless Zero-log() Flash-Softmax
    def _pass_dual_query():
        g.replace_ops(
            ("attn",),
            KernelOp(
                "attn",
                "DualQuerySharedKV_4MRT_L1Loxo",
                ["Q", "K", "V", "rel"],
                ["A0", "A1", "B0", "B1"],
                N2,
                H,
                4,
                K,
                fused_from=["attn_q0", "attn_q1"],
            ),
        )

    run_pass(
        "dual_query_l1_loxo_attn",
        "Dual-Query Shared-KV 4-MRT Attention with L1-resident (dr,dc) Loxo2D LUT, nested (rj,cj) indexing, & branchless zero-log() Flash-Softmax",
        _pass_dual_query,
        applied=dual_query_attn,
    )

    # Pass 5: Dual-Spinor 4-MRT Channel Packing (halves spatial height Hs -> Hs/2!)
    def _pass_dual_spinor():
        for op in g.ops:
            if op.op_id in ("stem", "dw5", "spatial_mix", "pool", "sp_upd", "mlp_upd", "fin_pool"):
                op.height_per_batch = Hs2
                op.mrt_count = min(4, op.mrt_count * 2)

    run_pass(
        "dual_spinor_4mrt_packing",
        "Pack spinor pairs into split even/odd textures (2x fewer fragments & 2x lower activation loads in PW/Wo/W_dn)",
        _pass_dual_spinor,
        applied=dual_spinor,
    )

    # Pass 5b: Transposed 4-Row Dense RGBA32F Weight Packing (tWqkv, tWgu)
    run_pass(
        "transposed_vec4_weights",
        "Transpose QKV & SwiGLU weights into 4-row dense RGBA32F (zero wasted .w, 25% fewer fetches, 100% branch-free SwiGLU)",
        lambda: None,
        applied=dual_spinor,
    )

    # Pass 6: Compile-time Constant Folding + Dead-Op Elimination + Epilogue Fusion
    def _pass_const_fold_dce():
        if fused_val_into_out:
            g.replace_ops(("val_aux",), None)
        else:
            for op in g.ops:
                if op.op_id == "val_aux":
                    op.width = 2 if sp.policy_mode == 2 else (1 if zero_bilinear else (1 + (sp.pol_rank + 3) // 4))

    run_pass(
        "const_fold_and_dce",
        "Fold SA/SM/CH/Loxo/bias constants into GLSL, strip dead bilinear & tail branches, fuse ValAux into Out where eligible",
        _pass_const_fold_dce,
        tex_elim=(1 if sp.use_loxo_rel else 0) + (1 if fused_val_into_out else 0),
        unif_elim=2 * K + (1 if sp.use_loxo_rel else 0),
        applied=dual_spinor,
    )

    # Pass 7: Static Texture-Unit Register Allocation & GL State Elision
    pinned_units = 10 if dual_spinor else 0  # Units 6..15 hold tDw5,tWpw,tWqkv,tRel,tWo,tSe1,tSe2,tWgu,tWdn,tSched
    gl_binds_before = 3 + 1 + K * (2 + 2 + 2 + 5 + 4 + 1 + 3 + 2 + 4 + 2 + 8) + (1 + 6 + 3)
    # With FusedPoolSE1 + pinned static units + bind cache, only changing dynamic textures bind
    gl_binds_after = 4 + K * (2 + 0 + 3 + 6 + 2 + 5 + 0 + 6) + (2 if fused_val_into_out else 4)
    run_pass(
        "static_tex_unit_regalloc",
        "Pin all 10 tick-loop weight textures to dedicated units 6..15 & cache dynamic binds/programs/FBOs",
        lambda: None,
        unif_elim=gl_binds_before - gl_binds_after,
        applied=dual_spinor,
    )

    # Shader count
    if not dual_spinor:
        shader_count = 16 if sp.ctrl_type in (12, 13) else 18
    else:
        shader_count = 11 if (split_pool_se or not fused_val_into_out) else 9
        if sp.ctrl_type == 13:
            shader_count += 1  # specialized pMlpUpdFinal eliminates tick-end branch!

    wasm_defs = {
        "BP_FUSED_ACTIVE": 1,
        "BP_FUSED_MAX_B": max_batch,
        "BP_FUSED_R": sp.R,
        "BP_FUSED_C": sp.C,
        "BP_FUSED_N": sp.N,
        "BP_FUSED_N4": N4,
        "BP_FUSED_CIN": sp.C_in,
        "BP_FUSED_CIN4": Cin4,
        "BP_FUSED_D": sp.D,
        "BP_FUSED_HS": Hs,
        "BP_FUSED_H": H,
        "BP_FUSED_DH": sp.head_dim,
        "BP_FUSED_DA": Da,
        "BP_FUSED_DA4": Da4,
        "BP_FUSED_DFF": sp.d_ff,
        "BP_FUSED_DFF4": dff4,
        "BP_FUSED_SER": sp.se_r,
        "BP_FUSED_SER4": ser4,
        "BP_FUSED_K": K,
        "BP_FUSED_CTRL_TYPE": sp.ctrl_type,
        "BP_FUSED_USE_LOXO": 1 if sp.use_loxo_rel else 0,
        "BP_FUSED_POL_MODE": sp.policy_mode,
        "BP_FUSED_POL_RANK": sp.pol_rank,
        "BP_FUSED_VAL_MODE": sp.val_head_mode,
        "BP_FUSED_VAL_HID": sp.val_hid,
        "BP_FUSED_N_PROMO": sp.n_promo,
        "BP_FUSED_PROMO_MODE": sp.promo_mode,
        "BP_FUSED_HAS_OWN": 1 if getattr(sp, "has_own_head", False) else 0,
        "BP_FUSED_ZERO_BILINEAR": 1 if zero_bilinear else 0,
        "BP_FUSED_TOTAL_PARAMS": sp.total_params,
    }
    if dual_spinor:
        wasm_defs["BP_FUSED_TRANSPOSED_W"] = 1

    report = FusionReport(
        compiler_version=COMPILER_VERSION,
        format="ctrl1",
        arch=sp.arch_name,
        game=game_name,
        max_batch=max_batch,
        unfused_draw_calls=unfused_draws,
        baseline_draw_calls=baseline_draws,
        fused_draw_calls=g.total_draws(),
        unfused_frags_per_batch=unfused_frags,
        fused_frags_per_batch=g.total_frags_per_batch(),
        gl_binds_before=gl_binds_before,
        gl_binds_after=gl_binds_after,
        pinned_static_units=pinned_units,
        shader_count=shader_count,
        dual_spinor=dual_spinor,
        dual_query_attn=dual_query_attn,
        zero_bilinear_dce=zero_bilinear,
        fused_val_into_out=fused_val_into_out,
        wasm_specialized=True,
        passes=passes,
        wasm_defines=wasm_defs,
    )
    return g, report


def _emit_ctrl1_wasm_header(report: FusionReport) -> str:
    lines = [
        "#pragma once",
        f"// Auto-generated by {COMPILER_VERSION} ({report.arch} / {report.game})",
        "// Compile-time WASM SIMD128 kernel specialization & tight L1 buffer capacities.",
        "",
    ]
    for k, v in report.wasm_defines.items():
        lines.append(f"#define {k} {v}")
    lines.append("")
    return "\n".join(lines)


def _emit_ctrl1_dual_spinor_js(
    sp: Any,
    params: np.ndarray,
    *,
    zero_bilinear: bool,
    fused_val_into_out: bool,
    split_pool_se: bool,
    max_batch: int,
    report: FusionReport,
) -> str:
    """Emit specialized Dual-Spinor + Quad-Query 8-MRT + L1 (dr,dc) Loxo2D LUT + Zero-log() WebGL2 runtime for Poincare H3."""
    R, C, N = sp.R, sp.C, sp.N
    N4 = (N + 3) // 4
    N2 = (N + 1) // 2
    N_FULL4 = N // 4
    N_REM4 = N % 4
    is_hex = (sp.sym_mode == 1)
    loxo_w = (2 * C - 1) if is_hex else C
    loxo_h1 = (2 * R - 1) if is_hex else R
    need_pool_fbo = bool(split_pool_se or (not fused_val_into_out))
    Cin4 = (sp.C_in + 3) // 4
    D = sp.D
    Hs = D // 3
    Hs2 = Hs // 2
    H = sp.H
    dh = sp.head_dim
    Da = sp.attn_dim
    Da4 = (Da + 3) // 4
    dff = sp.d_ff
    dff4 = (dff + 3) // 4
    dff16 = (dff4 + 3) // 4
    dff4_pad = dff16 * 4
    full_j16 = dff4 // 4
    rem_j4 = dff4 % 4
    ser = sp.se_r
    ser4 = (ser + 3) // 4
    K = sp.K
    use_loxo = sp.use_loxo_rel
    pol_mode = sp.policy_mode
    pol_rank = sp.pol_rank
    val_mode = sp.val_head_mode
    val_hid = sp.val_hid
    n_promo = sp.n_promo
    max_row_mult = max(64 if pol_mode == 2 else 1, Hs2, Da4, dff16, H, Cin4)

    # Exact post-FP16/INT8 folded constants matching WASM ctrl_build_layout_and_unpack bit-for-bit!
    sa_arr = _fp16_round_arr(params[sp.offsets["sa"] : sp.offsets["sa"] + K])
    sm_arr = _fp16_round_arr(params[sp.offsets["sm"] : sp.offsets["sm"] + K])
    kap_arr = _fp16_round_arr(params[sp.offsets["kap"] : sp.offsets["kap"] + Hs])
    ch_arr = [float(np.float32(0.25 * _sigf(float(v)))) for v in kap_arr]

    sa_glsl = ", ".join(_f32_lit(v) for v in sa_arr)
    sm_glsl = ", ".join(_f32_lit(v) for v in sm_arr)
    ch_glsl = ", ".join(_f32_lit(v) for v in ch_arr)

    loxo_consts = ""
    loxo_eta_js = "[]"
    loxo_del_js = "[]"
    if use_loxo:
        la = _fp16_round_arr(params[sp.offsets["b0_loxo_a"] : sp.offsets["b0_loxo_a"] + H])
        lb = _fp16_round_arr(params[sp.offsets["b0_loxo_b"] : sp.offsets["b0_loxo_b"] + H])
        eta_vals = [_spf(float(v)) for v in la]
        del_vals = [_spf(float(v)) for v in lb]
        loxo_eta_js = "[" + ", ".join(_f32_lit(v) for v in eta_vals) + "]"
        loxo_del_js = "[" + ", ".join(_f32_lit(v) for v in del_vals) + "]"

    bpol_lit = _f32_lit(_int8_vec_round_scalar(float(params[sp.offsets["bpol"]]))) if pol_mode != 2 else "0.0"
    bpass_lit = _f32_lit(_int8_vec_round_scalar(float(params[sp.offsets["bpass"]]))) if pol_mode == 1 else "0.0"

    # Build Dual-Query Shared-KV 4-MRT Attention loop (optimal register footprint & full SM warp occupancy!):
    #   - USE_LOXO==1: L1-resident 2D (dr,dc) LUT (361x smaller on 19x19!) + Branchless Zero-log() Flash-Softmax
    #                  + nested (rj, cj) loop eliminating ALL integer div/mod & warp divergence inside O(N^2)!
    #   - USE_LOXO==0: j4-vectorized u_rel fetch + Branchless online softmax (zero warp divergence)!
    def _build_attn_loop(q_names: List[str]) -> str:
        if use_loxo:
            init_lines = [
                f"  int r{q} = sq{q} / C_DIM, c{q} = sq{q} - r{q} * C_DIM; float q{q}0s = qi{q}0.x * INV_SDH;"
                for q in q_names
            ]
            state_lines = [
                f"  float m{q} = -1e30, l{q} = 0.0; vec4 acc{q}0 = vec4(0.0), acc{q}1 = vec4(0.0);"
                for q in q_names
            ]
            row_lines = [
                (
                    f"    int row{q} = hBase + (r{q} - rj + {R - 1});"
                    if is_hex
                    else f"    int row{q} = hBase + abs(r{q} - rj);"
                )
                for q in q_names
            ]
            q_bodies = []
            for q in q_names:
                dc_expr = f"(c{q} - cj + {C - 1})" if is_hex else f"abs(c{q} - cj)"
                q_bodies.append(
                    f"      {{\n"
                    f"        float sd = dot(qi{q}0, kj0) + dot(qi{q}1, kj1);\n"
                    f"        vec4 lp = texelFetch(u_rel, ivec2({dc_expr}, row{q}), 0);\n"
                    f"        float den = 1.0 + uj * lp.x;\n"
                    f"        float z = (((uj + lp.x) * (Nj * q{q}0s) + lp.y * (sd - qi{q}0.x * kj0.x)) / den) + lp.z;\n"
                    f"        float mn = max(m{q}, z);\n"
                    f"        float a = exp(m{q} - mn), b = (lp.w * den) * exp(z - mn);\n"
                    f"        acc{q}0 = acc{q}0 * a + vj0 * b; acc{q}1 = acc{q}1 * a + vj1 * b; l{q} = l{q} * a + b; m{q} = mn;\n"
                    f"      }}"
                )
            return (
                "\n".join(init_lines) + "\n"
                + "\n".join(state_lines) + "\n"
                + f"  int hBase = h * {loxo_h1};\n"
                + "  int j = 0;\n"
                + "  for (int rj = 0; rj < R_DIM; ++rj) {\n"
                + "\n".join(row_lines) + "\n"
                + "    for (int cj = 0; cj < C_DIM; ++cj, ++j) {\n"
                + "      vec4 kj0 = texelFetch(u_k, ivec2(j, row0 + 0), 0);\n"
                + "      vec4 kj1 = texelFetch(u_k, ivec2(j, row0 + 1), 0);\n"
                + "      vec4 vj0 = texelFetch(u_v, ivec2(j, row0 + 0), 0);\n"
                + "      vec4 vj1 = texelFetch(u_v, ivec2(j, row0 + 1), 0);\n"
                + "      float Nj = sqrt(dot(kj0, kj0) + dot(kj1, kj1) + 1e-12);\n"
                + "      float uj = clamp(kj0.x / Nj, -0.999999, 0.999999);\n"
                + "\n".join(q_bodies) + "\n"
                + "    }\n"
                + "  }"
            )
        else:
            rel_rows = [f"  int relRow{q} = h * N_DIM + sq{q};" for q in q_names]
            state_lines = [
                f"  float m{q} = -1e30, l{q} = 0.0; vec4 acc{q}0 = vec4(0.0), acc{q}1 = vec4(0.0);"
                for q in q_names
            ]
            def _key_step(j_expr: str, sw: str, r_pref: str) -> str:
                lines = [
                    f"    {{ int j = {j_expr};",
                    "      vec4 kj0 = texelFetch(u_k, ivec2(j, row0 + 0), 0);",
                    "      vec4 kj1 = texelFetch(u_k, ivec2(j, row0 + 1), 0);",
                    "      vec4 vj0 = texelFetch(u_v, ivec2(j, row0 + 0), 0);",
                    "      vec4 vj1 = texelFetch(u_v, ivec2(j, row0 + 1), 0);",
                ]
                for q in q_names:
                    lines.append(
                        f"      {{ float sc = (dot(qi{q}0, kj0) + dot(qi{q}1, kj1)) * INV_SDH + {r_pref}{q}.{sw}; "
                        f"float mn = max(m{q}, sc), a = exp(m{q} - mn), b = exp(sc - mn); "
                        f"acc{q}0 = acc{q}0 * a + vj0 * b; acc{q}1 = acc{q}1 * a + vj1 * b; l{q} = l{q} * a + b; m{q} = mn; }}"
                    )
                lines.append("    }")
                return "\n".join(lines)

            fetch_r = [f"    vec4 r{q} = texelFetch(u_rel, ivec2(j4, relRow{q}), 0);" for q in q_names]
            main_steps = [_key_step(f"jb + {k}", sw, "r") for k, sw in enumerate(("x", "y", "z", "w"))]
            tail_parts = []
            if N_REM4 > 0:
                for q in q_names:
                    tail_parts.append(f"  vec4 tr{q} = texelFetch(u_rel, ivec2({N_FULL4}, relRow{q}), 0);")
                for idx, sw in enumerate(("x", "y", "z", "w")[:N_REM4]):
                    tail_parts.append(_key_step(f"{N_FULL4 * 4 + idx}", sw, "tr"))
            return (
                "\n".join(rel_rows) + "\n"
                + "\n".join(state_lines) + "\n"
                + f"  for (int j4 = 0; j4 < {N_FULL4}; ++j4) {{\n"
                + "\n".join(fetch_r) + "\n"
                + "    int jb = j4 << 2;\n"
                + "\n".join(main_steps) + "\n"
                + "  }\n"
                + "\n".join(tail_parts)
            )

    attn_loop_q2_glsl = _build_attn_loop(["A", "B"])

    # 100% branch-free Transposed 4-Row Dense RGBA32F SwiGLU body (zero wasted .w, pure vec4 FMA!)
    # tWgu layout: W = D_DIM, H = 2 * DFF4_PAD (rows 0..DFF4_PAD-1 = Gate, DFF4_PAD..2*DFF4_PAD-1 = Up; padded rows = 0)
    def _wgu_fma(acc_var: str, row_var: str) -> str:
        return (
            f"    {acc_var} += texelFetch(u_wgu, ivec2(d0 + 0, {row_var}), 0) * v0.x\n"
            f"         + texelFetch(u_wgu, ivec2(d0 + 1, {row_var}), 0) * v0.y\n"
            f"         + texelFetch(u_wgu, ivec2(d0 + 2, {row_var}), 0) * v0.z\n"
            f"         + texelFetch(u_wgu, ivec2(d1 + 0, {row_var}), 0) * v1.x\n"
            f"         + texelFetch(u_wgu, ivec2(d1 + 1, {row_var}), 0) * v1.y\n"
            f"         + texelFetch(u_wgu, ivec2(d1 + 2, {row_var}), 0) * v1.z;\n"
        )

    swiglu_body = (
        "  int g0r = j4 + 0, g1r = j4 + 1, g2r = j4 + 2, g3r = j4 + 3;\n"
        "  int u0r = DFF4_PAD + g0r, u1r = DFF4_PAD + g1r, u2r = DFF4_PAD + g2r, u3r = DFF4_PAD + g3r;\n"
        "  for (int h2 = 0; h2 < HS2_DIM; ++h2) {\n"
        "    vec3 v0 = texelFetch(u_u0, ivec2(sq, bh2 + h2), 0).xyz;\n"
        "    vec3 v1 = texelFetch(u_u1, ivec2(sq, bh2 + h2), 0).xyz;\n"
        "    int d0 = (h2 << 1) * 3, d1 = d0 + 3;\n"
        + _wgu_fma("g0", "g0r")
        + _wgu_fma("u0", "u0r")
        + _wgu_fma("g1", "g1r")
        + _wgu_fma("u1", "u1r")
        + _wgu_fma("g2", "g2r")
        + _wgu_fma("u2", "u2r")
        + _wgu_fma("g3", "g3r")
        + _wgu_fma("u3", "u3r")
        + "  }"
    )

    # Branchless FusedPoolSE1 init & accumulate when se_r % 4 == 0
    if ser % 4 == 0:
        se1_bias_glsl = """  vec4 acc = vec4(
    texelFetch(u_se1, ivec2(2 * HS_DIM, r0 + 0), 0).x,
    texelFetch(u_se1, ivec2(2 * HS_DIM, r0 + 1), 0).x,
    texelFetch(u_se1, ivec2(2 * HS_DIM, r0 + 2), 0).x,
    texelFetch(u_se1, ivec2(2 * HS_DIM, r0 + 3), 0).x
  );"""
        se1_acc_glsl = """    acc.x += dot(texelFetch(u_se1, ivec2(h0, r0 + 0), 0).xyz, m0)
           + dot(texelFetch(u_se1, ivec2(h1, r0 + 0), 0).xyz, m1)
           + dot(texelFetch(u_se1, ivec2(HS_DIM + h0, r0 + 0), 0).xyz, ps0)
           + dot(texelFetch(u_se1, ivec2(HS_DIM + h1, r0 + 0), 0).xyz, ps1);
    acc.y += dot(texelFetch(u_se1, ivec2(h0, r0 + 1), 0).xyz, m0)
           + dot(texelFetch(u_se1, ivec2(h1, r0 + 1), 0).xyz, m1)
           + dot(texelFetch(u_se1, ivec2(HS_DIM + h0, r0 + 1), 0).xyz, ps0)
           + dot(texelFetch(u_se1, ivec2(HS_DIM + h1, r0 + 1), 0).xyz, ps1);
    acc.z += dot(texelFetch(u_se1, ivec2(h0, r0 + 2), 0).xyz, m0)
           + dot(texelFetch(u_se1, ivec2(h1, r0 + 2), 0).xyz, m1)
           + dot(texelFetch(u_se1, ivec2(HS_DIM + h0, r0 + 2), 0).xyz, ps0)
           + dot(texelFetch(u_se1, ivec2(HS_DIM + h1, r0 + 2), 0).xyz, ps1);
    acc.w += dot(texelFetch(u_se1, ivec2(h0, r0 + 3), 0).xyz, m0)
           + dot(texelFetch(u_se1, ivec2(h1, r0 + 3), 0).xyz, m1)
           + dot(texelFetch(u_se1, ivec2(HS_DIM + h0, r0 + 3), 0).xyz, ps0)
           + dot(texelFetch(u_se1, ivec2(HS_DIM + h1, r0 + 3), 0).xyz, ps1);"""
    else:
        se1_bias_glsl = """  vec4 acc = vec4(
    texelFetch(u_se1, ivec2(2 * HS_DIM, r0 + 0), 0).x,
    (r0 + 1 < SER_DIM) ? texelFetch(u_se1, ivec2(2 * HS_DIM, r0 + 1), 0).x : 0.0,
    (r0 + 2 < SER_DIM) ? texelFetch(u_se1, ivec2(2 * HS_DIM, r0 + 2), 0).x : 0.0,
    (r0 + 3 < SER_DIM) ? texelFetch(u_se1, ivec2(2 * HS_DIM, r0 + 3), 0).x : 0.0
  );"""
        se1_acc_glsl = """    for (int t = 0; t < 4; ++t) {
      int r = r0 + t;
      if (r >= SER_DIM) continue;
      acc[t] += dot(texelFetch(u_se1, ivec2(h0, r), 0).xyz, m0)
              + dot(texelFetch(u_se1, ivec2(h1, r), 0).xyz, m1)
              + dot(texelFetch(u_se1, ivec2(HS_DIM + h0, r), 0).xyz, ps0)
              + dot(texelFetch(u_se1, ivec2(HS_DIM + h1, r), 0).xyz, ps1);
    }"""

    # Branch-free MlpUpd W_dn accumulation (Dual-Spinor!)
    def _wdn_tap(hvar: str, cvar: str) -> str:
        return (
            f"    mm0.x += dot(texelFetch(u_wdn, ivec2({cvar} + 0, ho0), 0), {hvar});\n"
            f"    mm0.y += dot(texelFetch(u_wdn, ivec2({cvar} + 1, ho0), 0), {hvar});\n"
            f"    mm0.z += dot(texelFetch(u_wdn, ivec2({cvar} + 2, ho0), 0), {hvar});\n"
            f"    mm1.x += dot(texelFetch(u_wdn, ivec2({cvar} + 0, ho1), 0), {hvar});\n"
            f"    mm1.y += dot(texelFetch(u_wdn, ivec2({cvar} + 1, ho1), 0), {hvar});\n"
            f"    mm1.z += dot(texelFetch(u_wdn, ivec2({cvar} + 2, ho1), 0), {hvar});\n"
        )

    wdn_tail_lines = []
    if rem_j4 > 0:
        wdn_tail_lines.append(f"  {{ int yt = bj + {full_j16}; int jt = {full_j16 * 4};")
        for ti in range(rem_j4):
            wdn_tail_lines.append(f"    vec4 th{ti} = texelFetch(u_h{ti}, ivec2(sq, yt), 0); int tc{ti} = (jt + {ti}) * 3;")
            wdn_tail_lines.append(_wdn_tap(f"th{ti}", f"tc{ti}"))
        wdn_tail_lines.append("  }")
    wdn_tail_glsl = "\n".join(wdn_tail_lines)

    wdn_body_glsl = f"""
  vec3 mm0 = vec3(0.0), mm1 = vec3(0.0);
  for (int j16 = 0; j16 < {full_j16}; ++j16) {{
    int y = bj + j16;
    int j4 = j16 << 2;
    vec4 h0 = texelFetch(u_h0, ivec2(sq, y), 0); int c0 = (j4 + 0) * 3;
{_wdn_tap("h0", "c0")}    vec4 h1 = texelFetch(u_h1, ivec2(sq, y), 0); int c1 = (j4 + 1) * 3;
{_wdn_tap("h1", "c1")}    vec4 h2 = texelFetch(u_h2, ivec2(sq, y), 0); int c2 = (j4 + 2) * 3;
{_wdn_tap("h2", "c2")}    vec4 h3 = texelFetch(u_h3, ivec2(sq, y), 0); int c3 = (j4 + 3) * 3;
{_wdn_tap("h3", "c3")}  }}
{wdn_tail_glsl}
"""

    # Build specialized Value + Output readout shaders
    eval_feat_fn = """
float eval_feat_row(int r, int b) {
  int bh2 = b * HS2_DIM;
  float s = texelFetch(u_valw, ivec2(2 * HS_DIM + CIN4_DIM, r), 0).x;
  for (int h2 = 0; h2 < HS2_DIM; ++h2) {
    int h0 = h2 << 1, h1 = h0 + 1;
    vec3 gm0 = texelFetch(u_mu0,  ivec2(0, bh2 + h2), 0).xyz;
    vec3 gm1 = texelFetch(u_mu1,  ivec2(0, bh2 + h2), 0).xyz;
    vec3 gs0 = texelFetch(u_std0, ivec2(0, bh2 + h2), 0).xyz;
    vec3 gs1 = texelFetch(u_std1, ivec2(0, bh2 + h2), 0).xyz;
    s += dot(texelFetch(u_valw, ivec2(h0, r), 0).xyz, gm0)
       + dot(texelFetch(u_valw, ivec2(h1, r), 0).xyz, gm1)
       + dot(texelFetch(u_valw, ivec2(HS_DIM + h0, r), 0).xyz, gs0)
       + dot(texelFetch(u_valw, ivec2(HS_DIM + h1, r), 0).xyz, gs1);
  }
  for (int c4 = 0; c4 < CIN4_DIM; ++c4) {
    s += dot(texelFetch(u_valw, ivec2(2 * HS_DIM + c4, r), 0), texelFetch(u_gap, ivec2(c4, b), 0));
  }
  return s;
}"""

    if val_mode == 0:
        val_compute = """
    val = my_tanh(eval_feat_row(0, b));
    mar = my_tanh(eval_feat_row(1, b));"""
    elif val_mode == 1:
        val_compute = """
    vec3 z = vec3(eval_feat_row(0, b), eval_feat_row(1, b), eval_feat_row(2, b));
    float mx = max(z.x, max(z.y, z.z));
    vec3 e = exp(z - vec3(mx));
    float inv = 1.0 / (e.x + e.y + e.z);
    val = (e.x - e.z) * inv;
    mar = e.y * inv;"""
    else:
        val_compute = f"""
    vec4 hv[4];
    for (int j4 = 0; j4 < 4; ++j4) {{
      vec4 v = vec4(0.0);
      for (int t = 0; t < 4; ++t) {{
        int j = j4 * 4 + t;
        if (j < {val_hid}) v[t] = my_silu(eval_feat_row(j, b));
      }}
      hv[j4] = v;
    }}
    vec3 z = vec3(0.0);
    for (int k = 0; k < 3; ++k) {{
      float acc = texelFetch(u_vwdl2, ivec2(4, k), 0).x;
      for (int j4 = 0; j4 < 4; ++j4) acc += dot(texelFetch(u_vwdl2, ivec2(j4, k), 0), hv[j4]);
      z[k] = acc;
    }}
    float mx = max(z.x, max(z.y, z.z));
    vec3 e = exp(z - vec3(mx));
    float inv = 1.0 / (e.x + e.y + e.z);
    val = (e.x - e.z) * inv;
    mar = e.y * inv;"""

    if fused_val_into_out:
        val_aux_w = 0
        val_aux_init_js = "    this.pValAux = null;"
        out_init_js = f"""    // Fused FinalPool + Value/Margin + PerSite Policy Readout (0 PoolStats/ValAux FBOs!)
    this.pOut = this._makeProg(`${{HDR}}
uniform sampler2D u_u0;
uniform sampler2D u_u1;
uniform sampler2D u_gap;
uniform sampler2D u_polw;
uniform sampler2D u_valw;
layout(location=0) out vec4 out_res;
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int x = fc.x, b = fc.y;
  int bh2 = b * HS2_DIM;
  if (x == N4_DIM) {{
    float sv = texelFetch(u_valw, ivec2(2 * HS_DIM + CIN4_DIM, 0), 0).x;
    float sm = texelFetch(u_valw, ivec2(2 * HS_DIM + CIN4_DIM, 1), 0).x;
    for (int h2 = 0; h2 < HS2_DIM; ++h2) {{
      int y = bh2 + h2;
      vec3 m0 = vec3(0.0), m1 = vec3(0.0);
      for (int sq = 0; sq < N_DIM; ++sq) {{
        m0 += texelFetch(u_u0, ivec2(sq, y), 0).xyz;
        m1 += texelFetch(u_u1, ivec2(sq, y), 0).xyz;
      }}
      m0 /= float(N_DIM); m1 /= float(N_DIM);
      vec3 v0 = vec3(0.0), v1 = vec3(0.0);
      for (int sq = 0; sq < N_DIM; ++sq) {{
        vec3 d0 = texelFetch(u_u0, ivec2(sq, y), 0).xyz - m0;
        vec3 d1 = texelFetch(u_u1, ivec2(sq, y), 0).xyz - m1;
        v0 += d0 * d0; v1 += d1 * d1;
      }}
      vec3 gs0 = sqrt(v0 / float(N_DIM) + vec3(1e-6));
      vec3 gs1 = sqrt(v1 / float(N_DIM) + vec3(1e-6));
      int h0 = h2 << 1, h1 = h0 + 1;
      sv += dot(texelFetch(u_valw, ivec2(h0, 0), 0).xyz, m0) + dot(texelFetch(u_valw, ivec2(h1, 0), 0).xyz, m1)
          + dot(texelFetch(u_valw, ivec2(HS_DIM + h0, 0), 0).xyz, gs0) + dot(texelFetch(u_valw, ivec2(HS_DIM + h1, 0), 0).xyz, gs1);
      sm += dot(texelFetch(u_valw, ivec2(h0, 1), 0).xyz, m0) + dot(texelFetch(u_valw, ivec2(h1, 1), 0).xyz, m1)
          + dot(texelFetch(u_valw, ivec2(HS_DIM + h0, 1), 0).xyz, gs0) + dot(texelFetch(u_valw, ivec2(HS_DIM + h1, 1), 0).xyz, gs1);
    }}
    for (int c4 = 0; c4 < CIN4_DIM; ++c4) {{
      vec4 gp = texelFetch(u_gap, ivec2(c4, b), 0);
      sv += dot(texelFetch(u_valw, ivec2(2 * HS_DIM + c4, 0), 0), gp);
      sm += dot(texelFetch(u_valw, ivec2(2 * HS_DIM + c4, 1), 0), gp);
    }}
    out_res = vec4(0.0, my_tanh(sv), my_tanh(sm), 0.0);
    return;
  }}
  vec4 res = vec4(0.0);
  for (int t = 0; t < 4; ++t) {{
    int sq = x * 4 + t;
    if (sq >= N_DIM) continue;
    float v = {bpol_lit};
    for (int h2 = 0; h2 < HS2_DIM; ++h2) {{
      int h0 = h2 << 1;
      vec3 s0 = texelFetch(u_u0, ivec2(sq, bh2 + h2), 0).xyz;
      vec3 s1 = texelFetch(u_u1, ivec2(sq, bh2 + h2), 0).xyz;
      v += dot(texelFetch(u_polw, ivec2(h0, 0), 0).xyz, s0)
         + dot(texelFetch(u_polw, ivec2(h0 + 1, 0), 0).xyz, s1);
    }}
    res[t] = v;
  }}
  out_res = res;
}}`, [['u_u0', 0], ['u_u1', 1], ['u_gap', 2], ['u_polw', 3], ['u_valw', 4]]);"""
        epilogue_dispatch_js = """
    // Fused FinalPool + Val/Mar + Policy Readout (zero PoolStats / ValAux FBOs!)
    this._draw(this.fOut, this.outW, B, this.pOut);
    this._bind(0, this.tU0);
    this._bind(1, this.tU1);
    this._bind(2, this.tGap);
    this._bind(3, this.tPolW);
    this._bind(4, this.tValW);
    gl.drawArrays(gl.TRIANGLES, 0, 3);"""
    elif pol_mode == 2:
        val_aux_w = 2
        vwdl2_unif_2 = "uniform sampler2D u_vwdl2;\n" if val_mode == 2 else ""
        vwdl2_samp_2 = ", ['u_vwdl2', 6]" if val_mode == 2 else ""
        vwdl2_bind_2 = "\n    this._bind(6, this.tVwdl2);" if val_mode == 2 else ""
        val_aux_init_js = f"""    this.pValAux = this._makeProg(`${{HDR}}
uniform sampler2D u_mu0;
uniform sampler2D u_mu1;
uniform sampler2D u_std0;
uniform sampler2D u_std1;
uniform sampler2D u_gap;
uniform sampler2D u_valw;
{vwdl2_unif_2}layout(location=0) out vec4 out_aux;
{eval_feat_fn}
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int col = fc.x, b = fc.y;
  if (col == 0) {{
    float val = 0.0, mar = 0.0;
{val_compute}
    out_aux = vec4(val, mar, 0.0, 0.0);
    return;
  }}
  out_aux = vec4(eval_feat_row(16, b), eval_feat_row(17, b), eval_feat_row(18, b), eval_feat_row(19, b));
}}`, [['u_mu0', 0], ['u_mu1', 1], ['u_std0', 2], ['u_std1', 3], ['u_gap', 4], ['u_valw', 5]{vwdl2_samp_2}]);"""
        out_init_js = """    // 4-Row Fused Bilinear Chess Readout (4x fewer u_u0/u_u1 loads!)
    this.pOut = this._makeProg(`${HDR}
uniform sampler2D u_u0;
uniform sampler2D u_u1;
uniform sampler2D u_polw;
uniform sampler2D u_aux;
layout(location=0) out vec4 out_res;
vec4 dot_row4(int sq, int bh2, int r0) {
  vec4 acc = vec4(0.0);
  for (int h2 = 0; h2 < HS2_DIM; ++h2) {
    int h0 = h2 << 1, h1 = h0 + 1;
    vec3 s0 = texelFetch(u_u0, ivec2(sq, bh2 + h2), 0).xyz;
    vec3 s1 = texelFetch(u_u1, ivec2(sq, bh2 + h2), 0).xyz;
    acc.x += dot(texelFetch(u_polw, ivec2(h0, r0 + 0), 0).xyz, s0) + dot(texelFetch(u_polw, ivec2(h1, r0 + 0), 0).xyz, s1);
    acc.y += dot(texelFetch(u_polw, ivec2(h0, r0 + 1), 0).xyz, s0) + dot(texelFetch(u_polw, ivec2(h1, r0 + 1), 0).xyz, s1);
    acc.z += dot(texelFetch(u_polw, ivec2(h0, r0 + 2), 0).xyz, s0) + dot(texelFetch(u_polw, ivec2(h1, r0 + 2), 0).xyz, s1);
    acc.w += dot(texelFetch(u_polw, ivec2(h0, r0 + 3), 0).xyz, s0) + dot(texelFetch(u_polw, ivec2(h1, r0 + 3), 0).xyz, s1);
  }
  return acc;
}
vec2 dot_row2(int sq, int bh2, int r0) {
  vec2 acc = vec2(0.0);
  for (int h2 = 0; h2 < HS2_DIM; ++h2) {
    int h0 = h2 << 1, h1 = h0 + 1;
    vec3 s0 = texelFetch(u_u0, ivec2(sq, bh2 + h2), 0).xyz;
    vec3 s1 = texelFetch(u_u1, ivec2(sq, bh2 + h2), 0).xyz;
    acc.x += dot(texelFetch(u_polw, ivec2(h0, r0 + 0), 0).xyz, s0) + dot(texelFetch(u_polw, ivec2(h1, r0 + 0), 0).xyz, s1);
    acc.y += dot(texelFetch(u_polw, ivec2(h0, r0 + 1), 0).xyz, s0) + dot(texelFetch(u_polw, ivec2(h1, r0 + 1), 0).xyz, s1);
  }
  return acc;
}
void main() {
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int col = fc.x;
  int b = fc.y >> 6;
  int sq = fc.y & 63;
  int bh2 = b * HS2_DIM;
  if (col < 4) {
    out_res = dot_row4(sq, bh2, col * 4);
  } else if (col < 8) {
    out_res = dot_row4(sq, bh2, 16 + (col - 4) * 4);
  } else if (col == 8) {
    vec4 av = texelFetch(u_aux, ivec2(0, b), 0);
    out_res = vec4(dot_row2(sq, bh2, 32), av.x, av.y);
  } else if (col == 9) {
    out_res = dot_row4(sq, bh2, 34);
  } else if (col == 10) {
    out_res = texelFetch(u_aux, ivec2(1, b), 0) + dot_row4(sq, bh2, 38);
  } else {
    out_res = vec4(0.0);
  }
}`, [['u_u0', 0], ['u_u1', 1], ['u_polw', 2], ['u_aux', 3]]);"""
        epilogue_dispatch_js = f"""
    this._draw(this.fValAux, 2, B, this.pValAux);
    this._bind(0, this.tPoolMu0);
    this._bind(1, this.tPoolMu1);
    this._bind(2, this.tPoolStd0);
    this._bind(3, this.tPoolStd1);
    this._bind(4, this.tGap);
    this._bind(5, this.tValW);{vwdl2_bind_2}
    gl.drawArrays(gl.TRIANGLES, 0, 3);

    this._draw(this.fOut, this.outW, B * 64, this.pOut);
    this._bind(0, this.tU0);
    this._bind(1, this.tU1);
    this._bind(2, this.tPolW);
    this._bind(3, this.tValAux);
    gl.drawArrays(gl.TRIANGLES, 0, 3);"""
    else:
        val_aux_w = 1 if zero_bilinear else (1 + (pol_rank + 3) // 4)
        pass_block = ""
        if pol_mode == 1:
            pass_block = f"""
    pass_lg = {bpass_lit};
    for (int h2 = 0; h2 < HS2_DIM; ++h2) {{
      int h0 = h2 << 1;
      pass_lg += dot(texelFetch(u_polw, ivec2(h0, 17), 0).xyz, texelFetch(u_mu0, ivec2(0, bh2 + h2), 0).xyz)
               + dot(texelFetch(u_polw, ivec2(h0 + 1, 17), 0).xyz, texelFetch(u_mu1, ivec2(0, bh2 + h2), 0).xyz);
    }}
    for (int c4 = 0; c4 < CIN4_DIM; ++c4)
      pass_lg += dot(texelFetch(u_valw, ivec2(2 * HS_DIM + c4, 28), 0), texelFetch(u_gap, ivec2(c4, b), 0));"""

        ctx_block = "" if zero_bilinear else f"""
  int r0 = (col - 1) * 4;
  vec4 cv = vec4(0.0);
  for (int t = 0; t < 4; ++t) {{
    int r = r0 + t;
    if (r >= {pol_rank}) continue;
    float acc = 0.0;
    for (int h2 = 0; h2 < HS2_DIM; ++h2) {{
      int h0 = h2 << 1;
      acc += dot(texelFetch(u_polw, ivec2(h0, 9 + r), 0).xyz, texelFetch(u_mu0, ivec2(0, bh2 + h2), 0).xyz)
           + dot(texelFetch(u_polw, ivec2(h0 + 1, 9 + r), 0).xyz, texelFetch(u_mu1, ivec2(0, bh2 + h2), 0).xyz);
    }}
    for (int c4 = 0; c4 < CIN4_DIM; ++c4)
      acc += dot(texelFetch(u_valw, ivec2(2 * HS_DIM + c4, 20 + r), 0), texelFetch(u_gap, ivec2(c4, b), 0));
    cv[t] = acc;
  }}
  out_aux = cv;"""

        vwdl2_unif_p = "uniform sampler2D u_vwdl2;\n" if val_mode == 2 else ""
        vwdl2_samp_p = ", ['u_vwdl2', 7]" if val_mode == 2 else ""
        vwdl2_bind_p = "\n    this._bind(7, this.tVwdl2);" if val_mode == 2 else ""
        val_aux_init_js = f"""    this.pValAux = this._makeProg(`${{HDR}}
uniform sampler2D u_mu0;
uniform sampler2D u_mu1;
uniform sampler2D u_std0;
uniform sampler2D u_std1;
uniform sampler2D u_gap;
uniform sampler2D u_valw;
uniform sampler2D u_polw;
{vwdl2_unif_p}layout(location=0) out vec4 out_aux;
{eval_feat_fn}
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int col = fc.x, b = fc.y;
  int bh2 = b * HS2_DIM;
  if (col == 0) {{
    float val = 0.0, mar = 0.0, pass_lg = 0.0;
{val_compute}
{pass_block}
    out_aux = vec4(val, mar, pass_lg, 0.0);
    return;
  }}
{ctx_block}
}}`, [['u_mu0', 0], ['u_mu1', 1], ['u_std0', 2], ['u_std1', 3], ['u_gap', 4], ['u_valw', 5], ['u_polw', 6]{vwdl2_samp_p}]);"""

        if zero_bilinear:
            out_bilin_load = ""
            out_bilin_loop = ""
        else:
            out_bilin_load = (
                "  vec4 c0 = texelFetch(u_aux, ivec2(1, b), 0);\n"
                + ("  vec4 c1 = texelFetch(u_aux, ivec2(2, b), 0);\n" if pol_rank > 4 else "")
            )
            cr_expr = "(r < 4) ? c0[r] : c1[r - 4]" if pol_rank > 4 else "c0[r]"
            out_bilin_loop = f"""
      for (int r = 0; r < {pol_rank}; ++r) {{
        float cr = {cr_expr};
        v += (dot(texelFetch(u_polw, ivec2(h0, 1 + r), 0).xyz, s0)
            + dot(texelFetch(u_polw, ivec2(h0 + 1, 1 + r), 0).xyz, s1)) * cr;
      }}"""

        out_init_js = f"""    this.pOut = this._makeProg(`${{HDR}}
uniform sampler2D u_u0;
uniform sampler2D u_u1;
uniform sampler2D u_polw;
uniform sampler2D u_aux;
layout(location=0) out vec4 out_res;
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int x = fc.x, b = fc.y;
  if (x == N4_DIM) {{
    vec4 av = texelFetch(u_aux, ivec2(0, b), 0);
    out_res = vec4(av.z, av.x, av.y, 0.0);
    return;
  }}
  int bh2 = b * HS2_DIM;
{out_bilin_load}  vec4 res = vec4(0.0);
  for (int t = 0; t < 4; ++t) {{
    int sq = x * 4 + t;
    if (sq >= N_DIM) continue;
    float v = {bpol_lit};
    for (int h2 = 0; h2 < HS2_DIM; ++h2) {{
      int h0 = h2 << 1;
      vec3 s0 = texelFetch(u_u0, ivec2(sq, bh2 + h2), 0).xyz;
      vec3 s1 = texelFetch(u_u1, ivec2(sq, bh2 + h2), 0).xyz;
      v += dot(texelFetch(u_polw, ivec2(h0, 0), 0).xyz, s0)
         + dot(texelFetch(u_polw, ivec2(h0 + 1, 0), 0).xyz, s1);
{out_bilin_loop}
    }}
    res[t] = v;
  }}
  out_res = res;
}}`, [['u_u0', 0], ['u_u1', 1], ['u_polw', 2], ['u_aux', 3]]);"""
        epilogue_dispatch_js = f"""
    this._draw(this.fValAux, {val_aux_w}, B, this.pValAux);
    this._bind(0, this.tPoolMu0);
    this._bind(1, this.tPoolMu1);
    this._bind(2, this.tPoolStd0);
    this._bind(3, this.tPoolStd1);
    this._bind(4, this.tGap);
    this._bind(5, this.tValW);
    this._bind(6, this.tPolW);{vwdl2_bind_p}
    gl.drawArrays(gl.TRIANGLES, 0, 3);

    this._draw(this.fOut, this.outW, B, this.pOut);
    this._bind(0, this.tU0);
    this._bind(1, this.tU1);
    this._bind(2, this.tPolW);
    this._bind(3, this.tValAux);
    gl.drawArrays(gl.TRIANGLES, 0, 3);"""

    val_aux_alloc_js = (
        ""
        if fused_val_into_out
        else f"    this.tValAux = this._makeTexF32({val_aux_w}, B, null);\n    this.fValAux = this._makeFbo([this.tValAux]);"
    )
    upload_vwdl2_js = (
        "    this.tVwdl2 = this._makeTexF32(5, 3, f32(14, 5 * 3 * 4));"
        if val_mode == 2
        else ""
    )

    js = f"""// =============================================================================
// {COMPILER_VERSION} :: AOT Fused WebGL2 Runtime ({sp.arch_name} · {report.game})
// Draw calls: {report.unfused_draw_calls} unfused -> {report.baseline_draw_calls} baseline -> {report.fused_draw_calls} fused (-{report.draw_reduction_vs_unfused_pct:.1f}%)
// Passes: Dual-Spinor 4-MRT, PW+Wo Fusion, SE2+SpatialUpd Fusion, Dual-Query Shared-KV Attn,
//         Compile-Time Constant Folding, Branch-Free Unrolling, Static Texture-Unit RegAlloc (6..15)
// =============================================================================
class Ctrl1WebGL {{
  constructor(wasm) {{
    this.wasm = wasm;
    this.maxB = {max_batch};
    this.waveSlots = 3;
    this.ready = false;
    this.rendererInfo = 'Unavailable';
    this._memBuf = null;
    this._vpW = -1;
    this._vpH = -1;
    this._curProg = null;
    this._bound = new Array(16).fill(null);

    const spPtr = wasm.wasm_get_spec_ptr();
    const s32 = new Int32Array(wasm.memory.buffer, spPtr, 32);
    this.sp = {{
      game_id: s32[0], R: s32[1], C: s32[2], N: s32[3], C_in: s32[4], sym_mode: s32[5],
      rel_bins: s32[6], policy_mode: s32[7], pol_rank: s32[8], n_promo: s32[9],
      ctrl_type: s32[10], D: s32[11], H: s32[12], d_h: s32[13], d_ff: s32[14],
      L: s32[15], K: s32[16], se_r: s32[17], val_head_mode: s32[18], val_hid: s32[19], promo_mode: s32[20],
      use_loxo_rel: s32[21], stem_3x3: s32[22], total_params: s32[23],
      Hs: s32[24], Da: s32[25], Da4: s32[26], dff4: s32[27], ser4: s32[28], C_in4: s32[29], N4: s32[30],
    }};

    this.canvas = document.createElement('canvas');
    this.canvas.width = 64;
    this.canvas.height = 64;
    const gl = this.canvas.getContext('webgl2', {{
      antialias: false, depth: false, stencil: false, alpha: false,
      preserveDrawingBuffer: false, powerPreference: 'high-performance',
    }});
    if (!gl || !gl.getExtension('EXT_color_buffer_float')) return;
    this.gl = gl;
    this.canvas.addEventListener('webglcontextlost', (e) => {{ e.preventDefault(); this.ready = false; }});
    const maxTex = gl.getParameter(gl.MAX_TEXTURE_SIZE);
    this.maxB = Math.max(1, Math.min({max_batch}, Math.floor(maxTex / {max_row_mult})));
    const dbg = gl.getExtension('WEBGL_debug_renderer_info');
    this.rendererInfo = dbg ? gl.getParameter(dbg.UNMASKED_RENDERER_WEBGL) : gl.getParameter(gl.RENDERER);

    this.vao = gl.createVertexArray();
    gl.bindVertexArray(this.vao);
    gl.disable(gl.BLEND);
    gl.disable(gl.DEPTH_TEST);
    gl.disable(gl.SCISSOR_TEST);
    gl.disable(gl.CULL_FACE);

    this._initShaders();
    this._uploadStaticTextures();
    this._allocDynamicBuffers();
    this._pinStaticUnits();
    this.ready = true;
  }}

  _compileShader(type, src) {{
    const gl = this.gl;
    const sh = gl.createShader(type);
    gl.shaderSource(sh, src);
    gl.compileShader(sh);
    if (!gl.getShaderParameter(sh, gl.COMPILE_STATUS)) {{
      throw new Error('Fused Ctrl1 GLSL compile error:\\n' + gl.getShaderInfoLog(sh) + '\\n' + src.slice(0, 700));
    }}
    return sh;
  }}

  _makeProg(fsSrc, samplerBindings, extraUniforms = []) {{
    const gl = this.gl;
    const vs = this._compileShader(gl.VERTEX_SHADER, `#version 300 es
void main() {{
  vec2 p = vec2((gl_VertexID & 1) << 2, (gl_VertexID & 2) << 1) - 1.0;
  gl_Position = vec4(p, 0.0, 1.0);
}}`);
    const fs = this._compileShader(gl.FRAGMENT_SHADER, fsSrc);
    const prog = gl.createProgram();
    gl.attachShader(prog, vs);
    gl.attachShader(prog, fs);
    gl.linkProgram(prog);
    if (!gl.getProgramParameter(prog, gl.LINK_STATUS)) {{
      throw new Error('Fused Ctrl1 GLSL link error: ' + gl.getProgramInfoLog(prog));
    }}
    gl.deleteShader(vs);
    gl.deleteShader(fs);
    gl.useProgram(prog);
    this._curProg = prog;
    for (const [name, unit] of samplerBindings) {{
      const loc = gl.getUniformLocation(prog, name);
      if (loc !== null) gl.uniform1i(loc, unit);
    }}
    const locs = {{}};
    for (const u of extraUniforms) locs[u] = gl.getUniformLocation(prog, u);
    return {{ prog, locs }};
  }}

  _makeTexF32(w, h, data) {{
    const gl = this.gl;
    const tex = gl.createTexture();
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, tex);
    this._bound[0] = tex;
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MIN_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_MAG_FILTER, gl.NEAREST);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_S, gl.CLAMP_TO_EDGE);
    gl.texParameteri(gl.TEXTURE_2D, gl.TEXTURE_WRAP_T, gl.CLAMP_TO_EDGE);
    gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA32F, w, h, 0, gl.RGBA, gl.FLOAT, data);
    return tex;
  }}

  _makeFbo(textures) {{
    const gl = this.gl;
    const fbo = gl.createFramebuffer();
    gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);
    const bufs = [];
    for (let i = 0; i < textures.length; ++i) {{
      gl.framebufferTexture2D(gl.FRAMEBUFFER, gl.COLOR_ATTACHMENT0 + i, gl.TEXTURE_2D, textures[i], 0);
      bufs.push(gl.COLOR_ATTACHMENT0 + i);
    }}
    gl.drawBuffers(bufs);
    const st = gl.checkFramebufferStatus(gl.FRAMEBUFFER);
    if (st !== gl.FRAMEBUFFER_COMPLETE) throw new Error('Fused Ctrl1 FBO incomplete: 0x' + st.toString(16));
    return fbo;
  }}

  _bind(unit, tex) {{
    if (this._bound[unit] === tex) return;
    const gl = this.gl;
    gl.activeTexture(gl.TEXTURE0 + unit);
    gl.bindTexture(gl.TEXTURE_2D, tex);
    this._bound[unit] = tex;
  }}

  _draw(fbo, w, h, p) {{
    const gl = this.gl;
    gl.bindFramebuffer(gl.FRAMEBUFFER, fbo);
    if (w !== this._vpW || h !== this._vpH) {{
      gl.viewport(0, 0, w, h);
      this._vpW = w;
      this._vpH = h;
    }}
    if (this._curProg !== p.prog) {{
      gl.useProgram(p.prog);
      this._curProg = p.prog;
    }}
  }}

  _initShaders() {{
    const HDR = `#version 300 es
precision highp float;
#define R_DIM {R}
#define C_DIM {C}
#define N_DIM {N}
#define N4_DIM {N4}
#define CIN4_DIM {Cin4}
#define D_DIM {D}
#define HS_DIM {Hs}
#define HS2_DIM {Hs2}
#define H_DIM {H}
#define DH_DIM {dh}
#define DA_DIM {Da}
#define DA4_DIM {Da4}
#define DFF_DIM {dff}
#define DFF4_DIM {dff4}
#define DFF16_DIM {dff16}
#define DFF4_PAD {dff4_pad}
#define SER_DIM {ser}
#define SER4_DIM {ser4}
#define K_DIM {K}
const float SA[{K}] = float[{K}]({sa_glsl});
const float SM[{K}] = float[{K}]({sm_glsl});
const float CH[{Hs}] = float[{Hs}]({ch_glsl});
{loxo_consts}float my_tanh(float x) {{
  float ax = min(abs(x), 10.0);
  float e2 = exp(-2.0 * ax);
  float t = (1.0 - e2) / (1.0 + e2);
  return x >= 0.0 ? t : -t;
}}
float my_sig(float x) {{ return 1.0 / (1.0 + exp(-clamp(x, -40.0, 40.0))); }}
float my_silu(float x) {{ return x * my_sig(x); }}
vec3 poincare_upd(vec3 x, vec3 B, float c) {{
  float sc = inversesqrt(1.0 + (25.0 / 9.0) * c * dot(B, B));
  vec3 v = sc * B;
  float x2 = dot(x, x);
  float id = 1.0 / (1.0 + (0.15 * c) * x2);
  vec3 xt = id * x;
  float cxt2 = c * x2 * id * id;
  float cv2  = c * dot(v, v);
  float tcxv = 2.0 * c * dot(xt, v);
  return ((1.0 + tcxv + cv2) * xt + (1.0 - cxt2) * v) / (1.0 + tcxv + cxt2 * cv2);
}}
`;

    // 1. Dual-Spinor 4-MRT Stem + Poincare Proj + Tick0 Scale (W=N, H=B*Hs2)
    this.pStem = this._makeProg(`${{HDR}}
uniform sampler2D u_planes;
uniform sampler2D u_win;
uniform sampler2D u_sched;
layout(location=0) out vec4 out_x0;
layout(location=1) out vec4 out_x1;
layout(location=2) out vec4 out_u0;
layout(location=3) out vec4 out_u1;
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x;
  int b = fc.y / HS2_DIM;
  int h2 = fc.y - b * HS2_DIM;
  int h0 = h2 << 1, h1 = h0 + 1;
  int d0 = h0 * 3, d1 = h1 * 3;
  vec3 z0 = vec3(texelFetch(u_win, ivec2(CIN4_DIM, d0), 0).x, texelFetch(u_win, ivec2(CIN4_DIM, d0 + 1), 0).x, texelFetch(u_win, ivec2(CIN4_DIM, d0 + 2), 0).x);
  vec3 z1 = vec3(texelFetch(u_win, ivec2(CIN4_DIM, d1), 0).x, texelFetch(u_win, ivec2(CIN4_DIM, d1 + 1), 0).x, texelFetch(u_win, ivec2(CIN4_DIM, d1 + 2), 0).x);
  int bc = b * CIN4_DIM;
  for (int c4 = 0; c4 < CIN4_DIM; ++c4) {{
    vec4 pv = texelFetch(u_planes, ivec2(sq, bc + c4), 0);
    z0.x += dot(texelFetch(u_win, ivec2(c4, d0 + 0), 0), pv);
    z0.y += dot(texelFetch(u_win, ivec2(c4, d0 + 1), 0), pv);
    z0.z += dot(texelFetch(u_win, ivec2(c4, d0 + 2), 0), pv);
    z1.x += dot(texelFetch(u_win, ivec2(c4, d1 + 0), 0), pv);
    z1.y += dot(texelFetch(u_win, ivec2(c4, d1 + 1), 0), pv);
    z1.z += dot(texelFetch(u_win, ivec2(c4, d1 + 2), 0), pv);
  }}
  vec3 xo0 = z0 * inversesqrt(1.0 + (25.0 / 9.0) * CH[h0] * dot(z0, z0));
  vec3 xo1 = z1 * inversesqrt(1.0 + (25.0 / 9.0) * CH[h1] * dot(z1, z1));
  vec3 ga0 = texelFetch(u_sched, ivec2(h0, 2 * K_DIM), 0).xyz;
  vec3 ga1 = texelFetch(u_sched, ivec2(h1, 2 * K_DIM), 0).xyz;
  out_x0 = vec4(xo0, 0.0);
  out_x1 = vec4(xo1, 0.0);
  out_u0 = vec4(xo0 * (SA[0] * ga0), 0.0);
  out_u1 = vec4(xo1 * (SA[0] * ga1), 0.0);
}}`, [['u_planes', 0], ['u_win', 1], ['u_sched', 15]]);

    // 2. Global Average Pool of Input Planes (W=C_in4, H=B)
    this.pGap = this._makeProg(`${{HDR}}
uniform sampler2D u_planes;
layout(location=0) out vec4 out_gap;
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int y = fc.y * CIN4_DIM + fc.x;
  vec4 acc = vec4(0.0);
  for (int sq = 0; sq < N_DIM; ++sq) acc += texelFetch(u_planes, ivec2(sq, y), 0);
  out_gap = acc / float(N_DIM);
}}`, [['u_planes', 0]]);

    // 3. Dual-Spinor 2-MRT 5x5 Depthwise Conv (W=N, H=B*Hs2)
    this.pDw5 = this._makeProg(`${{HDR}}
uniform sampler2D u_u0;
uniform sampler2D u_u1;
uniform sampler2D u_dw5;
layout(location=0) out vec4 out_dw0;
layout(location=1) out vec4 out_dw1;
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x;
  int b = fc.y / HS2_DIM;
  int h2 = fc.y - b * HS2_DIM;
  int h0 = h2 << 1, h1 = h0 + 1;
  int r = sq / C_DIM, c = sq - r * C_DIM;
  int r0 = max(0, r - 2), r1 = min(R_DIM - 1, r + 2);
  int c0 = max(0, c - 2), c1 = min(C_DIM - 1, c + 2);
  vec3 acc0 = vec3(0.0), acc1 = vec3(0.0);
  for (int nr = r0; nr <= r1; ++nr) {{
    int ky5 = (nr - r + 2) * 5;
    int rowOff = nr * C_DIM;
    for (int nc = c0; nc <= c1; ++nc) {{
      int tap = ky5 + (nc - c + 2);
      int nsq = rowOff + nc;
      acc0 += texelFetch(u_dw5, ivec2(tap, h0), 0).xyz * texelFetch(u_u0, ivec2(nsq, fc.y), 0).xyz;
      acc1 += texelFetch(u_dw5, ivec2(tap, h1), 0).xyz * texelFetch(u_u1, ivec2(nsq, fc.y), 0).xyz;
    }}
  }}
  out_dw0 = vec4(acc0, 0.0);
  out_dw1 = vec4(acc1, 0.0);
}}`, [['u_u0', 0], ['u_u1', 1], ['u_dw5', 6]]);

    // 4. Transposed 4-Row Dense Dual-Spinor 3-MRT Fused QKV Projection (W=N, H=B*Da4)
    this.pQkv = this._makeProg(`${{HDR}}
uniform sampler2D u_u0;
uniform sampler2D u_u1;
uniform sampler2D u_wqkv;
layout(location=0) out vec4 out_q;
layout(location=1) out vec4 out_k;
layout(location=2) out vec4 out_v;
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x;
  int b = fc.y / DA4_DIM;
  int a4 = fc.y - b * DA4_DIM;
  int rq = a4, rk = DA4_DIM + a4, rv = 2 * DA4_DIM + a4;
  int bh2 = b * HS2_DIM;
  vec4 q = vec4(0.0), k = vec4(0.0), v = vec4(0.0);
  for (int h2 = 0; h2 < HS2_DIM; ++h2) {{
    vec3 u0 = texelFetch(u_u0, ivec2(sq, bh2 + h2), 0).xyz;
    vec3 u1 = texelFetch(u_u1, ivec2(sq, bh2 + h2), 0).xyz;
    int d0 = (h2 << 1) * 3, d1 = d0 + 3;
    q += texelFetch(u_wqkv, ivec2(d0 + 0, rq), 0) * u0.x
       + texelFetch(u_wqkv, ivec2(d0 + 1, rq), 0) * u0.y
       + texelFetch(u_wqkv, ivec2(d0 + 2, rq), 0) * u0.z
       + texelFetch(u_wqkv, ivec2(d1 + 0, rq), 0) * u1.x
       + texelFetch(u_wqkv, ivec2(d1 + 1, rq), 0) * u1.y
       + texelFetch(u_wqkv, ivec2(d1 + 2, rq), 0) * u1.z;
    k += texelFetch(u_wqkv, ivec2(d0 + 0, rk), 0) * u0.x
       + texelFetch(u_wqkv, ivec2(d0 + 1, rk), 0) * u0.y
       + texelFetch(u_wqkv, ivec2(d0 + 2, rk), 0) * u0.z
       + texelFetch(u_wqkv, ivec2(d1 + 0, rk), 0) * u1.x
       + texelFetch(u_wqkv, ivec2(d1 + 1, rk), 0) * u1.y
       + texelFetch(u_wqkv, ivec2(d1 + 2, rk), 0) * u1.z;
    v += texelFetch(u_wqkv, ivec2(d0 + 0, rv), 0) * u0.x
       + texelFetch(u_wqkv, ivec2(d0 + 1, rv), 0) * u0.y
       + texelFetch(u_wqkv, ivec2(d0 + 2, rv), 0) * u0.z
       + texelFetch(u_wqkv, ivec2(d1 + 0, rv), 0) * u1.x
       + texelFetch(u_wqkv, ivec2(d1 + 1, rv), 0) * u1.y
       + texelFetch(u_wqkv, ivec2(d1 + 2, rv), 0) * u1.z;
  }}
  out_q = q; out_k = k; out_v = v;
}}`, [['u_u0', 0], ['u_u1', 1], ['u_wqkv', 8]]);

    // 5. Dual-Query Shared-KV 4-MRT Attention + L1 (dr,dc) Loxo2D LUT + Branchless Zero-log() Flash-Softmax
    this.pAttn = this._makeProg(`${{HDR}}
uniform sampler2D u_q;
uniform sampler2D u_k;
uniform sampler2D u_v;
uniform sampler2D u_rel;
layout(location=0) out vec4 out_a0;
layout(location=1) out vec4 out_a1;
layout(location=2) out vec4 out_b0;
layout(location=3) out vec4 out_b1;
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sqA = fc.x << 1;
  int sqB = min(sqA + 1, N_DIM - 1);
  int b = fc.y / H_DIM;
  int h = fc.y - b * H_DIM;
  int row0 = b * DA4_DIM + (h << 1);
  vec4 qiA0 = texelFetch(u_q, ivec2(sqA, row0 + 0), 0);
  vec4 qiA1 = texelFetch(u_q, ivec2(sqA, row0 + 1), 0);
  vec4 qiB0 = texelFetch(u_q, ivec2(sqB, row0 + 0), 0);
  vec4 qiB1 = texelFetch(u_q, ivec2(sqB, row0 + 1), 0);
  const float INV_SDH = 1.0 / sqrt(float(DH_DIM));
{attn_loop_q2_glsl}
  float invA = 1.0 / lA, invB = 1.0 / lB;
  out_a0 = accA0 * invA; out_a1 = accA1 * invA;
  out_b0 = accB0 * invB; out_b1 = accB1 * invB;
}}`, [['u_q', 0], ['u_k', 1], ['u_v', 2], ['u_rel', 9]]);

    // 6. Vertically Fused Dual-Spinor SpatialMix (PW + W_o -> Ysp0, Ysp1; eliminates tPwOut!)
    this.pSpatialMix = this._makeProg(`${{HDR}}
uniform sampler2D u_dw0;
uniform sampler2D u_dw1;
uniform sampler2D u_a0;
uniform sampler2D u_a1;
uniform sampler2D u_b0;
uniform sampler2D u_b1;
uniform sampler2D u_wpw;
uniform sampler2D u_wo;
layout(location=0) out vec4 out_y0;
layout(location=1) out vec4 out_y1;
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x;
  int b = fc.y / HS2_DIM;
  int h2 = fc.y - b * HS2_DIM;
  int ho0 = h2 << 1, ho1 = ho0 + 1;
  int bh2 = b * HS2_DIM;
  vec3 acc0 = vec3(0.0), acc1 = vec3(0.0);
  for (int hi2 = 0; hi2 < HS2_DIM; ++hi2) {{
    vec3 v0 = texelFetch(u_dw0, ivec2(sq, bh2 + hi2), 0).xyz;
    vec3 v1 = texelFetch(u_dw1, ivec2(sq, bh2 + hi2), 0).xyz;
    int c0 = (hi2 << 1) * 3;
    int c1 = c0 + 3;
    acc0 += texelFetch(u_wpw, ivec2(c0 + 0, ho0), 0).xyz * v0.x
          + texelFetch(u_wpw, ivec2(c0 + 1, ho0), 0).xyz * v0.y
          + texelFetch(u_wpw, ivec2(c0 + 2, ho0), 0).xyz * v0.z
          + texelFetch(u_wpw, ivec2(c1 + 0, ho0), 0).xyz * v1.x
          + texelFetch(u_wpw, ivec2(c1 + 1, ho0), 0).xyz * v1.y
          + texelFetch(u_wpw, ivec2(c1 + 2, ho0), 0).xyz * v1.z;
    acc1 += texelFetch(u_wpw, ivec2(c0 + 0, ho1), 0).xyz * v0.x
          + texelFetch(u_wpw, ivec2(c0 + 1, ho1), 0).xyz * v0.y
          + texelFetch(u_wpw, ivec2(c0 + 2, ho1), 0).xyz * v0.z
          + texelFetch(u_wpw, ivec2(c1 + 0, ho1), 0).xyz * v1.x
          + texelFetch(u_wpw, ivec2(c1 + 1, ho1), 0).xyz * v1.y
          + texelFetch(u_wpw, ivec2(c1 + 2, ho1), 0).xyz * v1.z;
  }}
  int sq2 = sq >> 1;
  int bh = b * H_DIM;
  if ((sq & 1) != 0) {{
    for (int h = 0; h < H_DIM; ++h) {{
      vec4 ov0 = texelFetch(u_b0, ivec2(sq2, bh + h), 0);
      vec4 ov1 = texelFetch(u_b1, ivec2(sq2, bh + h), 0);
      int c0 = (h * 2 + 0) * 3;
      int c1 = (h * 2 + 1) * 3;
      acc0.x += dot(texelFetch(u_wo, ivec2(c0 + 0, ho0), 0), ov0) + dot(texelFetch(u_wo, ivec2(c1 + 0, ho0), 0), ov1);
      acc0.y += dot(texelFetch(u_wo, ivec2(c0 + 1, ho0), 0), ov0) + dot(texelFetch(u_wo, ivec2(c1 + 1, ho0), 0), ov1);
      acc0.z += dot(texelFetch(u_wo, ivec2(c0 + 2, ho0), 0), ov0) + dot(texelFetch(u_wo, ivec2(c1 + 2, ho0), 0), ov1);
      acc1.x += dot(texelFetch(u_wo, ivec2(c0 + 0, ho1), 0), ov0) + dot(texelFetch(u_wo, ivec2(c1 + 0, ho1), 0), ov1);
      acc1.y += dot(texelFetch(u_wo, ivec2(c0 + 1, ho1), 0), ov0) + dot(texelFetch(u_wo, ivec2(c1 + 1, ho1), 0), ov1);
      acc1.z += dot(texelFetch(u_wo, ivec2(c0 + 2, ho1), 0), ov0) + dot(texelFetch(u_wo, ivec2(c1 + 2, ho1), 0), ov1);
    }}
  }} else {{
    for (int h = 0; h < H_DIM; ++h) {{
      vec4 ov0 = texelFetch(u_a0, ivec2(sq2, bh + h), 0);
      vec4 ov1 = texelFetch(u_a1, ivec2(sq2, bh + h), 0);
      int c0 = (h * 2 + 0) * 3;
      int c1 = (h * 2 + 1) * 3;
      acc0.x += dot(texelFetch(u_wo, ivec2(c0 + 0, ho0), 0), ov0) + dot(texelFetch(u_wo, ivec2(c1 + 0, ho0), 0), ov1);
      acc0.y += dot(texelFetch(u_wo, ivec2(c0 + 1, ho0), 0), ov0) + dot(texelFetch(u_wo, ivec2(c1 + 1, ho0), 0), ov1);
      acc0.z += dot(texelFetch(u_wo, ivec2(c0 + 2, ho0), 0), ov0) + dot(texelFetch(u_wo, ivec2(c1 + 2, ho0), 0), ov1);
      acc1.x += dot(texelFetch(u_wo, ivec2(c0 + 0, ho1), 0), ov0) + dot(texelFetch(u_wo, ivec2(c1 + 0, ho1), 0), ov1);
      acc1.y += dot(texelFetch(u_wo, ivec2(c0 + 1, ho1), 0), ov0) + dot(texelFetch(u_wo, ivec2(c1 + 1, ho1), 0), ov1);
      acc1.z += dot(texelFetch(u_wo, ivec2(c0 + 2, ho1), 0), ov0) + dot(texelFetch(u_wo, ivec2(c1 + 2, ho1), 0), ov1);
    }}
  }}
  out_y0 = vec4(acc0, 0.0);
  out_y1 = vec4(acc1, 0.0);
}}`, [['u_dw0', 0], ['u_dw1', 1], ['u_a0', 2], ['u_a1', 3], ['u_b0', 4], ['u_b1', 5], ['u_wpw', 7], ['u_wo', 10]]);

    // 7. PoolStats (emitted when split_pool_se or when ValAux is not fused into pOut)
    {"" if not need_pool_fbo else '''this.pPoolStats = this._makeProg(`${HDR}
uniform sampler2D u_s0;
uniform sampler2D u_s1;
layout(location=0) out vec4 out_mu0;
layout(location=1) out vec4 out_mu1;
layout(location=2) out vec4 out_std0;
layout(location=3) out vec4 out_std1;
void main() {
  int y = int(gl_FragCoord.y);
  vec3 m0 = vec3(0.0), m1 = vec3(0.0);
  for (int sq = 0; sq < N_DIM; ++sq) {
    m0 += texelFetch(u_s0, ivec2(sq, y), 0).xyz;
    m1 += texelFetch(u_s1, ivec2(sq, y), 0).xyz;
  }
  m0 /= float(N_DIM); m1 /= float(N_DIM);
  vec3 v0 = vec3(0.0), v1 = vec3(0.0);
  for (int sq = 0; sq < N_DIM; ++sq) {
    vec3 d0 = texelFetch(u_s0, ivec2(sq, y), 0).xyz - m0;
    vec3 d1 = texelFetch(u_s1, ivec2(sq, y), 0).xyz - m1;
    v0 += d0 * d0; v1 += d1 * d1;
  }
  out_mu0  = vec4(m0, 0.0);
  out_mu1  = vec4(m1, 0.0);
  out_std0 = vec4(sqrt(v0 / float(N_DIM) + vec3(1e-6)), 0.0);
  out_std1 = vec4(sqrt(v1 / float(N_DIM) + vec3(1e-6)), 0.0);
}`, [['u_s0', 0], ['u_s1', 1]]);'''}

    // 8. SE Layer 1 (parallel PoolStats->SE1 on large boards N>=160; fused PoolSE1 on compact boards)
    {f'''this.pSe1 = this._makeProg(`${{HDR}}
uniform sampler2D u_mu0;
uniform sampler2D u_mu1;
uniform sampler2D u_std0;
uniform sampler2D u_std1;
uniform sampler2D u_se1;
layout(location=0) out vec4 out_h;
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int r0 = fc.x << 2, b = fc.y;
  int bh2 = b * HS2_DIM;
{se1_bias_glsl}
  for (int h2 = 0; h2 < HS2_DIM; ++h2) {{
    int y = bh2 + h2;
    vec3 m0  = texelFetch(u_mu0,  ivec2(0, y), 0).xyz;
    vec3 m1  = texelFetch(u_mu1,  ivec2(0, y), 0).xyz;
    vec3 ps0 = texelFetch(u_std0, ivec2(0, y), 0).xyz;
    vec3 ps1 = texelFetch(u_std1, ivec2(0, y), 0).xyz;
    int h0 = h2 << 1, h1 = h0 + 1;
{se1_acc_glsl}
  }}
  out_h = vec4(my_silu(acc.x), my_silu(acc.y), my_silu(acc.z), my_silu(acc.w));
}}`, [['u_mu0', 0], ['u_mu1', 1], ['u_std0', 2], ['u_std1', 3], ['u_se1', 11]]);''' if split_pool_se else f'''this.pSe1 = this._makeProg(`${{HDR}}
uniform sampler2D u_y0;
uniform sampler2D u_y1;
uniform sampler2D u_se1;
layout(location=0) out vec4 out_h;
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int r0 = fc.x << 2, b = fc.y;
  int bh2 = b * HS2_DIM;
{se1_bias_glsl}
  for (int h2 = 0; h2 < HS2_DIM; ++h2) {{
    int y = bh2 + h2;
    vec3 m0 = vec3(0.0), m1 = vec3(0.0);
    for (int sq = 0; sq < N_DIM; ++sq) {{
      m0 += texelFetch(u_y0, ivec2(sq, y), 0).xyz;
      m1 += texelFetch(u_y1, ivec2(sq, y), 0).xyz;
    }}
    m0 /= float(N_DIM); m1 /= float(N_DIM);
    vec3 v0 = vec3(0.0), v1 = vec3(0.0);
    for (int sq = 0; sq < N_DIM; ++sq) {{
      vec3 d0 = texelFetch(u_y0, ivec2(sq, y), 0).xyz - m0;
      vec3 d1 = texelFetch(u_y1, ivec2(sq, y), 0).xyz - m1;
      v0 += d0 * d0; v1 += d1 * d1;
    }}
    vec3 ps0 = sqrt(v0 / float(N_DIM) + vec3(1e-6));
    vec3 ps1 = sqrt(v1 / float(N_DIM) + vec3(1e-6));
    int h0 = h2 << 1, h1 = h0 + 1;
{se1_acc_glsl}
  }}
  out_h = vec4(my_silu(acc.x), my_silu(acc.y), my_silu(acc.z), my_silu(acc.w));
}}`, [['u_y0', 0], ['u_y1', 1], ['u_se1', 11]]);'''}

    // 9. Vertically Fused Dual-Spinor 4-MRT SE2 + SpatialUpd + MLP Scale (eliminates tSeGb!)
    this.pSpatialUpd = this._makeProg(`${{HDR}}
uniform sampler2D u_x0;
uniform sampler2D u_x1;
uniform sampler2D u_y0;
uniform sampler2D u_y1;
uniform sampler2D u_seh;
uniform sampler2D u_se2;
uniform sampler2D u_sched;
uniform int u_k;
layout(location=0) out vec4 out_x0;
layout(location=1) out vec4 out_x1;
layout(location=2) out vec4 out_u0;
layout(location=3) out vec4 out_u1;
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int b = fc.y / HS2_DIM;
  int h2 = fc.y - b * HS2_DIM;
  int h0 = h2 << 1, h1 = h0 + 1;
  int g0b = h0 * 3, g1b = h1 * 3;
  int b0b = D_DIM + g0b, b1b = D_DIM + g1b;
  vec3 gam0 = vec3(texelFetch(u_se2, ivec2(SER4_DIM, g0b), 0).x, texelFetch(u_se2, ivec2(SER4_DIM, g0b + 1), 0).x, texelFetch(u_se2, ivec2(SER4_DIM, g0b + 2), 0).x);
  vec3 gam1 = vec3(texelFetch(u_se2, ivec2(SER4_DIM, g1b), 0).x, texelFetch(u_se2, ivec2(SER4_DIM, g1b + 1), 0).x, texelFetch(u_se2, ivec2(SER4_DIM, g1b + 2), 0).x);
  vec3 bet0 = vec3(texelFetch(u_se2, ivec2(SER4_DIM, b0b), 0).x, texelFetch(u_se2, ivec2(SER4_DIM, b0b + 1), 0).x, texelFetch(u_se2, ivec2(SER4_DIM, b0b + 2), 0).x);
  vec3 bet1 = vec3(texelFetch(u_se2, ivec2(SER4_DIM, b1b), 0).x, texelFetch(u_se2, ivec2(SER4_DIM, b1b + 1), 0).x, texelFetch(u_se2, ivec2(SER4_DIM, b1b + 2), 0).x);
  for (int r4 = 0; r4 < SER4_DIM; ++r4) {{
    vec4 hv = texelFetch(u_seh, ivec2(r4, b), 0);
    gam0.x += dot(texelFetch(u_se2, ivec2(r4, g0b + 0), 0), hv);
    gam0.y += dot(texelFetch(u_se2, ivec2(r4, g0b + 1), 0), hv);
    gam0.z += dot(texelFetch(u_se2, ivec2(r4, g0b + 2), 0), hv);
    gam1.x += dot(texelFetch(u_se2, ivec2(r4, g1b + 0), 0), hv);
    gam1.y += dot(texelFetch(u_se2, ivec2(r4, g1b + 1), 0), hv);
    gam1.z += dot(texelFetch(u_se2, ivec2(r4, g1b + 2), 0), hv);
    bet0.x += dot(texelFetch(u_se2, ivec2(r4, b0b + 0), 0), hv);
    bet0.y += dot(texelFetch(u_se2, ivec2(r4, b0b + 1), 0), hv);
    bet0.z += dot(texelFetch(u_se2, ivec2(r4, b0b + 2), 0), hv);
    bet1.x += dot(texelFetch(u_se2, ivec2(r4, b1b + 0), 0), hv);
    bet1.y += dot(texelFetch(u_se2, ivec2(r4, b1b + 1), 0), hv);
    bet1.z += dot(texelFetch(u_se2, ivec2(r4, b1b + 2), 0), hv);
  }}
  vec3 sc0 = vec3(2.0 * my_sig(gam0.x), 2.0 * my_sig(gam0.y), 2.0 * my_sig(gam0.z));
  vec3 sc1 = vec3(2.0 * my_sig(gam1.x), 2.0 * my_sig(gam1.y), 2.0 * my_sig(gam1.z));
  vec3 yv0 = texelFetch(u_y0, fc, 0).xyz * sc0 + bet0;
  vec3 yv1 = texelFetch(u_y1, fc, 0).xyz * sc1 + bet1;
  vec3 xv0 = texelFetch(u_x0, fc, 0).xyz;
  vec3 xv1 = texelFetch(u_x1, fc, 0).xyz;
  vec3 flq0 = texelFetch(u_sched, ivec2(h0, u_k), 0).xyz;
  vec3 flq1 = texelFetch(u_sched, ivec2(h1, u_k), 0).xyz;
  vec3 xn0 = poincare_upd(xv0, flq0 * yv0, CH[h0]);
  vec3 xn1 = poincare_upd(xv1, flq1 * yv1, CH[h1]);
  float smk = SM[u_k];
  vec3 gm0 = texelFetch(u_sched, ivec2(h0, 2 * K_DIM + 1), 0).xyz;
  vec3 gm1 = texelFetch(u_sched, ivec2(h1, 2 * K_DIM + 1), 0).xyz;
  out_x0 = vec4(xn0, 0.0);
  out_x1 = vec4(xn1, 0.0);
  out_u0 = vec4(xn0 * (smk * gm0), 0.0);
  out_u1 = vec4(xn1 * (smk * gm1), 0.0);
}}`, [['u_x0', 0], ['u_x1', 1], ['u_y0', 2], ['u_y1', 3], ['u_seh', 4], ['u_se2', 12], ['u_sched', 15]], ['u_k']);

    // 10. 100% Branch-Free Transposed 4-MRT SwiGLU Gate*Up (W=N, H=B*dff16)
    this.pSwiGlu1 = this._makeProg(`${{HDR}}
uniform sampler2D u_u0;
uniform sampler2D u_u1;
uniform sampler2D u_wgu;
layout(location=0) out vec4 out_h0;
layout(location=1) out vec4 out_h1;
layout(location=2) out vec4 out_h2;
layout(location=3) out vec4 out_h3;
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x;
  int b = fc.y / DFF16_DIM;
  int j4 = (fc.y - b * DFF16_DIM) << 2;
  int bh2 = b * HS2_DIM;
  vec4 g0 = vec4(0.0), u0 = vec4(0.0), g1 = vec4(0.0), u1 = vec4(0.0);
  vec4 g2 = vec4(0.0), u2 = vec4(0.0), g3 = vec4(0.0), u3 = vec4(0.0);
{swiglu_body}
  out_h0 = vec4(my_silu(g0.x)*u0.x, my_silu(g0.y)*u0.y, my_silu(g0.z)*u0.z, my_silu(g0.w)*u0.w);
  out_h1 = vec4(my_silu(g1.x)*u1.x, my_silu(g1.y)*u1.y, my_silu(g1.z)*u1.z, my_silu(g1.w)*u1.w);
  out_h2 = vec4(my_silu(g2.x)*u2.x, my_silu(g2.y)*u2.y, my_silu(g2.z)*u2.z, my_silu(g2.w)*u2.w);
  out_h3 = vec4(my_silu(g3.x)*u3.x, my_silu(g3.y)*u3.y, my_silu(g3.z)*u3.z, my_silu(g3.w)*u3.w);
}}`, [['u_u0', 0], ['u_u1', 1], ['u_wgu', 13]]);

    // 11a. Dual-Spinor 4-MRT Branch-Free W_dn + PoincareUpd + Next Spatial Scale (ticks 0..K-2)
    this.pMlpUpd = this._makeProg(`${{HDR}}
uniform sampler2D u_x0;
uniform sampler2D u_x1;
uniform sampler2D u_h0;
uniform sampler2D u_h1;
uniform sampler2D u_h2;
uniform sampler2D u_h3;
uniform sampler2D u_wdn;
uniform sampler2D u_sched;
uniform int u_k;
layout(location=0) out vec4 out_x0;
layout(location=1) out vec4 out_x1;
layout(location=2) out vec4 out_u0;
layout(location=3) out vec4 out_u1;
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x;
  int b = fc.y / HS2_DIM;
  int h2 = fc.y - b * HS2_DIM;
  int ho0 = h2 << 1, ho1 = ho0 + 1;
  int bj = b * DFF16_DIM;
{wdn_body_glsl}  vec3 xv0 = texelFetch(u_x0, fc, 0).xyz;
  vec3 xv1 = texelFetch(u_x1, fc, 0).xyz;
  vec3 flq0 = texelFetch(u_sched, ivec2(ho0, K_DIM + u_k), 0).xyz;
  vec3 flq1 = texelFetch(u_sched, ivec2(ho1, K_DIM + u_k), 0).xyz;
  vec3 xn0 = poincare_upd(xv0, flq0 * mm0, CH[ho0]);
  vec3 xn1 = poincare_upd(xv1, flq1 * mm1, CH[ho1]);
  float san = SA[u_k + 1];
  vec3 ga0 = texelFetch(u_sched, ivec2(ho0, 2 * K_DIM), 0).xyz;
  vec3 ga1 = texelFetch(u_sched, ivec2(ho1, 2 * K_DIM), 0).xyz;
  out_x0 = vec4(xn0, 0.0);
  out_x1 = vec4(xn1, 0.0);
  out_u0 = vec4(xn0 * (san * ga0), 0.0);
  out_u1 = vec4(xn1 * (san * ga1), 0.0);
}}`, [['u_x0', 0], ['u_x1', 1], ['u_h0', 2], ['u_h1', 3], ['u_h2', 4], ['u_h3', 5], ['u_wdn', 14], ['u_sched', 15]], ['u_k']);

    // 11b. Specialized Final-Tick W_dn + PoincareUpd + g_fin Scale (tick K-1; 2-MRT U0,U1 only!)
    this.pMlpUpdFinal = this._makeProg(`${{HDR}}
uniform sampler2D u_x0;
uniform sampler2D u_x1;
uniform sampler2D u_h0;
uniform sampler2D u_h1;
uniform sampler2D u_h2;
uniform sampler2D u_h3;
uniform sampler2D u_wdn;
uniform sampler2D u_sched;
layout(location=0) out vec4 out_u0;
layout(location=1) out vec4 out_u1;
void main() {{
  ivec2 fc = ivec2(gl_FragCoord.xy);
  int sq = fc.x;
  int b = fc.y / HS2_DIM;
  int h2 = fc.y - b * HS2_DIM;
  int ho0 = h2 << 1, ho1 = ho0 + 1;
  int bj = b * DFF16_DIM;
{wdn_body_glsl}  vec3 xv0 = texelFetch(u_x0, fc, 0).xyz;
  vec3 xv1 = texelFetch(u_x1, fc, 0).xyz;
  vec3 flq0 = texelFetch(u_sched, ivec2(ho0, 2 * K_DIM - 1), 0).xyz;
  vec3 flq1 = texelFetch(u_sched, ivec2(ho1, 2 * K_DIM - 1), 0).xyz;
  vec3 xn0 = poincare_upd(xv0, flq0 * mm0, CH[ho0]);
  vec3 xn1 = poincare_upd(xv1, flq1 * mm1, CH[ho1]);
  vec3 gf0 = texelFetch(u_sched, ivec2(ho0, 2 * K_DIM + 2), 0).xyz;
  vec3 gf1 = texelFetch(u_sched, ivec2(ho1, 2 * K_DIM + 2), 0).xyz;
  out_u0 = vec4(xn0 * gf0, 0.0);
  out_u1 = vec4(xn1 * gf1, 0.0);
}}`, [['u_x0', 0], ['u_x1', 1], ['u_h0', 2], ['u_h1', 3], ['u_h2', 4], ['u_h3', 5], ['u_wdn', 14], ['u_sched', 15]]);

{val_aux_init_js}

{out_init_js}
  }}

  _uploadStaticTextures() {{
    const s = this.sp;
    const mem = this.wasm.memory.buffer;
    const f32 = (id, len) => new Float32Array(mem, this.wasm.wasm_get_ptr(id), len);
    const wWin = s.C_in4 + 1;
    const hRel = s.use_loxo_rel ? s.N : (s.H * s.N);
    const wSe1 = 2 * s.Hs + 1;
    const wSe2 = s.ser4 + 1;
    const hSch = 3 * s.K + 6;
    const wVw  = 2 * s.Hs + s.C_in4 + 1;

    this.tWin   = this._makeTexF32(wWin,       s.D,        f32(0,  wWin * s.D * 4));
    this.tDw5   = this._makeTexF32(25,         s.Hs,       f32(1,  25 * s.Hs * 4));
    this.tWpw   = this._makeTexF32(s.Hs * 3,   s.Hs,       f32(2,  s.Hs * 3 * s.Hs * 4));
    this.tWqkv  = this._makeTexF32(s.D,        3 * s.Da4,  f32(3,  s.D * 3 * s.Da4 * 4));
    this.tWo    = this._makeTexF32(s.Da4 * 3,  s.Hs,       f32(4,  s.Da4 * 3 * s.Hs * 4));
    {f'''const isHex = (s.sym_mode === 1);
    const lutW = {loxo_w}, lutH1 = {loxo_h1};
    const loxoPre = new Float32Array(s.H * lutH1 * lutW * 4);
    const etaA = {loxo_eta_js}, delA = {loxo_del_js};
    const invSdh = 1.0 / Math.sqrt(s.d_h);
    for (let h = 0; h < s.H; ++h) {{
      const eta = etaA[h], del = delA[h];
      for (let drIdx = 0; drIdx < lutH1; ++drIdx) {{
        const dr = isHex ? (drIdx - (s.R - 1)) : drIdx;
        for (let dcIdx = 0; dcIdx < lutW; ++dcIdx) {{
          const dc = isHex ? (dcIdx - (s.C - 1)) : dcIdx;
          const o = ((h * lutH1 + drIdx) * lutW + dcIdx) * 4;
          if (dr === 0 && dc === 0) {{
            loxoPre[o] = 0.0; loxoPre[o + 1] = invSdh; loxoPre[o + 2] = 0.0; loxoPre[o + 3] = 1.0;
          }} else {{
            const d = isHex ? Math.sqrt(dr * dr + dc * dc + dr * dc) : Math.sqrt(dr * dr + dc * dc);
            const phi = Math.min(eta * d, 8.0), e1 = Math.exp(-phi), e2 = e1 * e1, inv = 1.0 / (1.0 + e2);
            loxoPre[o]     = (1.0 - e2) * inv;
            loxoPre[o + 1] = (2.0 * e1) * inv * invSdh;
            loxoPre[o + 2] = -del * d;
            loxoPre[o + 3] = 0.5 * (1.0 + e2);
          }}
        }}
      }}
    }}
    this.tRel   = this._makeTexF32(lutW, s.H * lutH1, loxoPre);''' if use_loxo else 'this.tRel   = this._makeTexF32(s.N4, hRel, f32(5, s.N4 * hRel * 4));'}
    this.tSe1   = this._makeTexF32(wSe1,       s.se_r,     f32(7,  wSe1 * s.se_r * 4));
    this.tSe2   = this._makeTexF32(wSe2,       2 * s.D,    f32(8,  wSe2 * 2 * s.D * 4));
    this.tWgu   = this._makeTexF32(s.D,        2 * {dff4_pad}, f32(9,  s.D * 2 * {dff4_pad} * 4));
    this.tWdn   = this._makeTexF32(s.dff4 * 3, s.Hs,       f32(10, s.dff4 * 3 * s.Hs * 4));
    this.tSched = this._makeTexF32(s.Hs,       hSch,       f32(11, s.Hs * hSch * 4));
    this.tPolW  = this._makeTexF32(s.Hs,       48,         f32(12, s.Hs * 48 * 4));
    this.tValW  = this._makeTexF32(wVw,        32,         f32(13, wVw * 32 * 4));
{upload_vwdl2_js}
  }}

  _pinStaticUnits() {{
    this._bind(6,  this.tDw5);
    this._bind(7,  this.tWpw);
    this._bind(8,  this.tWqkv);
    this._bind(9,  this.tRel);
    this._bind(10, this.tWo);
    this._bind(11, this.tSe1);
    this._bind(12, this.tSe2);
    this._bind(13, this.tWgu);
    this._bind(14, this.tWdn);
    this._bind(15, this.tSched);
  }}

  _allocDynamicBuffers() {{
    const gl = this.gl;
    const B = this.maxB;
    this.tPlanes   = this._makeTexF32({N},     B * {Cin4},  null);
    this.tGap      = this._makeTexF32({Cin4},  B,           null);
    this.tXA0      = this._makeTexF32({N},     B * {Hs2},   null);
    this.tXA1      = this._makeTexF32({N},     B * {Hs2},   null);
    this.tXB0      = this._makeTexF32({N},     B * {Hs2},   null);
    this.tXB1      = this._makeTexF32({N},     B * {Hs2},   null);
    this.tU0       = this._makeTexF32({N},     B * {Hs2},   null);
    this.tU1       = this._makeTexF32({N},     B * {Hs2},   null);
    this.tDw0      = this._makeTexF32({N},     B * {Hs2},   null);
    this.tDw1      = this._makeTexF32({N},     B * {Hs2},   null);
    this.tQ        = this._makeTexF32({N},     B * {Da4},   null);
    this.tK        = this._makeTexF32({N},     B * {Da4},   null);
    this.tV        = this._makeTexF32({N},     B * {Da4},   null);
    this.tAttnA0   = this._makeTexF32({N2},    B * {H},     null);
    this.tAttnA1   = this._makeTexF32({N2},    B * {H},     null);
    this.tAttnB0   = this._makeTexF32({N2},    B * {H},     null);
    this.tAttnB1   = this._makeTexF32({N2},    B * {H},     null);
    this.tY0       = this._makeTexF32({N},     B * {Hs2},   null);
    this.tY1       = this._makeTexF32({N},     B * {Hs2},   null);
    {"" if not need_pool_fbo else f'''this.tPoolMu0  = this._makeTexF32(1,       B * {Hs2},   null);
    this.tPoolMu1  = this._makeTexF32(1,       B * {Hs2},   null);
    this.tPoolStd0 = this._makeTexF32(1,       B * {Hs2},   null);
    this.tPoolStd1 = this._makeTexF32(1,       B * {Hs2},   null);'''}
    this.tSeH      = this._makeTexF32({ser4},  B,           null);
    this.tH0       = this._makeTexF32({N},     B * {dff16}, null);
    this.tH1       = this._makeTexF32({N},     B * {dff16}, null);
    this.tH2       = this._makeTexF32({N},     B * {dff16}, null);
    this.tH3       = this._makeTexF32({N},     B * {dff16}, null);
{val_aux_alloc_js}

    this.outW = {12 if pol_mode == 2 else (N4 + 1)};
    this.outHMult = {64 if pol_mode == 2 else 1};
    this.tOut = this._makeTexF32(this.outW, B * this.outHMult, null);

    this.fXA_U   = this._makeFbo([this.tXA0, this.tXA1, this.tU0, this.tU1]);
    this.fXB_U   = this._makeFbo([this.tXB0, this.tXB1, this.tU0, this.tU1]);
    this.fUOnly  = this._makeFbo([this.tU0, this.tU1]);
    this.fGap    = this._makeFbo([this.tGap]);
    this.fDw     = this._makeFbo([this.tDw0, this.tDw1]);
    this.fQkv    = this._makeFbo([this.tQ, this.tK, this.tV]);
    this.fAttn   = this._makeFbo([this.tAttnA0, this.tAttnA1, this.tAttnB0, this.tAttnB1]);
    this.fYsp    = this._makeFbo([this.tY0, this.tY1]);
    {"" if not need_pool_fbo else "this.fPool   = this._makeFbo([this.tPoolMu0, this.tPoolMu1, this.tPoolStd0, this.tPoolStd1]);"}
    this.fSeH    = this._makeFbo([this.tSeH]);
    this.fHact   = this._makeFbo([this.tH0, this.tH1, this.tH2, this.tH3]);
    this.fOut    = this._makeFbo([this.tOut]);

    const pboBytes = B * this.outHMult * this.outW * 16;
    this.pbos = [gl.createBuffer(), gl.createBuffer(), gl.createBuffer()];
    for (let i = 0; i < 3; ++i) {{
      gl.bindBuffer(gl.PIXEL_PACK_BUFFER, this.pbos[i]);
      gl.bufferData(gl.PIXEL_PACK_BUFFER, pboBytes, gl.STREAM_READ);
    }}
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
    this.supportsAsync = true;
  }}

  _ensureViews() {{
    const buf = this.wasm.memory.buffer;
    if (this._memBuf !== buf) {{
      this._memBuf = buf;
      this._planesView = new Float32Array(buf, this.wasm.wasm_get_ptr(101), this.maxB * {Cin4} * {N} * 4);
      this._outView    = new Float32Array(buf, this.wasm.wasm_get_ptr(102), this.maxB * this.outHMult * this.outW * 4);
    }}
  }}

  _dispatchForward(B) {{
    const gl = this.gl;
    this._ensureViews();
    gl.activeTexture(gl.TEXTURE0);
    gl.bindTexture(gl.TEXTURE_2D, this.tPlanes);
    this._bound[0] = this.tPlanes;
    gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, {N}, B * {Cin4}, gl.RGBA, gl.FLOAT, this._planesView, 0);

    // Ensure static tick-loop textures stay pinned (zero-cost if already bound!)
    this._bind(6, this.tDw5);
    this._bind(7, this.tWpw);
    this._bind(8, this.tWqkv);

    // 1. Dual-Spinor 4-MRT Stem + GAP
    this._draw(this.fXA_U, {N}, B * {Hs2}, this.pStem);
    this._bind(1, this.tWin);
    gl.drawArrays(gl.TRIANGLES, 0, 3);

    this._draw(this.fGap, {Cin4}, B, this.pGap);
    this._bind(2, null);
    this._bind(4, null);
    gl.drawArrays(gl.TRIANGLES, 0, 3);

    let x0 = this.tXA0, x1 = this.tXA1, xFbo = this.fXA_U;
    let a0 = this.tXB0, a1 = this.tXB1, aFbo = this.fXB_U;

    // 2. K Fused Weight-Tied Ticks (9 draws/tick; 0 static texture rebinds!)
    for (let k = 0; k < {K}; ++k) {{
      // DW5 + QKV share U0, U1 on units 0, 1!
      this._draw(this.fDw, {N}, B * {Hs2}, this.pDw5);
      this._bind(0, this.tU0);
      this._bind(1, this.tU1);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      this._draw(this.fQkv, {N}, B * {Da4}, this.pQkv);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      // Dual-Query Shared-KV 4-MRT Attention (L1 (dr,dc) Loxo LUT + Branchless Zero-log() Softmax)
      this._draw(this.fAttn, {N2}, B * {H}, this.pAttn);
      this._bind(0, this.tQ);
      this._bind(1, this.tK);
      this._bind(2, this.tV);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      // Fused PW + W_o SpatialMix
      this._draw(this.fYsp, {N}, B * {Hs2}, this.pSpatialMix);
      this._bind(0, this.tDw0);
      this._bind(1, this.tDw1);
      this._bind(2, this.tAttnA0);
      this._bind(3, this.tAttnA1);
      this._bind(4, this.tAttnB0);
      this._bind(5, this.tAttnB1);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      // SE1 (parallel PoolStats->SE1 on large boards N>=160; fused PoolSE1 on compact boards)
      {f'''this._draw(this.fPool, 1, B * {Hs2}, this.pPoolStats);
      this._bind(0, this.tY0);
      this._bind(1, this.tY1);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      this._draw(this.fSeH, {ser4}, B, this.pSe1);
      this._bind(0, this.tPoolMu0);
      this._bind(1, this.tPoolMu1);
      this._bind(2, this.tPoolStd0);
      this._bind(3, this.tPoolStd1);
      gl.drawArrays(gl.TRIANGLES, 0, 3);''' if split_pool_se else f'''this._draw(this.fSeH, {ser4}, B, this.pSe1);
      this._bind(0, this.tY0);
      this._bind(1, this.tY1);
      gl.drawArrays(gl.TRIANGLES, 0, 3);'''}

      // Fused SE2 + SpatialUpd + MLP Scale (4-MRT)
      this._draw(aFbo, {N}, B * {Hs2}, this.pSpatialUpd);
      this._bind(0, x0);
      this._bind(1, x1);
      this._bind(2, this.tY0);
      this._bind(3, this.tY1);
      this._bind(4, this.tSeH);
      gl.uniform1i(this.pSpatialUpd.locs.u_k, k);
      gl.drawArrays(gl.TRIANGLES, 0, 3);
      [x0, a0] = [a0, x0]; [x1, a1] = [a1, x1]; [xFbo, aFbo] = [aFbo, xFbo];

      // Branch-Free 4-MRT SwiGLU
      this._draw(this.fHact, {N}, B * {dff16}, this.pSwiGlu1);
      this._bind(0, this.tU0);
      this._bind(1, this.tU1);
      gl.drawArrays(gl.TRIANGLES, 0, 3);

      // Fused W_dn + MlpUpd + NextScale (specialized final tick!)
      if (k + 1 < {K}) {{
        this._draw(aFbo, {N}, B * {Hs2}, this.pMlpUpd);
        this._bind(0, x0);
        this._bind(1, x1);
        this._bind(2, this.tH0);
        this._bind(3, this.tH1);
        this._bind(4, this.tH2);
        this._bind(5, this.tH3);
        gl.uniform1i(this.pMlpUpd.locs.u_k, k);
        gl.drawArrays(gl.TRIANGLES, 0, 3);
        [x0, a0] = [a0, x0]; [x1, a1] = [a1, x1]; [xFbo, aFbo] = [aFbo, xFbo];
      }} else {{
        this._draw(this.fUOnly, {N}, B * {Hs2}, this.pMlpUpdFinal);
        this._bind(0, x0);
        this._bind(1, x1);
        this._bind(2, this.tH0);
        this._bind(3, this.tH1);
        this._bind(4, this.tH2);
        this._bind(5, this.tH3);
        gl.drawArrays(gl.TRIANGLES, 0, 3);
      }}
    }}

    // 3. Final Readout
    {"" if fused_val_into_out else f'''this._draw(this.fPool, 1, B * {Hs2}, this.pPoolStats);
    this._bind(0, this.tU0);
    this._bind(1, this.tU1);
    gl.drawArrays(gl.TRIANGLES, 0, 3);'''}
{epilogue_dispatch_js}
  }}

  evalBatch(B) {{
    if (!this.ready || B <= 0 || B > this.maxB) return;
    const gl = this.gl;
    this._dispatchForward(B);
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
    gl.readPixels(0, 0, this.outW, B * this.outHMult, gl.RGBA, gl.FLOAT, this._outView, 0);
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    this.wasm.wasm_unpack_gpu_readback(B);
  }}

  submitAsync(slot, B) {{
    if (!this.ready || B <= 0 || B > this.maxB) return;
    const gl = this.gl;
    slot = ((slot % 3) + 3) % 3;
    this._dispatchForward(B);
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, this.pbos[slot]);
    gl.readPixels(0, 0, this.outW, B * this.outHMult, gl.RGBA, gl.FLOAT, 0);
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
    gl.bindFramebuffer(gl.FRAMEBUFFER, null);
    gl.flush();
  }}

  finishAsync(slot, B) {{
    if (!this.ready || B <= 0 || B > this.maxB) return;
    const gl = this.gl;
    slot = ((slot % 3) + 3) % 3;
    this._ensureViews();
    const len = B * this.outHMult * this.outW * 4;
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, this.pbos[slot]);
    gl.getBufferSubData(gl.PIXEL_PACK_BUFFER, 0, this._outView, 0, len);
    gl.bindBuffer(gl.PIXEL_PACK_BUFFER, null);
    this.wasm.wasm_unpack_gpu_readback(B);
  }}
}}
"""
    return js


def compile_ctrl1_fused(
    sp: Any,
    params: np.ndarray,
    *,
    game_name: Optional[str] = None,
    max_batch: int = 256,
    fallback_webgl_js: Optional[str] = None,
) -> FusionArtifacts:
    """Run the full AOT WebGL2 + WASM Kernel Fusion Compiler on a parsed `.ctrl1` checkpoint."""
    gname = game_name or sp.game
    Hs = sp.D // 3
    zero_bilinear = _detect_zero_bilinear(sp, params)
    dual_spinor = (sp.ctrl_type == 13 and Hs % 2 == 0 and sp.head_dim == 8)
    dual_query_attn = bool(dual_spinor and sp.head_dim == 8)
    split_pool_se = bool(dual_spinor and sp.N >= 160)
    fused_val_into_out = bool(dual_spinor and (not split_pool_se) and sp.policy_mode == 0 and sp.val_head_mode == 0 and zero_bilinear)

    _, report = _build_ctrl1_ir_and_passes(
        sp,
        dual_spinor=dual_spinor,
        dual_query_attn=dual_query_attn,
        zero_bilinear=zero_bilinear,
        fused_val_into_out=fused_val_into_out,
        split_pool_se=split_pool_se,
        max_batch=max_batch,
        game_name=gname,
    )
    wasm_header = _emit_ctrl1_wasm_header(report)

    if dual_spinor:
        webgl_js = _emit_ctrl1_dual_spinor_js(
            sp,
            params,
            zero_bilinear=zero_bilinear,
            fused_val_into_out=fused_val_into_out,
            split_pool_se=split_pool_se,
            max_batch=max_batch,
            report=report,
        )
    elif fallback_webgl_js is not None:
        webgl_js = fallback_webgl_js.replace("this.maxB = 64;", f"this.maxB = {max_batch};")
    else:
        raise ValueError(f"Unsupported non-dual-spinor ctrl_type={sp.ctrl_type}, Hs={Hs}, d_h={sp.head_dim} without fallback")

    return FusionArtifacts(webgl_js=webgl_js, wasm_header=wasm_header, report=report)
