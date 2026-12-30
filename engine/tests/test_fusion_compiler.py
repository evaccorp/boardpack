"""Unit tests for the BoardPack WebGL2 + WASM Kernel Fusion Compiler (run via Bazel)."""
from __future__ import annotations

import sys
import unittest
from pathlib import Path

import numpy as np

REPO_ROOT = Path(__file__).resolve().parents[2]
if str(REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(REPO_ROOT))

from engine.compiler.ctrl1_fusion import _detect_zero_bilinear, _int8_vec_round_scalar, compile_ctrl1_fused
from engine.compiler.marsv4_fusion import compile_marsv4_fused
from engine.compiler.cli import cmd_audit
from engine.sdk.bundler import audit_pii, build_standalone_html, minify_css, safe_strip_js
from engine.sdk.formats import CtrlSpec, MarsSpec, pack_ctrl1_native_int8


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
    has_own_head: bool = False,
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
        flags=(8 << 8) | (8 if use_loxo_rel else 0) | (16 if has_own_head else 0),
        total_params=0,
        stem_3x3=False,
        prequantized=False,
        use_loxo_rel=use_loxo_rel,
        has_own_head=has_own_head,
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
        self.assertEqual(rep.compiler_version, "BoardPack-Fusion-3.1")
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
        self.assertEqual(rep.compiler_version, "BoardPack-Fusion-3.1")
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
        self.assertNotIn("log(denA)", art.webgl_js)
        # Even for d_ff=104 (not divisible by 16), transposed zero-padded SwiGLU is 100% branch-free!
        self.assertNotIn("if (ja < DFF_DIM)", art.webgl_js)
        self.assertIn("#define BP_FUSED_USE_LOXO 1", art.wasm_header)
        self.assertEqual(audit_pii(art.webgl_js + "\n" + art.wasm_header), [])

    def test_ctrl1_go13_and_go19_dual_query_l1_loxo_and_split_pool(self):
        for name, sz, mb in (("go13", 13, 256), ("go19", 19, 128)):
            sp, params = _make_dummy_ctrl1(
                R=sz, C=sz, C_in=4, D=48, H=4, d_ff=104, K=8, se_r=16,
                policy_mode=1, pol_rank=8, val_head_mode=1, use_loxo_rel=True,
            )
            art = compile_ctrl1_fused(sp, params, game_name=name, max_batch=mb)
            rep = art.report
            self.assertEqual(rep.compiler_version, "BoardPack-Fusion-3.1")
            self.assertLess(rep.fused_draw_calls, rep.baseline_draw_calls)
            self.assertIn(f"const lutW = {sz}, lutH1 = {sz};", art.webgl_js)
            self.assertIn("this._draw(this.fPool, 1, B * 8, this.pPoolStats);", art.webgl_js)
            self.assertNotIn("log(den", art.webgl_js)
            self.assertEqual(audit_pii(art.webgl_js + "\n" + art.wasm_header), [])

    def test_ctrl1_go13_128k_and_go19_256k_16planes_wdl3b_ownhead(self):
        configs = (
            ("go13", 13, 96, 8, 256, 24, 128),
            ("go19", 19, 144, 12, 316, 32, 96),
        )
        for name, sz, D, H, d_ff, se_r, mb in configs:
            sp, params = _make_dummy_ctrl1(
                R=sz, C=sz, C_in=16, D=D, H=H, d_ff=d_ff, K=8, se_r=se_r,
                policy_mode=1, pol_rank=8, val_head_mode=2, val_hid=16,
                use_loxo_rel=True, has_own_head=True,
            )
            wire, deq = pack_ctrl1_native_int8(sp, params)
            self.assertGreater(len(wire), 80)
            self.assertEqual(deq.shape, params.shape)
            art = compile_ctrl1_fused(sp, params, game_name=name, max_batch=mb)
            self.assertIn("#define BP_FUSED_CIN 16", art.wasm_header)
            self.assertIn("#define BP_FUSED_HAS_OWN 1", art.wasm_header)
            self.assertIn("#define BP_FUSED_VAL_MODE 2", art.wasm_header)
            self.assertIn("uniform sampler2D u_vwdl2;", art.webgl_js)
            self.assertIn(f"const lutW = {sz}, lutH1 = {sz};", art.webgl_js)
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

    def test_persite_wdl3b_binds_vwdl2_and_bilinear_val0_omits_vwdl2(self):
        # Regression: policy_mode != 2 with val_head_mode == 2 MUST declare & bind u_vwdl2
        sp1, p1 = _make_dummy_ctrl1(
            R=6, C=7, C_in=3, D=36, H=4, d_ff=72, K=4, se_r=12,
            policy_mode=0, pol_rank=4, val_head_mode=2, val_hid=8,
        )
        art1 = compile_ctrl1_fused(sp1, p1, game_name="test_wdl3b", max_batch=64)
        self.assertIn("uniform sampler2D u_vwdl2;", art1.webgl_js)
        self.assertIn("['u_vwdl2', 7]", art1.webgl_js)
        self.assertIn("this._bind(7, this.tVwdl2);", art1.webgl_js)
        # Regression: policy_mode == 2 with val_head_mode == 0 MUST NOT bind undefined tVwdl2
        sp2, p2 = _make_dummy_ctrl1(
            R=8, C=8, C_in=18, D=48, H=4, d_ff=96, K=4, se_r=12,
            policy_mode=2, pol_rank=8, val_head_mode=0, n_promo=4, promo_mode=1,
        )
        art2 = compile_ctrl1_fused(sp2, p2, game_name="test_bilin_v0", max_batch=64)
        self.assertNotIn("uniform sampler2D u_vwdl2;", art2.webgl_js)
        self.assertNotIn("this._bind(6, this.tVwdl2);", art2.webgl_js)

    def test_zero_pol_rank_and_subnormal_int8_scalar_round(self):
        sp, params = _make_dummy_ctrl1(
            R=5, C=5, C_in=4, D=36, H=4, d_ff=72, K=4, se_r=12,
            policy_mode=0, pol_rank=0, val_head_mode=0,
        )
        self.assertTrue(_detect_zero_bilinear(sp, params))
        # Tiny bias in (1e-12, 3.78e-6) must NOT ZeroDivisionError and must match pack_ctrl1_native_int8
        params[sp.offsets["bpol"]] = np.float32(1.5e-6)
        _, deq = pack_ctrl1_native_int8(sp, params)
        self.assertEqual(_int8_vec_round_scalar(1.5e-6), float(deq[sp.offsets["bpol"]]))
        art = compile_ctrl1_fused(sp, params, game_name="test_pr0", max_batch=64)
        self.assertTrue(art.report.fused_val_into_out)
        self.assertNotIn("texelFetch(u_aux, ivec2(1, b), 0)", art.webgl_js)

    def test_marsv4_clamps_silu_and_checks_max_tex_3072(self):
        sp = MarsSpec()
        params = np.zeros(sp.nparams, dtype=np.float32)
        art = compile_marsv4_fused(sp, params, max_batch=256)
        self.assertIn("if (maxTex < 3072) return;", art.webgl_js)
        self.assertNotIn("exp(-a)", art.webgl_js)
        self.assertNotIn("exp(-zr)", art.webgl_js)
        self.assertNotIn("exp(-z)", art.webgl_js)
        self.assertIn("exp(-clamp(", art.webgl_js)

    def test_bundler_minifiers_preserve_css_and_js_edge_cases(self):
        css = ".parent :hover { width: calc(100% + 8px); content: 'a + b /* c */'; }"
        mc = minify_css(css)
        self.assertIn(".parent :hover{", mc)
        self.assertIn("calc(100% + 8px)", mc)
        self.assertIn("'a + b /* c */'", mc)

        js = (
            'const re = /["\']/g; const s = "ok";\n'
            'const x = `${a ? `b\'c` : "d"}`; // trailing\n'
            'return/*c*/1;\n'
            'const glsl = `#version 300 es\n  vec2 p = vec2(1.0);\n`;\n'
        )
        sj = safe_strip_js(js)
        self.assertIn('const re = /["\']/g; const s = "ok";', sj)
        self.assertIn('const x = `${a ? `b\'c` : "d"}`;', sj)
        self.assertNotIn("// trailing", sj)
        self.assertIn("return 1;", sj)
        self.assertIn("#version 300 es\n  vec2 p = vec2(1.0);\n", sj)

    def test_multi_engine_bundle_and_audit(self):
        import argparse
        import tempfile

        min_wasm = b"\x00asm\x01\x00\x00\x00"
        tainted_wasm = b"\x00asm\x01\x00\x00\x00\x00\x04name"
        cfg = {
            "game": "hex11",
            "fusion": {"baselineDrawCalls": 100, "fusedDrawCalls": 50},
            "howToPlay": {"pages": [{"title": "Rules"}]},
            "engines": [
                {"id": "hexode", "fusion": {"baselineDrawCalls": 100, "fusedDrawCalls": 50}},
                {"id": "poincare", "fusion": {"baselineDrawCalls": 175, "fusedDrawCalls": 69}},
            ],
        }
        # Extra WASM with custom section must be rejected at pack time
        with self.assertRaises(ValueError):
            build_standalone_html(
                title="Test Multi",
                css_src="body{color:#fff}",
                body_html="<div>hi</div>",
                js_src="console.log(1);",
                wasm_bytes=min_wasm,
                weights_bytes=b"w0",
                config=cfg,
                extra_blobs=[(tainted_wasm, b"w1")],
            )

        html_out, stats = build_standalone_html(
            title="Test Multi",
            css_src="body{color:#fff}",
            body_html="<div>hi</div>",
            js_src="console.log(1);",
            wasm_bytes=min_wasm,
            weights_bytes=b"weights0",
            config=cfg,
            extra_blobs=[(min_wasm, b"weights1")],
        )
        self.assertEqual(stats["wasm_bytes"], len(min_wasm) * 2)
        self.assertEqual(stats["weights_bytes"], len(b"weights0") + len(b"weights1"))
        self.assertIn("extraBlobs:eb", html_out)
        with tempfile.TemporaryDirectory() as td:
            hp = Path(td) / "multi.html"
            hp.write_text(html_out, encoding="utf-8")
            self.assertEqual(cmd_audit(argparse.Namespace(html=str(hp))), 0)


if __name__ == "__main__":
    unittest.main()
