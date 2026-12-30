"""Hermetic Bazel CLI for the BoardPack Engine & WebGL2+WASM Kernel Fusion Compiler.

Subcommands (invoked by Bazel actions in //bzl:boardpack.bzl):
  extract       Extract a checkpoint file from a zip archive into a Bazel output
  fuse          Run the WebGL2+WASM Kernel Fusion Compiler -> fused JS, bp_fused_config.h, report JSON
  compile-wasm  Compile a game C engine + engine runtime headers + bp_fused_config.h -> zero-import WASM
  pack          Bundle WASM + fused JS + board JS/CSS + tutorial + shell + weights -> standalone zero-PII HTML
  audit         Verify standalone HTML (zero PII, zero external URLs, valid deflate-raw, zero WASM imports)
  gallery       Build the standalone zero-PII multi-game gallery index.html from built game HTMLs + reports
  rules-test    Compile & run a game's native C rules_test.c via Zig
"""
from __future__ import annotations

import argparse
import base64
import html as html_mod
import json
import re
import struct
import subprocess
import sys
import tempfile
import zipfile
import zlib
from pathlib import Path
from typing import Any, Dict, List

# Ensure repository root is importable when invoked directly under Bazel sandbox
_THIS = Path(__file__).resolve()
_REPO_ROOT = _THIS.parents[2]
if str(_REPO_ROOT) not in sys.path:
    sys.path.insert(0, str(_REPO_ROOT))

from engine.compiler.ctrl1_fusion import compile_ctrl1_fused
from engine.compiler.hexode_fusion import compile_hexode_fused
from engine.compiler.hexode_spec import PDEC1_MAGIC, parse_pdec4
from engine.compiler.marsv4_fusion import compile_marsv4_fused
from engine.compiler.wasm_codegen import audit_wasm_sections, compile_native_test_exe, compile_wasm_aot, find_zig_cc
from engine.sdk.bundler import audit_net_companion, audit_pii, build_standalone_html, minify_html
from engine.sdk.calibration import get_game_calibration
from engine.sdk.formats import (
    ARCH_NAMES,
    CTRL1_MAGIC,
    MARS_MAGIC,
    SUPPORTED_CTRL_ARCHS,
    pack_ctrl1_native_int8,
    pack_fp32_rotl1,
    parse_ctrl1,
    parse_mars,
)
from engine.sdk.plugin import default_calibration

ENGINE_DIR = _THIS.parents[1]
WEB_DIR = ENGINE_DIR / "web"
RUNTIME_DIR = ENGINE_DIR / "runtime"

BUILTIN_CALIBRATIONS = {"othello", "chess", "go9", "go13", "go19", "hex9", "hex11", "hexode"}


def _pretty_arch(arch_code: str, use_loxo: bool = False) -> str:
    base = {
        "marsv4_h4": "S² Spinor LLG + Kadanoff V-Cycle",
        "poincare_h3": "3D Poincaré Ball B³ Spinor",
        "mobius_s2": "Hyperbolic SO⁺(3,1) Möbius S²",
        "hybrid_conv_vit": "Hybrid Conv-ViT",
    }.get(arch_code, arch_code)
    return base + (" + 2D Loxo-Rel" if use_loxo else "")


def _default_model_name(arch_code: str) -> str:
    return {
        "marsv4_h4": "MarsV4",
        "poincare_h3": "Poincaré H3",
        "mobius_s2": "Möbius S²",
        "hybrid_conv_vit": "HybridViT",
    }.get(arch_code, "SpinorEngine")


