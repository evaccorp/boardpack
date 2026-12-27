"""Unit tests for the BoardPack WebGL2 + WASM Kernel Fusion Compiler (run via Bazel)."""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

import numpy as np

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from engine.compiler.ctrl1_fusion import compile_ctrl1_fused
from engine.compiler.marsv4_fusion import compile_marsv4_fused
from engine.sdk.bundler import audit_pii
from engine.sdk.formats import CtrlSpec, MarsSpec


def _make_dummy_ctrl1(
    *,
    R: int,
    C: int,
    C_in: int,
    D: int,
    H: int,
    d_ff: int,
    K: int,
    se_r: int,
    policy_mode: int,
    pol_rank: int,
    val_head_mode: int,
    val_hid: int = 0,
    n_promo: int = 0,
    promo_mode: int = 0,
    use_loxo_rel: bool = False,
    zero_bilinear: bool = False,
):
    sym_mode = 0 if R == C else 2
    rel_bins = (R * (R + 1) // 2) if sym_mode == 0 else ((2 * R - 1) * C)
    sp = CtrlSpec(
        game_id=99,
        game="test_game",
        R=R,
        C=C,
        N=R * C,
        Rm=R,
        Cm=C,
        C_in=C_in,
        sym_mode=sym_mode,
        macro_sym_mode=sym_mode,
        rel_bins=rel_bins,
        macro_rel_bins=rel_bins,
        policy_mode=policy_mode,
        pol_rank=pol_rank,
        n_actions=R * C + (1 if policy_mode == 1 else 0),
        n_promo=n_promo,
        margin_scale=1.0,
        ctrl_type=13,
        D=D,
        H=H,
        d_h_attn=8,
        d_ff=d_ff,
        L=1,
        K=K,
        se_r=se_r,
        val_head_mode=val_head_mode,
        val_hid=val_hid,
        promo_mode=promo_mode,
        flags=(8 << 8) | (8 if use_loxo_rel else 0),
        total_params=0,
        stem_3x3=False,
        prequantized=False,
        use_loxo_rel=use_loxo_rel,
    )
    sp.build_layout_and_spans()
    rng = np.random.default_rng(42)
    params = rng.normal(0.0, 0.1, size=sp.total_params).astype(np.float32)
    if zero_bilinear and policy_mode != 2:
        params[sp.offsets["upol"] : sp.offsets["upol"] + pol_rank * D] = 0.0
        params[sp.offsets["vpol"] : sp.offsets["vpol"] + pol_rank * D] = 0.0
        params[sp.offsets["vgap"] : sp.offsets["vgap"] + pol_rank * C_in] = 0.0
    return sp, params


class FusionCompilerTests(unittest.TestCase):
    def test_ctrl1_poincare_5x5_zero_bilinear_fuses_val_into_out(self):
        sp, params = _make_dummy_ctrl1(
            R=5, C=5, C_in=14, D=36, H=4, d_ff=72, K=8, se_r=12,
            policy_mode=0, pol_rank=6, val_head_mode=0, zero_bilinear=True,
        )
        art = compile_ctrl1_fused(sp, params, game_name="santorini", max_batch=256)
        rep = art.report
        self.assertEqual(rep.compiler_version, "BoardPack-Fusion-3.0")
        self.assertTrue(rep.dual_spinor)
        self.assertTrue(rep.dual_query_attn)
        self.assertTrue(rep.zero_bilinear_dce)
        self.assertTrue(rep.fused_val_into_out)
        self.assertLess(rep.fused_draw_calls, rep.baseline_draw_calls)
        self.assertEqual(rep.fused_draw_calls, 67)  # 2 prologue + 8*8 ticks + 1 fused epilogue!
        self.assertLess(rep.fused_frags_per_batch, rep.unfused_frags_per_batch * 0.5)
        self.assertIn("this.pValAux = null;", art.webgl_js)
        self.assertIn("this.waveSlots = 3;", art.webgl_js)
        self.assertIn("#define DFF4_PAD 20", art.webgl_js)
        self.assertNotIn("if (ja < DFF_DIM)", art.webgl_js)
        self.assertIn("#define BP_FUSED_ZERO_BILINEAR 1", art.wasm_header)
        self.assertIn("#define BP_FUSED_TRANSPOSED_W 1", art.wasm_header)
        self.assertIn("#define BP_FUSED_MAX_B 256", art.wasm_header)
        self.assertEqual(audit_pii(art.webgl_js + "\n" + art.wasm_header), [])

    def test_ctrl1_chess_bilinear_130k_dual_spinor_and_dot_row4(self):
        sp, params = _make_dummy_ctrl1(
            R=8, C=8, C_in=18, D=96, H=8, d_ff=240, K=8, se_r=24,
            policy_mode=2, pol_rank=16, val_head_mode=2, val_hid=16,
            n_promo=4, promo_mode=1,
        )
        art = compile_ctrl1_fused(sp, params, game_name="chess", max_batch=256)
        rep = art.report
        self.assertEqual(rep.compiler_version, "BoardPack-Fusion-3.0")
        self.assertTrue(rep.dual_spinor)
        self.assertTrue(rep.dual_query_attn)
        self.assertFalse(rep.fused_val_into_out)
        self.assertEqual(rep.fused_draw_calls, 69)  # 2 prologue + 8*8 ticks + 3 epilogue!
        self.assertIn("vec4 dot_row4(", art.webgl_js)
        self.assertIn("this.waveSlots = 3;", art.webgl_js)
        # Transposed zero-padded SwiGLU -> zero tail bounds check inside SwiGLU!
        self.assertNotIn("if (ja < DFF_DIM)", art.webgl_js)
        self.assertIn("#define BP_FUSED_TRANSPOSED_W 1", art.wasm_header)
        self.assertEqual(audit_pii(art.webgl_js + "\n" + art.wasm_header), [])

    def test_ctrl1_go9_loxo_folds_eta_del_constants(self):
        sp, params = _make_dummy_ctrl1(
            R=9, C=9, C_in=4, D=48, H=4, d_ff=104, K=8, se_r=16,
            policy_mode=1, pol_rank=8, val_head_mode=1, use_loxo_rel=True,
        )
        art = compile_ctrl1_fused(sp, params, game_name="go9", max_batch=256)
        self.assertIn("const loxoPre = new Float32Array", art.webgl_js)
        self.assertNotIn("uniform sampler2D u_loxo", art.webgl_js)
        # Even for d_ff=104 (not divisible by 16), transposed zero-padded SwiGLU is 100% branch-free!
        self.assertNotIn("if (ja < DFF_DIM)", art.webgl_js)
        self.assertIn("#define BP_FUSED_USE_LOXO 1", art.wasm_header)
        self.assertEqual(audit_pii(art.webgl_js + "\n" + art.wasm_header), [])

    def test_marsv4_othello_quad_query_and_3wave_pbo(self):
        sp = MarsSpec()
        params = np.zeros(sp.nparams, dtype=np.float32)
        art = compile_marsv4_fused(sp, params, max_batch=256)
        rep = art.report
        self.assertEqual(rep.compiler_version, "BoardPack-Fusion-3.0")
        self.assertTrue(rep.dual_query_attn)
        self.assertLess(rep.fused_frags_per_batch, rep.unfused_frags_per_batch)
        for idx in range(4):
            self.assertIn(f"out_Smid{idx}", art.webgl_js)
        self.assertIn("this.waveSlots = 3;", art.webgl_js)
        self.assertIn("#define MAX_BATCH 256", art.wasm_header)
        self.assertEqual(audit_pii(art.webgl_js + "\n" + art.wasm_header), [])


if __name__ == "__main__":
    unittest.main()