def _build_about_paragraphs(
    game: str,
    fmt: str,
    meta: Dict[str, Any],
    model_display: str,
    fusion_report: Dict[str, Any],
) -> List[str]:
    arch_str = meta["pretty_arch"]
    nparams = f"{meta['nparams']:,}"
    f_note = (
        f"<strong>Kernel Fusion Compiler ({fusion_report['compilerVersion']}):</strong> "
        f"AOT-compiled specialized GLSL ES 3.00 + WASM SIMD128 kernels "
        f"(<code>{fusion_report['unfusedDrawCalls']}→{fusion_report['fusedDrawCalls']}</code> draws/batch, "
        f"<code>-{fusion_report['drawReductionVsUnfusedPct']}%</code>, "
        f"<code>{fusion_report['pinnedStaticUnits']}</code> pinned static texture units, "
        f"<code>B={fusion_report['maxBatch']}</code> 3-wave Async PBO)."
    )
    if fmt == "mars":
        return [
            f"<strong>{model_display}</strong> is a <strong>{nparams}-parameter</strong> {arch_str} neural engine with exact SWAR Hopf PDE board features.",
            f_note,
            "<strong>Calibration:</strong> Anchored to 16-thread Egaroucid 7.8.2 (<code>Edax 4.6 L10 = 2000 Elo</code>; up to 53.1% over 256 games vs L20) with exact α-β endgame solver.",
        ]
    if fmt == "hexode":
        kib = meta.get("int8_bytes", 127390) / 1024.0
        return [
            f"<strong>{model_display}</strong> (<code>S7_rl_r3_lr4e-4</code>) is a <strong>{nparams}-parameter</strong> ({kib:.2f} KiB QLoRA NF4 + INT8 + FP16) conservative Chiral S²-LLG PDE + Dual-Stage Coupled <code>ExactXAXB</code> Variational Catcher with on-GPU 1,024-slot warm-state inheritance.",
            f_note,
            "<strong>Solvers &amp; Calibration:</strong> Bundles authentic 184-template <code>Bit128</code> MoHex H-Search, inferior-cell pruning, and <code>MoveCache df-pn</code> right in zero-import WASM. Calibrated on <code>Hex11-MoHex-RAVE</code> (<code>3,647.7 ± 420.6</code> Elo GPU / <code>3,166.7 ± 134.1</code> CPU 1T; <code>254/256</code> vs Wolve &amp; MoHex 2.0; <code>9/64</code> vs 2,070×-larger <code>258 MB KataHex-b28 16T</code>).",
        ]

    kib = meta.get("int8_bytes", meta["nparams"]) / 1024.0
    geom = f"D={meta['D']}, H={meta['H']}, K={meta['K']}, d_ff={meta['d_ff']}"
    p1 = (
        f"<strong>{model_display}</strong> is a <strong>{nparams}-parameter</strong> ({kib:.1f} KiB native INT8+FP16) "
        f"{arch_str} network (<code>{geom}</code>) running in exact quantized hardware parity."
    )
    bench_notes = {
        "chess": "<strong>Calibration:</strong> Anchored to Stockfish 19 CCRL Blitz skill levels &amp; UCI_LimitStrength 2400–2800 (130 KiB Poincaré H3 reached <code>2,900.7 UCI</code> / <code>2,844.4 Joint</code> and went unbeaten <code>8W-8D-0L</code> vs Stockfish 19 UCI 2800).",
        "go9": "<strong>Calibration:</strong> Anchored to CGOS 9×9 (GNU Go 3.8 L0=1542, L10=1800) and KataGo b18 (32 KiB Poincaré H3 + Loxo2D reached <code>2,326.6 CGOS</code> at 93W-3L and scored <code>2W-14L</code> vs 98 MB KataGo b18). Supports live-switchable <strong>Chinese (7.5)</strong> &amp; <strong>Japanese (6.5)</strong> scoring + Monte-Carlo territory estimator.",
        "go13": "<strong>Training &amp; Scoring:</strong> 128 KiB Poincaré H3 + 2D Loxo-Rel (16-plane tactical/liberty/Komi/ruleset inputs + per-intersection Neural Ownership head) trained on KataGo <code>b18c384nbt</code> 13×13 Chinese &amp; Japanese self-play (D4-deduplicated). Includes live Neural Ownership territory estimation, Atari warnings, and interactive dead-stone scoring.",
        "go19": "<strong>Training &amp; Scoring:</strong> Full-size 19×19 Goban running a 256 KiB Poincaré H3 + 2D Loxo-Rel (16-plane + Neural Ownership head) checkpoint trained on KataGo <code>b18c384nbt</code> 19×19 data, accelerated with <code>BoardPack-Fusion-3.1</code> L1 <code>(dr,dc)</code> LUT + Branchless Zero-<code>log()</code> Flash-Softmax + Parallel <code>PoolStats→SE1</code>.",
        "hex9": "<strong>Calibration:</strong> Anchored to Hex9-MoHex-Anchor (MoHex 1.0 = 2000) and KataHex b28 (32 KiB Poincaré H3 reached <code>2,415.8 pure-NN</code> at 95W-1L and scored <code>3W-13L</code> vs 258 MB KataHex b28).",
        "hex11": "<strong>Calibration:</strong> Anchored to Hex11-RAVE official 11×11 ladder and KataHex b28 (32 KiB Poincaré H3 + Loxo2D reached <code>1,919.3 1Ks</code>, <code>2,048.7 +VC</code>, and scored <code>3W-13L +VC</code> / <code>1W-15L pure-NN</code> vs 258 MB KataHex b28).",
    }
    p3 = bench_notes.get(
        game,
        "<strong>BoardPack Instance:</strong> Built with the BoardPack Engine + WebGL2/WASM Kernel Fusion Compiler via Bazel — swap in any trained <code>.ctrl1</code> checkpoint or custom game instance folder.",
    )
    return [p1, f_note, p3]


def cmd_extract(args: argparse.Namespace) -> int:
    out = Path(args.output)
    out.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(args.archive, "r") as zf:
        data = zf.read(args.inner)
    out.write_bytes(data)
    return 0


def cmd_fuse(args: argparse.Namespace) -> int:
    raw = Path(args.checkpoint).read_bytes()
    max_b = int(args.max_batch)
    if raw[:4] == MARS_MAGIC:
        sp, params = parse_mars(raw)
        artifacts = compile_marsv4_fused(sp, params, max_batch=max_b)
    elif raw[:8] == PDEC1_MAGIC:
        m = parse_pdec4(raw)
        artifacts = compile_hexode_fused(m, max_batch=max_b)
    elif raw[:8] == CTRL1_MAGIC:
        sp, params = parse_ctrl1(raw)
        if sp.ctrl_type not in SUPPORTED_CTRL_ARCHS:
            raise ValueError(f"Unsupported ctrl_type={sp.ctrl_type}")
        fallback_path = WEB_DIR / "webgl_ctrl1_fallback.js"
        fallback_js = fallback_path.read_text(encoding="utf-8") if fallback_path.exists() else None
        artifacts = compile_ctrl1_fused(
            sp,
            params,
            game_name=args.game,
            max_batch=max_b,
            fallback_webgl_js=fallback_js,
        )
    else:
        raise ValueError(f"Unsupported checkpoint magic in {args.checkpoint}")

    out_js = Path(args.out_js)
    out_h = Path(args.out_header)
    out_rep = Path(args.out_report)
    out_js.parent.mkdir(parents=True, exist_ok=True)
    out_h.parent.mkdir(parents=True, exist_ok=True)
    out_rep.parent.mkdir(parents=True, exist_ok=True)

    out_js.write_text(artifacts.webgl_js, encoding="utf-8")
    out_h.write_text(artifacts.wasm_header, encoding="utf-8")
    out_rep.write_text(json.dumps(artifacts.report.to_dict(), indent=2) + "\n", encoding="utf-8")
    return 0


def cmd_compile_wasm(args: argparse.Namespace) -> int:
    zig_cmd = find_zig_cc(args.zig_cc)
    inc_dirs = [Path(d) for d in args.include_dir]
    if not inc_dirs:
        inc_dirs = [RUNTIME_DIR]
    compile_wasm_aot(
        args.source,
        args.output,
        include_dirs=inc_dirs,
        fused_header=args.fused_header,
        defines=args.define or [],
        initial_memory_mb=args.initial_memory_mb,
        max_memory_mb=args.max_memory_mb,
        zig_cc_cmd=zig_cmd,
    )
    return 0


def _prepare_engine_pack(
    raw_ckpt: bytes,
    manifest: Dict[str, Any],
    fusion_rep: Dict[str, Any],
    target_game: str,
    game_disp: str,
    *,
    model_name: str | None = None,
    engine_id: str | None = None,
) -> Tuple[Dict[str, Any], bytes, Dict[str, Any]]:
    """Decode one checkpoint + manifest + fusion report into an engine descriptor and packed weights."""
    if raw_ckpt[:4] == MARS_MAGIC:
        sp, params = parse_mars(raw_ckpt)
        fmt = "mars"
        arch_code = sp.arch_name
        meta = sp.to_meta()
        meta["pretty_arch"] = _pretty_arch(arch_code)
        meta["kib_tier"] = 128
        weights_bytes = pack_fp32_rotl1(params)
        size_desc = f"{sp.nparams:,} FP32 Params"
    elif raw_ckpt[:8] == PDEC1_MAGIC:
        m = parse_pdec4(raw_ckpt)
        fmt = "hexode"
        arch_code = "hexode_s7"
        meta = m.to_meta(S=int(manifest.get("rows", 11)))
        weights_bytes = raw_ckpt
        size_desc = f"{m.n_params:,} Params · {m.n_payload_bytes / 1024:.2f} KiB NF4+I8"
    elif raw_ckpt[:8] == CTRL1_MAGIC:
        sp, params = parse_ctrl1(raw_ckpt)
        fmt = "ctrl1"
        arch_code = ARCH_NAMES.get(sp.ctrl_type, f"type{sp.ctrl_type}")
        meta = sp.to_meta()
        meta["pretty_arch"] = _pretty_arch(arch_code, sp.use_loxo_rel)
        weights_bytes, _ = pack_ctrl1_native_int8(sp, params)
        size_desc = f"{sp.total_params:,} Params · {sp.int8_bytes / 1024:.1f} KiB INT8"
    else:
        raise ValueError("Unsupported checkpoint format")

    if meta["R"] != int(manifest["rows"]) or meta["C"] != int(manifest["cols"]):
        raise ValueError(
            f"Checkpoint shape {meta['R']}x{meta['C']} != manifest {manifest['rows']}x{manifest['cols']}"
        )
    if fmt == "ctrl1" and "c_in" in manifest and int(meta["C_in"]) != int(manifest["c_in"]):
        raise ValueError(
            f"Checkpoint C_in={meta['C_in']} != manifest c_in={manifest['c_in']} for {target_game}"
        )

    cal_key = str(manifest.get("calibration_key") or target_game).lower()
    model_disp = model_name or manifest.get("default_model_name") or _default_model_name(arch_code)
    sub = f"{meta['pretty_arch']} · {size_desc} · Fused WebGL2 + WASM"

    if manifest.get("calibration"):
        cal = manifest["calibration"]
    elif cal_key in BUILTIN_CALIBRATIONS:
        cal = get_game_calibration(cal_key, meta)
    else:
        cal = default_calibration(game_disp, manifest.get("solver_label", "Tactical"))

    about_p = manifest.get("about_paragraphs") or _build_about_paragraphs(
        cal_key, fmt, meta, model_disp, fusion_rep
    )
    gpu_batch = int(fusion_rep.get("maxBatch", manifest.get("gpu_batch", 96)))
    eng_id = (engine_id or manifest.get("engine_id") or fmt).lower()
    eng_cfg: Dict[str, Any] = {
        "id": eng_id,
        "label": model_disp,
        "format": fmt,
        "arch": arch_code,
        "subtitle": sub,
        "nparams": int(meta["nparams"]),
        "solverLabel": manifest.get("solver_label", "Tactical Solver"),
        "marginStatLabel": manifest.get("margin_stat_label", "Est. Margin"),
        "mctsMaxLegal": int(manifest.get("mcts_max_legal", meta["R"] * meta["C"] + 2)),
        "gpuBatch": gpu_batch,
        "defaultSpeed": int(manifest.get("default_speed", 45000)),
        "cPuct": float(manifest.get("c_puct", 1.5)),
        "fpuRed": float(manifest.get("fpu_red", 0.25)),
        "calibration": cal,
        "aboutParagraphs": about_p,
        "fusion": fusion_rep,
    }
    return eng_cfg, weights_bytes, meta


def cmd_pack(args: argparse.Namespace) -> int:
    manifest = json.loads(Path(args.manifest).read_text(encoding="utf-8"))
    tutorial = json.loads(Path(args.tutorial).read_text(encoding="utf-8"))
    fusion_rep = json.loads(Path(args.fusion_report).read_text(encoding="utf-8"))
    wasm_bytes = Path(args.wasm).read_bytes()
    fused_webgl_js = Path(args.fused_js).read_text(encoding="utf-8")
    board_js = Path(args.board_js).read_text(encoding="utf-8")
    raw_ckpt = Path(args.checkpoint).read_bytes()

    target_game = manifest["name"].lower()
    game_disp = manifest.get("display_name", target_game.title())
    primary_eng, weights_bytes, meta = _prepare_engine_pack(
        raw_ckpt,
        manifest,
        fusion_rep,
        target_game,
        game_disp,
        model_name=args.model_name,
        engine_id=manifest.get("engine_id"),
    )

    extra_ids = list(args.extra_id or [])
    extra_names = list(args.extra_name or [])
    extra_ckpts = list(args.extra_checkpoint or [])
    extra_wasms = list(args.extra_wasm or [])
    extra_fjs = list(args.extra_fused_js or [])
    extra_freps = list(args.extra_fusion_report or [])
    extra_manifests = list(args.extra_manifest or [])
    n_extra = len(extra_ckpts)
    if not (
        len(extra_ids) == n_extra
        and len(extra_names) == n_extra
        and len(extra_wasms) == n_extra
        and len(extra_fjs) == n_extra
        and len(extra_freps) == n_extra
        and len(extra_manifests) == n_extra
    ):
        raise ValueError("Mismatched --extra-* argument counts in cmd_pack")

    engines: List[Dict[str, Any]] = [primary_eng]
    extra_blobs: List[Tuple[bytes, bytes]] = []
    extra_js_parts: List[str] = []
    for i in range(n_extra):
        em = json.loads(Path(extra_manifests[i]).read_text(encoding="utf-8"))
        em.setdefault("rows", manifest["rows"])
        em.setdefault("cols", manifest["cols"])
        efrep = json.loads(Path(extra_freps[i]).read_text(encoding="utf-8"))
        eckpt = Path(extra_ckpts[i]).read_bytes()
        ewasm = Path(extra_wasms[i]).read_bytes()
        efjs = Path(extra_fjs[i]).read_text(encoding="utf-8")
        ecfg, eweights, _ = _prepare_engine_pack(
            eckpt,
            em,
            efrep,
            target_game,
            game_disp,
            model_name=extra_names[i] or None,
            engine_id=extra_ids[i] or None,
        )
        engines.append(ecfg)
        extra_blobs.append((ewasm, eweights))
        extra_js_parts.append(efjs)

    css_src = Path(args.shell_css).read_text(encoding="utf-8")
    if args.extra_css:
        css_src += "\n" + Path(args.extra_css).read_text(encoding="utf-8")
    body_html = Path(args.shell_html).read_text(encoding="utf-8")
    app_js = Path(args.shell_js).read_text(encoding="utf-8")
    all_webgl_js = "\n;\n".join([fused_webgl_js] + extra_js_parts)
    js_src = f"{all_webgl_js}\n;\n{board_js}\n;\n{app_js}\n"

    model_disp = primary_eng["label"]
    gallery_model_name = (
        " + ".join(e["label"] for e in engines) if len(engines) > 1 else model_disp
    )
    sub = primary_eng["subtitle"]
    config: Dict[str, Any] = {
        "game": target_game,
        "format": primary_eng["format"],
        "arch": primary_eng["arch"],
        "R": meta["R"],
        "C": meta["C"],
        "modelDisplay": model_disp,
        "gameDisplay": game_disp,
        "subtitle": sub,
        "brandMarkClass": manifest.get("brand_mark_class", ""),
        "brandGlyph": manifest.get("brand_glyph", ""),
        "p1Color": manifest.get("p1_color", "black"),
        "p2Color": manifest.get("p2_color", "white"),
        "p1Label": manifest.get("p1_label", "Player 1"),
        "p2Label": manifest.get("p2_label", "Player 2"),
        "p1Role": manifest.get("p1_role", "First"),
        "p2Role": manifest.get("p2_role", "Second"),
        "evalBarClass": manifest.get("eval_bar_class", ""),
        "solverLabel": primary_eng["solverLabel"],
        "marginStatLabel": primary_eng["marginStatLabel"],
        "mctsMaxLegal": primary_eng["mctsMaxLegal"],
        "unsignedMoves": bool(manifest.get("unsigned_moves", False)),
        "gpuBatch": primary_eng["gpuBatch"],
        "defaultSpeed": primary_eng["defaultSpeed"],
        "cPuct": primary_eng["cPuct"],
        "fpuRed": primary_eng["fpuRed"],
        "calibration": primary_eng["calibration"],
        "aboutParagraphs": primary_eng["aboutParagraphs"],
        "howToPlay": tutorial,
        "fusion": primary_eng["fusion"],
    }
    if len(engines) > 1:
        config["engines"] = engines

    title = f"{gallery_model_name} {game_disp} — Standalone Fused WebGL2 + WASM Tabletop"
    favicon_svg = Path(args.favicon).read_text(encoding="utf-8") if getattr(args, "favicon", None) else None
    html_out, stats = build_standalone_html(
        title=title,
        css_src=css_src,
        body_html=body_html,
        js_src=js_src,
        wasm_bytes=wasm_bytes,
        weights_bytes=weights_bytes,
        config=config,
        extra_blobs=extra_blobs,
        favicon_svg=favicon_svg,
    )

    out_path = Path(args.output)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_text(html_out, encoding="utf-8")

    if args.out_meta:
        meta_out = {
            "game": target_game,
            "displayName": game_disp,
            "modelName": gallery_model_name,
            "filename": out_path.name,
            "nparams": sum(e["nparams"] for e in engines) if len(engines) > 1 else meta["nparams"],
            "headline": manifest.get("headline", ""),
            "iconClass": manifest.get("gallery_icon_class", "c4-i"),
            "glyph": manifest.get("brand_glyph", "✦"),
            "stats": stats,
            "fusion": primary_eng["fusion"],
        }
        mp = Path(args.out_meta)
        mp.parent.mkdir(parents=True, exist_ok=True)
        mp.write_text(json.dumps(meta_out, indent=2) + "\n", encoding="utf-8")
    return 0


def cmd_audit(args: argparse.Namespace) -> int:
    html_path = Path(args.html)
    text = html_path.read_text(encoding="utf-8")
    issues = audit_pii(text)
    m = re.search(r'atob\("([A-Za-z0-9+/=]+)"\)', text)
    if not m:
        issues.append("Missing embedded deflate-raw Base64 payload")
    else:
        comp = base64.b64decode(m.group(1))
        raw = zlib.decompress(comp, -15)
        lc, lh, lj, lg, lw, lp = struct.unpack("<6I", raw[:24])
        o = 24
        if 24 + lc + lh + lj + lg + lw + lp > len(raw):
            issues.append("Bundle length header mismatch")
        else:
            css_t = raw[o : o + lc].decode("utf-8"); o += lc
            htm_t = raw[o : o + lh].decode("utf-8"); o += lh
            js_t = raw[o : o + lj].decode("utf-8"); o += lj
            cfg_t = raw[o : o + lg].decode("utf-8"); o += lg
            wasm_b = raw[o : o + lw]; o += lw
            o += lp
            cfg = json.loads(cfg_t)
            extra_sizes = cfg.get("extraBlobSizes") or []
            expected_total = 24 + lc + lh + lj + lg + lw + lp + sum(int(ew) + int(ep) for ew, ep in extra_sizes)
            if expected_total != len(raw):
                issues.append("Bundle length header mismatch")
            else:
                issues.extend(audit_pii(css_t + "\n" + htm_t + "\n" + js_t + "\n" + cfg_t, wasm_b))
                for idx, (ew, ep) in enumerate(extra_sizes):
                    ew_b = raw[o : o + int(ew)]; o += int(ew)
                    o += int(ep)
                    for iss in audit_pii("", ew_b):
                        issues.append(f"extra_wasm[{idx}]: {iss}")
                if not cfg.get("fusion"):
                    issues.append("Missing fusion compiler diagnostics in CFG")
                elif cfg["fusion"]["fusedDrawCalls"] > cfg["fusion"]["baselineDrawCalls"]:
                    issues.append("Fused draw calls exceed baseline!")
                for eng in cfg.get("engines") or []:
                    ef = eng.get("fusion")
                    if not ef:
                        issues.append(f"Missing fusion diagnostics for engine {eng.get('id')}")
                    elif ef["fusedDrawCalls"] > ef["baselineDrawCalls"]:
                        issues.append(f"Fused draw calls exceed baseline for engine {eng.get('id')}!")
                if not cfg.get("howToPlay", {}).get("pages"):
                    issues.append("Missing How to Play tutorial pages in CFG")
    if issues:
        print(f"AUDIT FAILED for {html_path.name}: {issues}", file=sys.stderr)
        return 1
    print(f"AUDIT PASS: {html_path.name} ({html_path.stat().st_size / 1024:.1f} KiB, 0 PII, 0 WASM imports/custom sections)")
    return 0


def cmd_audit_net(args: argparse.Namespace) -> int:
    paths = [Path(p) for p in args.file]
    issues = audit_net_companion(paths)
    if issues:
        print(f"NET AUDIT FAILED: {issues}", file=sys.stderr)
        return 1
    summary = ", ".join(f"{p.name} ({p.stat().st_size / 1024:.1f} KiB)" for p in paths)
    print(f"NET AUDIT PASS: {summary} (0 PII, 0 custom WASM sections, strict iroh.link allowlist)")
    return 0


def cmd_gallery(args: argparse.Namespace) -> int:
    metas = [json.loads(Path(p).read_text(encoding="utf-8")) for p in args.meta]
    esc = lambda s: html_mod.escape(str(s), quote=True)
    cards = []
    for m in metas:
        kib = m["stats"]["final_html_bytes"] / 1024.0
        f = m["fusion"]
        badge = f"{f['unfusedDrawCalls']}→{f['fusedDrawCalls']} draws · B={f['maxBatch']}"
        cards.append(
            f'<a class="gcard" href="{esc(m["filename"])}">'
            f'<div class="ghead"><div class="gicon {esc(m["iconClass"])}">{esc(m["glyph"])}</div>'
            f'<div><div class="gname">{esc(m["modelName"])} · {esc(m["displayName"])}</div>'
            f'<div class="garch">{m["nparams"]:,} params · {kib:.1f} KiB · {esc(badge)}</div></div></div>'
            f'<div class="ghl">{esc(m["headline"])}</div>'
            f'<div class="gcta">Open Tabletop →</div></a>'
        )
    fav_tag = ""
    if getattr(args, "favicon", None):
        fav_svg = minify_html(Path(args.favicon).read_text(encoding="utf-8"))
        fav_b64 = base64.b64encode(fav_svg.encode("utf-8")).decode("ascii")
        fav_tag = f'<link rel="icon" type="image/svg+xml" href="data:image/svg+xml;base64,{fav_b64}">'
    hero_logo = ""
    if getattr(args, "logo_badge", None):
        lb_path = Path(args.logo_badge)
        ext = lb_path.suffix.lower()
        mime = {".png": "image/png", ".webp": "image/webp", ".svg": "image/svg+xml"}.get(ext, "image/jpeg")
        lb_bytes = minify_html(lb_path.read_text(encoding="utf-8")).encode("utf-8") if ext == ".svg" else lb_path.read_bytes()
        lb_b64 = base64.b64encode(lb_bytes).decode("ascii")
        hero_logo = f'<img class="hero-logo" src="data:{mime};base64,{lb_b64}" alt="BoardPack emblem">'
    html = (
        '<!DOCTYPE html><html lang="en"><head><meta charset="utf-8">'
        '<meta name="viewport" content="width=device-width,initial-scale=1">'
        '<meta name="description" content="Self-contained offline neural board games powered by AOT-fused WebGL2 shaders and zero-import WASM SIMD128.">'
        f'{fav_tag}'
        '<title>BoardPack — Fused WebGL2 + WASM Neural Tabletop Suite</title>'
        '<style>'
        '*{box-sizing:border-box;margin:0;padding:0}'
        'body{min-height:100vh;background-color:#130f0c;background-attachment:fixed;background-repeat:no-repeat;'
        'background-image:radial-gradient(ellipse 80% 70% at 25% 18%,rgba(86,56,33,.34),transparent 65%),'
        'radial-gradient(ellipse 70% 55% at 82% 85%,rgba(54,84,116,.20),transparent 64%),'
        'linear-gradient(160deg,#1b140f,#130f0c 55%,#0e0a08);color:#f4ece0;'
        'font-family:"Segoe UI",-apple-system,BlinkMacSystemFont,sans-serif;padding:34px 20px;display:flex;justify-content:center;overflow-x:hidden}'
        '#bpGallerySnow{position:fixed;inset:0;width:100%;height:100%;pointer-events:none;z-index:0;transition:opacity .45s ease}'
        '#bpGallerySnow.off{opacity:0}'
        '.wrap{position:relative;z-index:1;width:100%;max-width:1020px}'
        '.hero{display:flex;align-items:center;gap:18px;margin-bottom:22px}'
        '.hero-logo{width:76px;height:76px;border-radius:18px;flex-shrink:0;object-fit:cover;'
        'border:1.5px solid rgba(223,182,107,.55);box-shadow:0 10px 26px rgba(0,0,0,.62),0 0 24px rgba(223,182,107,.16)}'
        '.hero-copy{min-width:0;flex:1}'
        '.snow-pill{align-self:flex-start;display:inline-flex;align-items:center;gap:6px;padding:6px 12px;border-radius:999px;'
        'background:rgba(29,22,17,.82);border:1px solid rgba(223,182,107,.35);color:#b9aa96;font-size:.78rem;cursor:pointer;'
        'transition:all .18s ease;flex-shrink:0}'
        '.snow-pill.active{background:rgba(223,182,107,.16);border-color:rgba(223,182,107,.62);color:#f2cf88}'
        '.snow-pill:hover{border-color:#f2cf88;color:#fff5dc}'
        'h1{font-family:"Iowan Old Style","Palatino Linotype",Georgia,serif;font-size:2rem;font-weight:600;margin-bottom:6px;line-height:1.15}'
        'h1 span{color:#dfb66b;font-weight:400}'
        '.sub{color:#b9aa96;font-size:.9rem;line-height:1.5}'
        '.grid{display:grid;grid-template-columns:repeat(auto-fill,minmax(min(295px,100%),1fr));gap:16px}'
        '.gcard{display:flex;flex-direction:column;gap:12px;padding:18px;border-radius:16px;'
        'background:rgba(31,24,19,.86);border:1px solid rgba(214,174,104,.22);text-decoration:none;color:inherit;'
        'box-shadow:0 14px 32px rgba(0,0,0,.42);transition:transform .16s ease,border-color .16s ease}'
        '.gcard:hover{transform:translateY(-3px);border-color:rgba(242,207,136,.6)}'
        '.ghead{display:flex;align-items:center;gap:12px}'
        '.gicon{width:42px;height:42px;border-radius:50%;flex-shrink:0;display:flex;align-items:center;justify-content:center;'
        'font-size:1.3rem;box-shadow:0 0 0 2px rgba(223,182,107,.5),0 6px 14px rgba(0,0,0,.5)}'
        '.othello-i{background:linear-gradient(135deg,#2d3138,#101216 50%,#f5efe3 50.5%,#d6cbb7)}'
        '.chess-i{background:radial-gradient(circle at 35% 30%,#4e3422,#24160e);color:#f2cf88}'
        '.go-i{background:radial-gradient(circle at 35% 30%,#e1b86d,#9b6c2c);color:#16120e}'
        '.hex-i{background:linear-gradient(135deg,#d8434a,#8b1c24 50%,#3a7be8 50.5%,#1c448e);color:#fff6e2}'
        '.c4-i{background:linear-gradient(135deg,#d83a42,#8b171d 50%,#f0c14b 50.5%,#b07e18);color:#1b120b}'
        '.tak-i{background:radial-gradient(circle at 35% 30%,#f3d28e,#8a5a24);color:#1a1007}'
        '.san-i{background:radial-gradient(circle at 32% 28%,#82c6ff,#2468c8 56%,#0d2b66);color:#fffaf0}'
        '.gname{font-family:"Iowan Old Style","Palatino Linotype",Georgia,serif;font-size:1.12rem;font-weight:600;color:#f4ece0}'
        '.garch{font-family:Consolas,monospace;font-size:.71rem;color:#b9aa96;margin-top:2px}'
        '.ghl{font-size:.8rem;color:#dfb66b;background:rgba(15,11,8,.5);border:1px solid rgba(214,174,104,.16);'
        'padding:8px 10px;border-radius:10px;line-height:1.4}'
        '.gcta{margin-top:auto;font-size:.82rem;font-weight:600;color:#83eab1;letter-spacing:.02em}'
        '.foot{margin-top:24px;font-size:.75rem;color:#7d7060;font-family:Consolas,monospace}'
        '@media(max-width:560px){.hero{flex-direction:column;align-items:flex-start;gap:12px}.hero-logo{width:64px;height:64px}}'
        '</style></head><body><canvas id="bpGallerySnow" aria-hidden="true"></canvas><div class="wrap">'
        f'<div class="hero">{hero_logo}<div class="hero-copy">'
        '<h1>BoardPack <span>· Fused WebGL2 + WASM Neural Tabletop Suite</span></h1>'
        '<div class="sub">Self-contained offline neural board games compiled AOT with the BoardPack WebGL2 + WASM Kernel Fusion Compiler via Bazel. '
        'Every single HTML embeds its compressed weights, specialized fused GLSL ES 3.00 kernels, zero-import WASM SIMD128 rules + 3-wave Async PBO MCTS, physical tabletop, interactive board replays &amp; transcript import, preloaded procedural sound, cozy atmosphere &amp; particles, and illustrated How to Play guide.</div>'
        '</div><button id="btnGallerySnow" class="snow-pill active" title="Toggle cozy winter lodge snowfall">❄ Snow</button></div>'
        f'<div class="grid">{"".join(cards)}</div>'
        '<div class="foot">Built with BoardPack Engine + Kernel Fusion Compiler (Bazel) · Single-file deflate-raw Base64 · Verified GPU ↔ WASM FP32 parity · License: MITNC-1.0</div>'
        '</div>'
        '<script>(()=>{const cv=document.getElementById("bpGallerySnow"),btn=document.getElementById("btnGallerySnow");'
        'if(!cv||!cv.getContext)return;const ctx=cv.getContext("2d");'
        'let on=!(window.matchMedia&&window.matchMedia("(prefers-reduced-motion: reduce)").matches);'
        'let w=1280,h=800,dpr=1,raf=0,last=0,ps=[];const stamps={};'
        'const cols=["#fff9ee","#e8f3ff","#f7e6c4","#ffe29c"];'
        'function stamp(c){if(stamps[c])return stamps[c];const o=document.createElement("canvas");o.width=o.height=36;'
        'const g=o.getContext("2d"),r=g.createRadialGradient(18,18,0.5,18,18,17);'
        'r.addColorStop(0,"#fff");r.addColorStop(.28,c);r.addColorStop(.62,c+"55");r.addColorStop(1,c+"00");'
        'g.fillStyle=r;g.fillRect(0,0,36,36);return stamps[c]=o;}'
        'function mk(ry){const z=.34+Math.random()*.66,cr=z>.58&&Math.random()<.28,em=!cr&&Math.random()<.14;'
        'return{z,cr,em,c:em?"#ffbe64":cols[Math.floor(Math.random()*cols.length)],'
        'r:cr?(4+z*4.2):(2.5+z*5.4),x:Math.random()*w,y:ry?Math.random()*h:(em?h+14:-16-Math.random()*40),'
        'vy:em?-(12+z*18):(16+z*32)*.68,vx:(em?0:4+z*8)+(Math.random()-.45)*8,'
        'ph:Math.random()*6.28,sa:10+z*20,sf:.45+Math.random()*.7,rot:Math.random()*6.28,vr:(Math.random()-.5)*.8,'
        'al:cr?.34+z*.34:(em?.24+z*.32:.24+z*.42),tw:Math.random()*6.28};}'
        'function resize(){w=Math.max(320,innerWidth);h=Math.max(320,innerHeight);dpr=Math.min(devicePixelRatio||1,1.5);'
        'cv.width=Math.round(w*dpr);cv.height=Math.round(h*dpr);ctx.setTransform(dpr,0,0,dpr,0,0);'
        'const n=Math.round(82*Math.max(.55,Math.min(1.15,(w*h)/(1280*800))));ps=[];for(let i=0;i<n;i++)ps.push(mk(true));}'
        'function drawCr(p,al){ctx.save();ctx.translate(p.x,p.y);ctx.rotate(p.rot);ctx.globalAlpha=al;ctx.strokeStyle=p.c;'
        'ctx.lineWidth=Math.max(.75,p.r*.13);ctx.lineCap="round";ctx.beginPath();'
        'for(let k=0;k<6;k++){const a=k*Math.PI/3,ca=Math.cos(a),sa=Math.sin(a);ctx.moveTo(0,0);ctx.lineTo(ca*p.r,sa*p.r);'
        'const bx=ca*p.r*.58,by=sa*p.r*.58;ctx.moveTo(bx,by);ctx.lineTo(bx+Math.cos(a+.55)*p.r*.34,by+Math.sin(a+.55)*p.r*.34);'
        'ctx.moveTo(bx,by);ctx.lineTo(bx+Math.cos(a-.55)*p.r*.34,by+Math.sin(a-.55)*p.r*.34);}ctx.stroke();ctx.restore();}'
        'function tick(now){raf=0;if(!on||document.hidden)return;const dt=Math.min(.04,Math.max(.004,last?(now-last)/1e3:.016));'
        'last=now;const t=now*.001;ctx.clearRect(0,0,w,h);'
        'for(let i=0;i<ps.length;i++){const p=ps[i];p.y+=p.vy*dt;p.x+=(p.vx+Math.sin(t*p.sf+p.ph)*p.sa)*dt;'
        'if(p.x>w+24)p.x=-22;else if(p.x<-24)p.x=w+22;'
        'if((!p.em&&p.y>h+24)||(p.em&&p.y<h*.18)){ps[i]=mk(false);continue;}'
        'const tw=.76+.24*Math.sin(t*2+p.tw),al=p.al*tw*(p.em?Math.sin(Math.max(0,Math.min(1,p.y/h))*Math.PI):1);'
        'if(p.cr){p.rot+=p.vr*dt;ctx.globalAlpha=al*.4;ctx.drawImage(stamp(p.c),p.x-p.r*1.5,p.y-p.r*1.5,p.r*3,p.r*3);drawCr(p,al);}'
        'else{ctx.globalAlpha=al;ctx.drawImage(stamp(p.c),p.x-p.r,p.y-p.r,p.r*2,p.r*2);}}'
        'ctx.globalAlpha=1;raf=requestAnimationFrame(tick);}'
        'function sync(){btn.classList.toggle("active",on);cv.classList.toggle("off",!on);'
        'if(on&&!raf){last=performance.now();raf=requestAnimationFrame(tick);}else if(!on){if(raf){cancelAnimationFrame(raf);raf=0;}ctx.clearRect(0,0,w,h);}}'
        'btn.addEventListener("click",()=>{on=!on;sync();});addEventListener("resize",resize,{passive:true});'
        'document.addEventListener("visibilitychange",()=>{if(document.hidden&&raf){cancelAnimationFrame(raf);raf=0;}else if(on&&!raf){last=performance.now();raf=requestAnimationFrame(tick);}});'
        'resize();sync();})();</script></body></html>\n'
    )
    issues = audit_pii(html)
    if issues:
        raise ValueError(f"Gallery failed PII audit: {issues}")
    out = Path(args.output)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(html, encoding="utf-8")
    return 0


def cmd_rules_test(args: argparse.Namespace) -> int:
    zig_cmd = find_zig_cc(args.zig_cc)
    inc_dirs = [Path(d) for d in args.include_dir]
    if not inc_dirs:
        inc_dirs = [RUNTIME_DIR]
    ext = ".exe" if sys.platform == "win32" else ""
    with tempfile.TemporaryDirectory(prefix="bp_rules_test_") as td:
        exe = Path(td) / f"rules_test{ext}"
        compile_native_test_exe(
            args.source,
            exe,
            include_dirs=inc_dirs,
            fused_header=args.fused_header,
            defines=args.define or [],
            zig_cc_cmd=zig_cmd,
        )
        res = subprocess.run([str(exe)], capture_output=True, text=True)
        if res.stdout:
            print(res.stdout, end="")
        if res.stderr:
            print(res.stderr, end="", file=sys.stderr)
        return res.returncode


def main(argv: List[str] | None = None) -> int:
    p = argparse.ArgumentParser(prog="bp-compiler", description="BoardPack Engine & Kernel Fusion Compiler CLI")
    sub = p.add_subparsers(dest="cmd", required=True)

    pe = sub.add_parser("extract")
    pe.add_argument("--archive", required=True)
    pe.add_argument("--inner", required=True)
    pe.add_argument("--output", required=True)
    pe.set_defaults(func=cmd_extract)

    pf = sub.add_parser("fuse")
    pf.add_argument("--checkpoint", required=True)
    pf.add_argument("--game", required=True)
    pf.add_argument("--max-batch", type=int, default=256)
    pf.add_argument("--out-js", required=True)
    pf.add_argument("--out-header", required=True)
    pf.add_argument("--out-report", required=True)
    pf.set_defaults(func=cmd_fuse)

    pw = sub.add_parser("compile-wasm")
    pw.add_argument("--source", required=True)
    pw.add_argument("--output", required=True)
    pw.add_argument("--include-dir", action="append", default=[])
    pw.add_argument("--fused-header", default=None)
    pw.add_argument("--define", action="append", default=[])
    pw.add_argument("--initial-memory-mb", type=int, default=64)
    pw.add_argument("--max-memory-mb", type=int, default=128)
    pw.add_argument("--zig-cc", default=None)
    pw.set_defaults(func=cmd_compile_wasm)

    pp = sub.add_parser("pack")
    pp.add_argument("--checkpoint", required=True)
    pp.add_argument("--wasm", required=True)
    pp.add_argument("--fused-js", required=True)
    pp.add_argument("--fusion-report", required=True)
    pp.add_argument("--manifest", required=True)
    pp.add_argument("--tutorial", required=True)
    pp.add_argument("--board-js", required=True)
    pp.add_argument("--extra-css", default=None)
    pp.add_argument("--shell-html", required=True)
    pp.add_argument("--shell-css", required=True)
    pp.add_argument("--shell-js", required=True)
    pp.add_argument("--favicon", default=None)
    pp.add_argument("--model-name", default=None)
    pp.add_argument("--extra-id", action="append", default=[])
    pp.add_argument("--extra-name", action="append", default=[])
    pp.add_argument("--extra-checkpoint", action="append", default=[])
    pp.add_argument("--extra-wasm", action="append", default=[])
    pp.add_argument("--extra-fused-js", action="append", default=[])
    pp.add_argument("--extra-fusion-report", action="append", default=[])
    pp.add_argument("--extra-manifest", action="append", default=[])
    pp.add_argument("--output", required=True)
    pp.add_argument("--out-meta", default=None)
    pp.set_defaults(func=cmd_pack)

    pa = sub.add_parser("audit")
    pa.add_argument("--html", required=True)
    pa.set_defaults(func=cmd_audit)

    pan = sub.add_parser("audit-net")
    pan.add_argument("--file", action="append", required=True)
    pan.set_defaults(func=cmd_audit_net)

    pg = sub.add_parser("gallery")
    pg.add_argument("--meta", action="append", required=True)
    pg.add_argument("--logo-badge", default=None)
    pg.add_argument("--favicon", default=None)
    pg.add_argument("--output", required=True)
    pg.set_defaults(func=cmd_gallery)

    pr = sub.add_parser("rules-test")
    pr.add_argument("--source", required=True)
    pr.add_argument("--include-dir", action="append", default=[])
    pr.add_argument("--fused-header", default=None)
    pr.add_argument("--define", action="append", default=[])
    pr.add_argument("--zig-cc", default=None)
    pr.set_defaults(func=cmd_rules_test)

    args = p.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
